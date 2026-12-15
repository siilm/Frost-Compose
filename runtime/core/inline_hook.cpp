#include "core/inline_hook.hpp"
#include "core/memory.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <climits>
#include <cstdio>
#include <cstring>

namespace fc::core {

namespace {

constexpr size_t kPageBytes = 4096u;
constexpr size_t kSlabBytes = 2u * kPageBytes; // Page 0 = RX code, Page 1 = RW pointer slots

std::string to_lower_id(const std::string& s) {
    std::string out = s;
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

bool within_rel32(uintptr_t from_next_rip, uintptr_t to_va) {
    const intptr_t diff = static_cast<intptr_t>(to_va) - static_cast<intptr_t>(from_next_rip);
    return diff >= INT32_MIN && diff <= INT32_MAX;
}

void* alloc_near_slab(uintptr_t anchor) {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const uintptr_t gran = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000u;
    const uintptr_t max_dist = 0x70000000u; // Stay comfortably within +-2 GiB
    const uintptr_t low = (anchor > max_dist) ? (anchor - max_dist) : 0x10000u;
    const uintptr_t high = (anchor < (UINTPTR_MAX - max_dist)) ? (anchor + max_dist) : (UINTPTR_MAX - kSlabBytes);

    // Search downwards from anchor
    for (uintptr_t cur = (anchor & ~(gran - 1)); cur > low; ) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi)) == 0) break;
        if (mbi.State == MEM_FREE && mbi.RegionSize >= kSlabBytes) {
            const uintptr_t cand = (reinterpret_cast<uintptr_t>(mbi.BaseAddress) + gran - 1) & ~(gran - 1);
            if (cand >= low && cand + kSlabBytes <= reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize) {
                if (void* mem = VirtualAlloc(reinterpret_cast<LPVOID>(cand), kSlabBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)) {
                    return mem;
                }
            }
        }
        const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        if (base < gran || base <= low) break;
        cur = base - gran;
    }

    // Search upwards from anchor
    for (uintptr_t cur = (anchor & ~(gran - 1)) + gran; cur < high; ) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi)) == 0) break;
        if (mbi.State == MEM_FREE && mbi.RegionSize >= kSlabBytes) {
            const uintptr_t cand = (reinterpret_cast<uintptr_t>(mbi.BaseAddress) + gran - 1) & ~(gran - 1);
            if (cand < high && cand + kSlabBytes <= reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize) {
                if (void* mem = VirtualAlloc(reinterpret_cast<LPVOID>(cand), kSlabBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)) {
                    return mem;
                }
            }
        }
        cur = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    }
    return nullptr;
}

struct DecodedInsn {
    size_t len = 0;
    bool   has_rel32 = false;
    size_t rel32_offset = 0; // Offset within instruction where int32_t RIP-relative disp sits
    bool   is_short_branch = false;
};

DecodedInsn decode_x64_insn(const uint8_t* p, size_t max_len) {
    DecodedInsn res{};
    if (!p || max_len == 0) return res;

    size_t i = 0;
    bool operand_16 = false;
    bool rex_w = false;

    // Legacy prefixes
    while (i < max_len) {
        const uint8_t b = p[i];
        if (b == 0x66u) { operand_16 = true; ++i; continue; }
        if (b == 0x67u || b == 0xF0u || b == 0xF2u || b == 0xF3u ||
            b == 0x2Eu || b == 0x3Eu || b == 0x26u || b == 0x36u ||
            b == 0x64u || b == 0x65u) {
            ++i;
            continue;
        }
        break;
    }
    // REX prefix
    if (i < max_len && (p[i] & 0xF0u) == 0x40u) {
        rex_w = (p[i] & 0x08u) != 0;
        ++i;
    }
    if (i >= max_len) return res;

    auto decode_modrm = [&](size_t imm_bytes) -> bool {
        if (i >= max_len) return false;
        const uint8_t modrm = p[i++];
        const uint8_t mod = (modrm >> 6) & 3u;
        const uint8_t rm  = modrm & 7u;
        if (mod != 3u && rm == 4u) {
            if (i >= max_len) return false;
            const uint8_t sib = p[i++];
            const uint8_t base = sib & 7u;
            if (mod == 0u && base == 5u) {
                if (i + 4u > max_len) return false;
                i += 4u;
            }
        } else if (mod == 0u && rm == 5u) {
            if (i + 4u > max_len) return false;
            res.has_rel32 = true;
            res.rel32_offset = i;
            i += 4u;
        }
        if (mod == 1u) {
            if (i + 1u > max_len) return false;
            i += 1u;
        } else if (mod == 2u) {
            if (i + 4u > max_len) return false;
            i += 4u;
        }
        if (i + imm_bytes > max_len) return false;
        i += imm_bytes;
        res.len = i;
        return true;
    };

    const uint8_t op = p[i++];
    // 2-byte 0F opcodes
    if (op == 0x0Fu) {
        if (i >= max_len) return res;
        const uint8_t op2 = p[i++];
        if (op2 >= 0x80u && op2 <= 0x8Fu) {
            if (i + 4u > max_len) return res;
            res.has_rel32 = true;
            res.rel32_offset = i;
            i += 4u;
            res.len = i;
            return res;
        }
        if (op2 == 0x1Eu || op2 == 0x1Fu || op2 == 0x10u || op2 == 0x11u || op2 == 0x28u || op2 == 0x29u ||
            op2 == 0x2Eu || op2 == 0x2Fu || (op2 >= 0x40u && op2 <= 0x4Fu) ||
            op2 == 0xAFu || op2 == 0xB6u || op2 == 0xB7u || op2 == 0xBEu || op2 == 0xBFu ||
            op2 == 0x57u || op2 == 0x58u || op2 == 0x59u || op2 == 0x5Cu || op2 == 0x5Eu ||
            op2 == 0x2Au || op2 == 0x2Cu || op2 == 0x2Du || op2 == 0x12u || op2 == 0x13u) {
            decode_modrm(0);
            return res;
        }
        if (op2 == 0xBAu || op2 == 0x70u || op2 == 0xC6u) {
            decode_modrm(1);
            return res;
        }
        return res;
    }

    // 1-byte simple opcodes
    if ((op >= 0x50u && op <= 0x5Fu) || op == 0x90u || op == 0xC3u || op == 0xCCu || op == 0x99u || op == 0x98u) {
        res.len = i;
        return res;
    }
    // Short branches (cannot safely relocate without widening)
    if (op == 0xEBu || (op >= 0x70u && op <= 0x7Fu)) {
        if (i + 1u <= max_len) {
            res.len = i + 1u;
            res.is_short_branch = true;
        }
        return res;
    }
    // Near CALL / JMP rel32
    if (op == 0xE8u || op == 0xE9u) {
        if (i + 4u > max_len) return res;
        res.has_rel32 = true;
        res.rel32_offset = i;
        i += 4u;
        res.len = i;
        return res;
    }
    // PUSH imm8 / imm32
    if (op == 0x6Au) {
        if (i + 1u <= max_len) res.len = i + 1u;
        return res;
    }
    if (op == 0x68u) {
        const size_t imm = operand_16 ? 2u : 4u;
        if (i + imm <= max_len) res.len = i + imm;
        return res;
    }
    // MOV reg, imm8 / imm32 / imm64
    if (op >= 0xB0u && op <= 0xB7u) {
        if (i + 1u <= max_len) res.len = i + 1u;
        return res;
    }
    if (op >= 0xB8u && op <= 0xBFu) {
        const size_t imm = rex_w ? 8u : (operand_16 ? 2u : 4u);
        if (i + imm <= max_len) res.len = i + imm;
        return res;
    }
    // ALU AL/EAX, imm
    if (op == 0x04u || op == 0x0Cu || op == 0x14u || op == 0x1Cu ||
        op == 0x24u || op == 0x2Cu || op == 0x34u || op == 0x3Cu || op == 0xA8u) {
        if (i + 1u <= max_len) res.len = i + 1u;
        return res;
    }
    if (op == 0x05u || op == 0x0Du || op == 0x15u || op == 0x1Du ||
        op == 0x25u || op == 0x2Du || op == 0x35u || op == 0x3Du || op == 0xA9u) {
        const size_t imm = operand_16 ? 2u : 4u;
        if (i + imm <= max_len) res.len = i + imm;
        return res;
    }
    // Common ModRM without immediate
    if (op == 0x00u || op == 0x01u || op == 0x02u || op == 0x03u ||
        op == 0x08u || op == 0x09u || op == 0x0Au || op == 0x0Bu ||
        op == 0x20u || op == 0x21u || op == 0x22u || op == 0x23u ||
        op == 0x28u || op == 0x29u || op == 0x2Au || op == 0x2Bu ||
        op == 0x30u || op == 0x31u || op == 0x32u || op == 0x33u ||
        op == 0x38u || op == 0x39u || op == 0x3Au || op == 0x3Bu ||
        op == 0x63u || op == 0x84u || op == 0x85u || op == 0x86u || op == 0x87u ||
        op == 0x88u || op == 0x89u || op == 0x8Au || op == 0x8Bu || op == 0x8Du ||
        op == 0x8Fu || op == 0xD1u || op == 0xD3u || op == 0xFEu || op == 0xFFu) {
        decode_modrm(0);
        return res;
    }
    // ModRM + imm8
    if (op == 0x6Bu || op == 0x80u || op == 0x83u || op == 0xC0u || op == 0xC1u || op == 0xC6u) {
        decode_modrm(1);
        return res;
    }
    // ModRM + imm32/imm16
    if (op == 0x69u || op == 0x81u || op == 0xC7u) {
        decode_modrm(operand_16 ? 2u : 4u);
        return res;
    }
    // Group 3 (F6/F7): TEST r/m, imm has immediate when reg==0 or reg==1
    if (op == 0xF6u || op == 0xF7u) {
        if (i >= max_len) return res;
        const uint8_t reg = (p[i] >> 3) & 7u;
        size_t imm = 0;
        if (reg == 0u || reg == 1u) {
            imm = (op == 0xF6u) ? 1u : (operand_16 ? 2u : 4u);
        }
        decode_modrm(imm);
        return res;
    }

    return res;
}

bool write_code_bytes_wx(uint8_t* code_page_base, size_t offset, const void* src, size_t len) {
    DWORD old_prot = 0;
    if (!VirtualProtect(code_page_base, kPageBytes, PAGE_READWRITE, &old_prot)) {
        return false;
    }
    std::memcpy(code_page_base + offset, src, len);
    DWORD dummy = 0;
    VirtualProtect(code_page_base, kPageBytes, PAGE_EXECUTE_READ, &dummy);
    FlushInstructionCache(GetCurrentProcess(), code_page_base + offset, len);
    return true;
}

} // namespace

InlineHookManager::~InlineHookManager() {
    shutdown();
}

InlineHookManager::Slab* InlineHookManager::acquire_slab_near(uintptr_t target_va, size_t need_code, size_t need_slots) {
    const size_t max_slots = kPageBytes / sizeof(void*);
    for (auto& slab : slabs_) {
        if (!slab.base) continue;
        const uintptr_t code_va = reinterpret_cast<uintptr_t>(slab.base) + slab.code_used;
        if (slab.code_used + need_code <= kPageBytes &&
            slab.slot_count + need_slots <= max_slots &&
            within_rel32(target_va + 5u, code_va) &&
            within_rel32(code_va + need_code, target_va + 32u)) {
            return &slab;
        }
    }

    void* mem = alloc_near_slab(target_va);
    if (!mem) return nullptr;

    // Make Page 0 RX (W^X), keep Page 1 RW for atomic pointer slots
    DWORD old_prot = 0;
    if (!VirtualProtect(mem, kPageBytes, PAGE_EXECUTE_READ, &old_prot)) {
        VirtualFree(mem, 0, MEM_RELEASE);
        return nullptr;
    }

    slabs_.push_back(Slab{static_cast<uint8_t*>(mem), 0, 0});
    return &slabs_.back();
}

bool InlineHookManager::alloc_stub_and_slot(Slab* slab, void* initial_target, void*& out_stub, void**& out_slot) {
    if (!slab || !slab->base) return false;
    const size_t max_slots = kPageBytes / sizeof(void*);
    // Align stub to 8 bytes
    const size_t aligned_code = (slab->code_used + 7u) & ~size_t(7u);
    if (aligned_code + 8u > kPageBytes || slab->slot_count + 1u > max_slots) {
        return false;
    }

    auto** slot_ptr = reinterpret_cast<void**>(slab->base + kPageBytes) + slab->slot_count;
    *slot_ptr = initial_target;

    const uintptr_t stub_va = reinterpret_cast<uintptr_t>(slab->base + aligned_code);
    const uintptr_t slot_va = reinterpret_cast<uintptr_t>(slot_ptr);
    const intptr_t disp = static_cast<intptr_t>(slot_va) - static_cast<intptr_t>(stub_va + 6u);
    if (disp < INT32_MIN || disp > INT32_MAX) return false;

    uint8_t stub_bytes[8]{};
    stub_bytes[0] = 0xFFu;
    stub_bytes[1] = 0x25u;
    const int32_t rel32 = static_cast<int32_t>(disp);
    std::memcpy(stub_bytes + 2, &rel32, sizeof(rel32));
    stub_bytes[6] = 0xCCu;
    stub_bytes[7] = 0xCCu;

    if (!write_code_bytes_wx(slab->base, aligned_code, stub_bytes, sizeof(stub_bytes))) {
        return false;
    }

    slab->code_used = aligned_code + sizeof(stub_bytes);
    slab->slot_count += 1u;
    out_stub = reinterpret_cast<void*>(stub_va);
    out_slot = slot_ptr;
    return true;
}

void InlineHookManager::relink_target_locked(ManagedTarget& t) {
    if (t.chain.empty()) {
        if (t.head_slot) {
            InterlockedExchangePointer(t.head_slot, t.orig_trampoline);
        }
        return;
    }

    std::sort(t.chain.begin(), t.chain.end(), [](const ChainEntry& a, const ChainEntry& b) {
        if (a.priority != b.priority) return a.priority < b.priority;
        return a.hook_id < b.hook_id;
    });

    for (size_t i = 0; i < t.chain.size(); ++i) {
        void* next_fn = (i + 1u < t.chain.size()) ? t.chain[i + 1u].detour_fn : t.orig_trampoline;
        InterlockedExchangePointer(t.chain[i].next_slot, next_fn);
    }
    InterlockedExchangePointer(t.head_slot, t.chain.front().detour_fn);
}

bool InlineHookManager::restore_target_bytes(const ManagedTarget& t) {
    uint8_t live[sizeof(t.patch_bytes)]{};
    if (!t.stolen_len || t.stolen_len > sizeof(live) || !fc::mem::safe_read_bytes(t.target_va, live, t.stolen_len) ||
        std::memcmp(live, t.patch_bytes, t.stolen_len) != 0) return false;
    DWORD old_prot = 0;
    if (!VirtualProtect(reinterpret_cast<LPVOID>(t.target_va), t.stolen_len, PAGE_EXECUTE_READWRITE, &old_prot)) {
        return false;
    }
    std::memcpy(reinterpret_cast<void*>(t.target_va), t.orig_bytes, t.stolen_len);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(t.target_va), t.stolen_len);
    DWORD dummy = 0;
    VirtualProtect(reinterpret_cast<LPVOID>(t.target_va), t.stolen_len, old_prot, &dummy);
    return true;
}

bool InlineHookManager::install(
    const std::string& owner_mod_id,
    uintptr_t          target_va,
    void*              detour_fn,
    void**             out_trampoline,
    const uint8_t*     expect_bytes,
    size_t             expect_len,
    int32_t            priority,
    uint64_t&          out_hook_id,
    std::string&       out_err) {
    out_hook_id = 0;
    out_err.clear();

    if (target_va == 0 || !detour_fn || !out_trampoline) {
        out_err = "invalid inline hook arguments";
        return false;
    }

    std::lock_guard<std::mutex> lk(mu_);

    auto it = targets_.find(target_va);
    if (it != targets_.end()) {
        auto& target = it->second;
        if (expect_bytes && expect_len > 0) {
            if (expect_len > sizeof(target.orig_bytes) ||
                std::memcmp(target.orig_bytes, expect_bytes, expect_len) != 0) {
                out_err = "EXPECT prologue bytes mismatch against original function bytes";
                return false;
            }
        }

        Slab* slab = acquire_slab_near(target_va, 16u, 1u);
        if (!slab) {
            out_err = "failed to allocate near W^X slab for chained next-hop stub";
            return false;
        }
        void* next_stub = nullptr;
        void** next_slot = nullptr;
        if (!alloc_stub_and_slot(slab, target.orig_trampoline, next_stub, next_slot)) {
            out_err = "failed to allocate next-hop stub";
            return false;
        }

        const uint64_t hid = next_hook_id_++;
        std::atomic_ref<void*>(*out_trampoline).store(next_stub, std::memory_order_release);
        MemoryBarrier();
        target.chain.push_back(ChainEntry{hid, owner_mod_id, priority, detour_fn, next_stub, next_slot});
        relink_target_locked(target);

        hook_to_target_[hid] = target_va;
        out_hook_id = hid;
        return true;
    }

    // First hook on this target_va: validate memory, EXPECT bytes, decode >= 5 bytes
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<LPCVOID>(target_va), &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT) {
        out_err = "target_va is not committed memory";
        return false;
    }

    const auto* code = reinterpret_cast<const uint8_t*>(target_va);
    if (expect_bytes && expect_len > 0) {
        if (expect_len > 32u || std::memcmp(code, expect_bytes, expect_len) != 0) {
            out_err = "EXPECT prologue bytes mismatch";
            return false;
        }
    }

    std::vector<DecodedInsn> insns;
    size_t stolen = 0;
    while (stolen < 5u) {
        DecodedInsn d = decode_x64_insn(code + stolen, 32u - stolen);
        if (d.len == 0 || d.is_short_branch || stolen + d.len > 24u) {
            out_err = "unsupported prologue instruction at target_va (cannot safely steal >=5 bytes)";
            return false;
        }
        insns.push_back(d);
        stolen += d.len;
    }

    // Allocate near W^X slab: trampoline (~48B) + entry stub (8B) + next stub (8B), and 2 pointer slots
    Slab* slab = acquire_slab_near(target_va, 64u, 2u);
    if (!slab) {
        out_err = "failed to allocate +-2GB W^X trampoline slab";
        return false;
    }

    const size_t tramp_off = (slab->code_used + 15u) & ~size_t(15u);
    const size_t tramp_size = stolen + 14u; // stolen + FF 25 00 00 00 00 <abs64>
    if (tramp_off + tramp_size + 24u > kPageBytes) {
        out_err = "slab code space exhausted";
        return false;
    }

    uint8_t tramp_buf[48]{};
    const uintptr_t tramp_va = reinterpret_cast<uintptr_t>(slab->base + tramp_off);
    size_t cur_off = 0;
    for (const auto& ins : insns) {
        std::memcpy(tramp_buf + cur_off, code + cur_off, ins.len);
        if (ins.has_rel32) {
            int32_t old_disp = 0;
            std::memcpy(&old_disp, code + cur_off + ins.rel32_offset, sizeof(old_disp));
            const uintptr_t orig_next_rip = target_va + cur_off + ins.len;
            const uintptr_t abs_target = static_cast<uintptr_t>(static_cast<intptr_t>(orig_next_rip) + old_disp);
            const uintptr_t new_next_rip = tramp_va + cur_off + ins.len;
            if (!within_rel32(new_next_rip, abs_target)) {
                out_err = "RIP-relative instruction out of +-2GB range during relocation";
                return false;
            }
            const int32_t new_disp = static_cast<int32_t>(static_cast<intptr_t>(abs_target) - static_cast<intptr_t>(new_next_rip));
            std::memcpy(tramp_buf + cur_off + ins.rel32_offset, &new_disp, sizeof(new_disp));
        }
        cur_off += ins.len;
    }

    // Append absolute jump back to target_va + stolen: FF 25 00 00 00 00 <uint64_t>
    tramp_buf[stolen + 0] = 0xFFu;
    tramp_buf[stolen + 1] = 0x25u;
    std::memset(tramp_buf + stolen + 2, 0, 4u);
    const uint64_t resume_va = static_cast<uint64_t>(target_va + stolen);
    std::memcpy(tramp_buf + stolen + 6, &resume_va, sizeof(resume_va));

    if (!write_code_bytes_wx(slab->base, tramp_off, tramp_buf, tramp_size)) {
        out_err = "failed writing trampoline page";
        return false;
    }
    slab->code_used = tramp_off + tramp_size;

    void* orig_tramp_ptr = reinterpret_cast<void*>(tramp_va);
    void* entry_stub = nullptr;
    void** head_slot = nullptr;
    void* next_stub = nullptr;
    void** next_slot = nullptr;
    if (!alloc_stub_and_slot(slab, detour_fn, entry_stub, head_slot) ||
        !alloc_stub_and_slot(slab, orig_tramp_ptr, next_stub, next_slot)) {
        out_err = "failed allocating entry/next-hop stubs";
        return false;
    }

    const uintptr_t entry_va = reinterpret_cast<uintptr_t>(entry_stub);
    if (!within_rel32(target_va + 5u, entry_va)) {
        out_err = "entry stub out of E9 rel32 range";
        return false;
    }

    ManagedTarget mt{};
    mt.target_va = target_va;
    mt.stolen_len = stolen;
    std::memcpy(mt.orig_bytes, code, stolen);
    mt.orig_trampoline = orig_tramp_ptr;
    mt.entry_stub = entry_stub;
    mt.head_slot = head_slot;

    mt.patch_bytes[0] = 0xE9u;
    const int32_t jmp_rel32 = static_cast<int32_t>(static_cast<intptr_t>(entry_va) - static_cast<intptr_t>(target_va + 5u));
    std::memcpy(mt.patch_bytes + 1, &jmp_rel32, sizeof(jmp_rel32));
    for (size_t k = 5u; k < stolen; ++k) mt.patch_bytes[k] = 0x90u;

    const uint64_t hid = next_hook_id_++;
    mt.chain.push_back(ChainEntry{hid, owner_mod_id, priority, detour_fn, next_stub, next_slot});
    relink_target_locked(mt);

    // Publish trampoline pointer BEFORE patching target_va so concurrent callers entering detour_fn
    // immediately observe a valid next-hop pointer.
    std::atomic_ref<void*>(*out_trampoline).store(next_stub, std::memory_order_release);
    MemoryBarrier();

    DWORD old_prot = 0;
    if (!VirtualProtect(reinterpret_cast<LPVOID>(target_va), stolen, PAGE_EXECUTE_READWRITE, &old_prot)) {
        std::atomic_ref<void*>(*out_trampoline).store(nullptr, std::memory_order_release);
        out_err = "VirtualProtect failed on target_va";
        return false;
    }
    std::memcpy(reinterpret_cast<void*>(target_va), mt.patch_bytes, stolen);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(target_va), stolen);
    DWORD dummy = 0;
    VirtualProtect(reinterpret_cast<LPVOID>(target_va), stolen, old_prot, &dummy);

    targets_.emplace(target_va, std::move(mt));
    hook_to_target_[hid] = target_va;
    out_hook_id = hid;
    return true;
}

bool InlineHookManager::uninstall(uint64_t hook_id) {
    std::lock_guard<std::mutex> lk(mu_);
    auto hit = hook_to_target_.find(hook_id);
    if (hit == hook_to_target_.end()) return false;
    const uintptr_t target_va = hit->second;

    auto tit = targets_.find(target_va);
    if (tit == targets_.end()) return false;
    auto& mt = tit->second;

    auto cit = std::find_if(mt.chain.begin(), mt.chain.end(),
                            [hook_id](const ChainEntry& e) { return e.hook_id == hook_id; });
    if (cit == mt.chain.end()) return false;
    if (mt.chain.size() == 1) {
        if (!restore_target_bytes(mt)) return false;
        targets_.erase(tit);
    } else {
        mt.chain.erase(cit);
        relink_target_locked(mt);
    }
    hook_to_target_.erase(hit);
    return true;
}

size_t InlineHookManager::uninstall_by_owner(const std::string& owner_mod_id) {
    const std::string needle = to_lower_id(owner_mod_id);
    std::vector<uint64_t> ids;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& [_, mt] : targets_) {
            for (const auto& e : mt.chain) {
                if (to_lower_id(e.owner_mod_id) == needle) {
                    ids.push_back(e.hook_id);
                }
            }
        }
    }
    // Reverse order
    std::sort(ids.begin(), ids.end(), std::greater<uint64_t>());
    size_t removed = 0;
    for (uint64_t id : ids) {
        if (uninstall(id)) ++removed;
    }
    return removed;
}

bool InlineHookManager::shutdown() {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& [_, mt] : targets_) {
        mt.chain.clear();
        relink_target_locked(mt);
        if (!restore_target_bytes(mt)) return false;
    }
    targets_.clear();
    hook_to_target_.clear();
    for (auto& slab : slabs_) {
        if (slab.base) {
            VirtualFree(slab.base, 0, MEM_RELEASE);
            slab.base = nullptr;
        }
    }
    slabs_.clear();
    return true;
}

std::vector<InlineHookAuditFailure> InlineHookManager::verify_integrity() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<InlineHookAuditFailure> failures;
    for (const auto& [va, mt] : targets_) {
        if (mt.stolen_len == 0) continue;
        uint8_t live[sizeof(mt.patch_bytes)]{};
        if (mt.stolen_len > sizeof(live) || !fc::mem::safe_read_bytes(va, live, mt.stolen_len) ||
            std::memcmp(live, mt.patch_bytes, mt.stolen_len) != 0) {
            char buf[128]{};
            std::snprintf(buf, sizeof(buf),
                          "managed hook entry at 0x%llX was modified externally (expected E9=0x%02X, got 0x%02X)",
                          static_cast<unsigned long long>(va),
                          static_cast<unsigned>(mt.patch_bytes[0]),
                          static_cast<unsigned>(live[0]));
            std::string owner = mt.chain.empty() ? "" : mt.chain.front().owner_mod_id;
            failures.push_back(InlineHookAuditFailure{va, std::move(owner), buf});
        }
    }
    return failures;
}

size_t InlineHookManager::active_hook_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return hook_to_target_.size();
}

size_t InlineHookManager::active_target_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return targets_.size();
}

} // namespace fc::core
