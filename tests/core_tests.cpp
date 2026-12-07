#include "bf1/assets/asset_composer.hpp"
#include "bf1/factory/world_composer.hpp"
#include "bf1/typeinfo/typeinfo_scanner.hpp"
#include "core/conflict_solver.hpp"
#include "core/hook_hub.hpp"
#include "core/inline_hook.hpp"
#include "core/ipc_server.hpp"
#include "core/json_mini.hpp"
#include "core/log.hpp"
#include "core/memory.hpp"
#include "core/pattern_scanner.hpp"
#include "core/pe_info.hpp"
#include "core/resource_registry.hpp"
#include "core/vtable_hook.hpp"

#include <windows.h>

#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_failed = 0;

#define EXPECT_TRUE(cond)                                                              \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " " #cond "\n";   \
            ++g_failed;                                                                \
            return;                                                                    \
        }                                                                              \
    } while (0)

void test_logger() {
    auto tmp = std::filesystem::temp_directory_path() / L"fc_test_logger.log";
    std::error_code ec;
    std::filesystem::remove(tmp, ec);

    EXPECT_TRUE(fc::log::Logger::instance().init(tmp.wstring(), false, fc::log::Level::Debug));
    fc::log::info("test_sub", "hello world", {{"k1", "v1"}, {"k2", "42"}});
    fc::log::Logger::instance().shutdown();

    std::ifstream ifs(tmp);
    std::stringstream ss;
    ss << ifs.rdbuf();
    const std::string content = ss.str();

    EXPECT_TRUE(content.find("[INFO] [test_sub] hello world | k1=v1 k2=42") != std::string::npos);
    EXPECT_TRUE(content.find("Z] ") != std::string::npos);
    std::filesystem::remove(tmp, ec);
}

void test_safe_memory() {
    EXPECT_TRUE(!fc::mem::is_canonical_user_ptr(0));
    EXPECT_TRUE(!fc::mem::is_canonical_user_ptr(0x1000));
    EXPECT_TRUE(!fc::mem::is_canonical_user_ptr(0xFFFF800000000000ULL));

    uint64_t val = 0x1122334455667788ULL;
    uint64_t out = 0;
    EXPECT_TRUE(fc::mem::safe_read(reinterpret_cast<uintptr_t>(&val), out));
    EXPECT_TRUE(out == val);

    // Invalid addresses must fail cleanly without crashing
    EXPECT_TRUE(!fc::mem::safe_read(0, out));
    EXPECT_TRUE(!fc::mem::safe_read(0x1234, out));
    EXPECT_TRUE(!fc::mem::safe_read(0xFFFFF80000001000ULL, out));

    // Reserve two adjacent pages, commit only the first, put string right near page boundary
    void* mem = VirtualAlloc(nullptr, 8192, MEM_RESERVE, PAGE_NOACCESS);
    EXPECT_TRUE(mem != nullptr);
    void* p0 = VirtualAlloc(mem, 4096, MEM_COMMIT, PAGE_READWRITE);
    EXPECT_TRUE(p0 == mem);

    char* tail = static_cast<char*>(p0) + 4096 - 6;
    std::memcpy(tail, "HELLO", 6); // Ends right at page boundary; next page is unmapped!

    std::string s;
    EXPECT_TRUE(fc::mem::safe_read_cstr(reinterpret_cast<uintptr_t>(tail), s, 256));
    EXPECT_TRUE(s == "HELLO");

    // Reading from the uncommitted second page must fail gracefully
    EXPECT_TRUE(!fc::mem::safe_read(reinterpret_cast<uintptr_t>(p0) + 4096, out));

    VirtualFree(mem, 0, MEM_RELEASE);
}

void test_pe_fingerprint() {
    fc::pe::ModuleFingerprint fp{};
    EXPECT_TRUE(fc::pe::inspect_module(GetModuleHandleW(nullptr), fp, true));
    EXPECT_TRUE(fp.image_base != 0);
    EXPECT_TRUE(fp.size_of_image > 0);
    EXPECT_TRUE(fp.sha256_hex.size() == 64);
    EXPECT_TRUE(!fp.sections.empty());
}

void test_pattern_scanner() {
    fc::scan::CompiledPattern pat;
    EXPECT_TRUE(fc::scan::parse_ida_pattern("48 8B 05 ? ? ? ? 48 85 C0", pat));
    EXPECT_TRUE(pat.bytes.size() == 10);
    EXPECT_TRUE(pat.mask[3] == 0 && pat.mask[7] == 1);

    fc::scan::CompiledPattern bad;
    EXPECT_TRUE(!fc::scan::parse_ida_pattern("48 ZZ 05", bad));
    EXPECT_TRUE(!fc::scan::parse_ida_pattern("", bad));

    // Build buffer with a unique match and a duplicated pattern
    std::vector<uint8_t> buf = {
        0x90, 0x90,
        0x48, 0x8B, 0x05, 0x10, 0x00, 0x00, 0x00, 0x48, 0x85, 0xC0, // hit at +2
        0x90, 0xCC, 0xCC,
        0xAA, 0xBB, 0xCC, 0xDD, // dup 1
        0xAA, 0xBB, 0xCC, 0xDD  // dup 2
    };

    auto hits = fc::scan::scan_buffer(buf.data(), buf.size(), 0x1000, pat);
    EXPECT_TRUE(hits.size() == 1);
    EXPECT_TRUE(hits[0] == 0x1002);

    fc::scan::CompiledPattern dup_pat;
    EXPECT_TRUE(fc::scan::parse_ida_pattern("AA BB ?? DD", dup_pat));
    auto dup_hits = fc::scan::scan_buffer(buf.data(), buf.size(), 0x1000, dup_pat);
    EXPECT_TRUE(dup_hits.size() == 2);

    // RIP-relative resolution test (live buffer)
    const uintptr_t instr_va = reinterpret_cast<uintptr_t>(buf.data() + 2);
    uintptr_t target = 0;
    EXPECT_TRUE(fc::scan::resolve_rip_rel(instr_va, 3, 7, target));
    EXPECT_TRUE(target == instr_va + 7 + 0x10);
}

void test_hook_hub() {
    uint8_t dummy_code_a[8] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83};
    uint8_t dummy_code_b[8] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B};
    const uintptr_t addr_a = reinterpret_cast<uintptr_t>(dummy_code_a);
    const uintptr_t addr_b = reinterpret_cast<uintptr_t>(dummy_code_b);

    fc::hook::HookHub hub;

    // EXPECT mismatch must fail closed
    EXPECT_TRUE(!hub.register_target(fc::hook::HookSpec{
        "bad_expect", addr_a, 1, {0xFF, 0xEE}
    }));
    EXPECT_TRUE(hub.active_target_count() == 0);

    std::vector<std::string> detach_order;
    EXPECT_TRUE(hub.register_target(fc::hook::HookSpec{
        "hook_a", addr_a, 1, {0x48, 0x89, 0x5C, 0x24}
    }, [&]() { detach_order.push_back("A"); }));

    EXPECT_TRUE(hub.register_target(fc::hook::HookSpec{
        "hook_b", addr_b, 1, {0x40, 0x53}
    }, [&]() { detach_order.push_back("B"); }));

    // Priority ordering: lower priority number executes first
    std::vector<int> call_order;
    EXPECT_TRUE(hub.add_callback(addr_a, 20, [&](void*) { call_order.push_back(20); }) != 0);
    EXPECT_TRUE(hub.add_callback(addr_a, -5, [&](void*) { call_order.push_back(-5); }) != 0);
    EXPECT_TRUE(hub.add_callback(addr_a, 10, [&](void*) { call_order.push_back(10); }) != 0);

    EXPECT_TRUE(hub.dispatch(addr_a, nullptr));
    EXPECT_TRUE(call_order.size() == 3 && call_order[0] == -5 && call_order[1] == 10 && call_order[2] == 20);

    // Concurrent drain test
    std::atomic<bool> in_cb{false};
    std::atomic<bool> cb_done{false};
    EXPECT_TRUE(hub.add_callback(addr_b, 0, [&](void*) {
        in_cb.store(true, std::memory_order_release);
        Sleep(40);
        cb_done.store(true, std::memory_order_release);
    }) != 0);

    std::thread caller([&]() { hub.dispatch(addr_b, nullptr); });
    while (!in_cb.load(std::memory_order_acquire)) {
        Sleep(1);
    }

    hub.shutdown(); // Must wait for addr_b in-flight call AND detach B before A!
    caller.join();

    EXPECT_TRUE(cb_done.load(std::memory_order_acquire));
    EXPECT_TRUE(hub.active_target_count() == 0);
    EXPECT_TRUE(detach_order.size() == 2 && detach_order[0] == "B" && detach_order[1] == "A");
}

void test_ipc_server() {
    const std::wstring pipe_name = LR"(\\.\pipe\FrostCompose_UnitTest_)" + std::to_wstring(GetCurrentProcessId());
    fc::ipc::PipeServer srv;
    srv.register_method("ping", [](const std::string&, std::string& res, std::string&) {
        res = R"({"pong":true})";
        return true;
    });
    srv.register_method("echo_queue", [&srv](const std::string&, std::string& res, std::string&) {
        auto fut = srv.engine_queue().enqueue([]() { return 12345; });
        const int v = fut.get();
        res = "{\"val\":" + std::to_string(v) + "}";
        return true;
    });

    EXPECT_TRUE(srv.start(pipe_name));
    Sleep(50);

    // Client 1: valid ping
    std::string resp;
    EXPECT_TRUE(fc::ipc::send_pipe_rpc(pipe_name, R"({"jsonrpc":"2.0","id":7,"method":"ping","params":{}})", resp));
    EXPECT_TRUE(resp.find("\"id\":7") != std::string::npos);
    EXPECT_TRUE(resp.find("\"pong\":true") != std::string::npos);

    // Client 2: unknown method (verifies reconnect after client 1 disconnect)
    EXPECT_TRUE(fc::ipc::send_pipe_rpc(pipe_name, R"({"jsonrpc":"2.0","id":8,"method":"nope","params":{}})", resp));
    EXPECT_TRUE(resp.find("\"error\"") != std::string::npos);
    EXPECT_TRUE(resp.find("-32601") != std::string::npos);

    // Client 3: engine queue drain round-trip
    std::thread drainer([&srv]() {
        for (int i = 0; i < 100; ++i) {
            if (srv.engine_queue().drain() > 0) break;
            Sleep(5);
        }
    });
    EXPECT_TRUE(fc::ipc::send_pipe_rpc(pipe_name, R"({"jsonrpc":"2.0","id":9,"method":"echo_queue","params":{}})", resp));
    drainer.join();
    EXPECT_TRUE(resp.find("12345") != std::string::npos);

    // Client 4: oversized framing (>4 MiB) rejected cleanly
    {
        HANDLE hPipe = CreateFileW(pipe_name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        EXPECT_TRUE(hPipe != INVALID_HANDLE_VALUE);
        const uint32_t bad_len = fc::ipc::kMaxMessageBytes + 128;
        DWORD written = 0;
        EXPECT_TRUE(WriteFile(hPipe, &bad_len, sizeof(bad_len), &written, nullptr) != FALSE);
        uint32_t err_len = 0;
        DWORD got = 0;
        EXPECT_TRUE(ReadFile(hPipe, &err_len, sizeof(err_len), &got, nullptr) != FALSE && err_len > 0 && err_len < 1024);
        std::string err_body(err_len, '\0');
        EXPECT_TRUE(ReadFile(hPipe, err_body.data(), err_len, &got, nullptr) != FALSE);
        EXPECT_TRUE(err_body.find("-32600") != std::string::npos);
        CloseHandle(hPipe);
    }

    srv.stop();
    EXPECT_TRUE(!srv.is_running());
}

void test_synthetic_bf1_rtti_probe() {
    // Allocate a single contiguous virtual arena simulating bf1.exe .rdata/.data
    constexpr size_t kArenaSize = 64 * 1024;
    uint8_t* arena = static_cast<uint8_t*>(VirtualAlloc(nullptr, kArenaSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    EXPECT_TRUE(arena != nullptr);

    // Layout helper inside arena
    size_t cursor = 0;
    auto alloc_aligned = [&](size_t sz, size_t align = 8) -> uint8_t* {
        cursor = (cursor + align - 1) & ~(align - 1);
        uint8_t* p = arena + cursor;
        cursor += sz;
        return p;
    };
    auto put_str = [&](const char* s) -> uint64_t {
        const size_t n = std::strlen(s) + 1;
        uint8_t* p = alloc_aligned(n, 1);
        std::memcpy(p, s, n);
        return reinterpret_cast<uint64_t>(p);
    };

    const char* names[5] = {
        "DataContainer",
        "EntityData",
        "ClientSoldierEntity",
        "ClientVehicleEntity",
        "StaticModelGroupEntityData"
    };

    // Build 5 linked ClassInfo nodes + 1 field on ClientSoldierEntity
    auto* field_data = reinterpret_cast<fc::bf1::rtti::RawFieldInfoData*>(
        alloc_aligned(sizeof(fc::bf1::rtti::RawFieldInfoData)));
    field_data->name_ptr = put_str("Health");
    field_data->flags = 0;
    field_data->field_offset = 0x20;
    field_data->field_type_ptr = 0;

    fc::bf1::rtti::RawClassInfo* nodes[5]{};
    fc::bf1::rtti::RawClassInfoData* datas[5]{};

    for (int i = 0; i < 5; ++i) {
        datas[i] = reinterpret_cast<fc::bf1::rtti::RawClassInfoData*>(
            alloc_aligned(sizeof(fc::bf1::rtti::RawClassInfoData)));
        nodes[i] = reinterpret_cast<fc::bf1::rtti::RawClassInfo*>(
            alloc_aligned(sizeof(fc::bf1::rtti::RawClassInfo)));

        datas[i]->base.name_ptr = put_str(names[i]);
        datas[i]->base.flags = static_cast<uint16_t>(fc::bf1::rtti::kBasicTypeClass << 4);
        datas[i]->base.total_size = static_cast<uint16_t>(0x100 + i * 0x20);
        datas[i]->base.alignment = 16;
        datas[i]->base.field_count = (i == 2) ? 1 : 0;
        datas[i]->fields_ptr = (i == 2) ? reinterpret_cast<uint64_t>(field_data) : 0;

        nodes[i]->base.info_data_ptr = reinterpret_cast<uint64_t>(datas[i]);
        nodes[i]->class_id = static_cast<uint16_t>(100 + i);
        nodes[i]->last_sub_class_id = static_cast<uint16_t>(105 + i);
    }

    // Link head=nodes[0] -> nodes[1] -> nodes[2] -> nodes[3] -> nodes[4] -> null
    for (int i = 0; i < 4; ++i) {
        nodes[i]->base.next_ptr = reinterpret_cast<uint64_t>(nodes[i + 1]);
    }
    nodes[2]->super_ptr = reinterpret_cast<uint64_t>(nodes[1]);

    // Global pointer g_FirstTypeInfo pointing to nodes[0]
    auto* g_first_ptr = reinterpret_cast<uint64_t*>(alloc_aligned(sizeof(uint64_t)));
    *g_first_ptr = reinterpret_cast<uint64_t>(nodes[0]);

    fc::bf1::rtti::TypeInfoCatalog cat;
    EXPECT_TRUE(fc::bf1::rtti::discover_in_memory_range(
        reinterpret_cast<uintptr_t>(arena), kArenaSize, cat,
        {"ClientSoldierEntity"}, 3));

    EXPECT_TRUE(cat.discovery.found);
    EXPECT_TRUE(cat.discovery.first_type_info_va == reinterpret_cast<uintptr_t>(nodes[0]));
    EXPECT_TRUE(cat.discovery.first_type_info_ptr_va == reinterpret_cast<uintptr_t>(g_first_ptr));
    EXPECT_TRUE(cat.types.size() == 5);

    const auto* soldier = cat.find_by_name("ClientSoldierEntity");
    EXPECT_TRUE(soldier != nullptr);
    EXPECT_TRUE(soldier->is_class);
    EXPECT_TRUE(soldier->class_id == 102);
    EXPECT_TRUE(soldier->super_name == "EntityData");
    EXPECT_TRUE(soldier->fields.size() == 1 && soldier->fields[0].name == "Health" && soldier->fields[0].offset == 0x20);
    EXPECT_TRUE(cat.find_by_class_id(103) != nullptr && cat.find_by_class_id(103)->name == "ClientVehicleEntity");

    // Verify JSON export
    auto tmp_json = std::filesystem::temp_directory_path() / L"fc_test_typeinfo.json";
    EXPECT_TRUE(fc::bf1::rtti::dump_catalog_to_json(cat, nullptr, tmp_json.wstring()));
    std::ifstream ifs(tmp_json);
    std::stringstream ss;
    ss << ifs.rdbuf();
    const std::string dumped = ss.str();
    EXPECT_TRUE(dumped.find("\"type_count\": 5") != std::string::npos);
    EXPECT_TRUE(dumped.find("\"ClientSoldierEntity\"") != std::string::npos);
    EXPECT_TRUE(dumped.find("\"Health\"") != std::string::npos);

    std::error_code ec;
    std::filesystem::remove(tmp_json, ec);
    VirtualFree(arena, 0, MEM_RELEASE);
}

static int g_vt_orig_calls = 0;
static int g_vt_detour_calls = 0;
static fc::hook::VTableHook* g_vt_test_hook = nullptr;

static int __fastcall vt_dummy_orig(void* /*self*/, int x) {
    ++g_vt_orig_calls;
    return x + 10;
}

static int __fastcall vt_dummy_detour(void* self, int x) {
    fc::hook::VTableHook::ScopedCall guard(*g_vt_test_hook);
    ++g_vt_detour_calls;
    auto orig = g_vt_test_hook->original<int(__fastcall*)(void*, int)>();
    return orig(self, x) * 2;
}

void test_vtable_hook() {
    g_vt_orig_calls = 0;
    g_vt_detour_calls = 0;
    void* fake_vtable[4] = {
        reinterpret_cast<void*>(&vt_dummy_orig),
        reinterpret_cast<void*>(&vt_dummy_orig),
        nullptr,
        nullptr
    };

    fc::hook::VTableHook vh;
    g_vt_test_hook = &vh;

    // EXPECT out-of-range check must fail closed
    EXPECT_TRUE(!vh.install("bad_range", reinterpret_cast<uintptr_t>(fake_vtable), 1,
                            reinterpret_cast<void*>(&vt_dummy_detour), 0x10000, 0x1000));
    EXPECT_TRUE(!vh.is_installed());

    // Valid install
    EXPECT_TRUE(vh.install("good_slot", reinterpret_cast<uintptr_t>(fake_vtable), 1,
                           reinterpret_cast<void*>(&vt_dummy_detour)));
    EXPECT_TRUE(vh.is_installed());

    auto fn = reinterpret_cast<int(__fastcall*)(void*, int)>(fake_vtable[1]);
    EXPECT_TRUE(fn(nullptr, 5) == 30); // (5 + 10) * 2
    EXPECT_TRUE(g_vt_detour_calls == 1 && g_vt_orig_calls == 1);

    // Uninstall restores original pointer cleanly
    vh.uninstall();
    EXPECT_TRUE(!vh.is_installed());
    EXPECT_TRUE(fake_vtable[1] == reinterpret_cast<void*>(&vt_dummy_orig));
    fn = reinterpret_cast<int(__fastcall*)(void*, int)>(fake_vtable[1]);
    EXPECT_TRUE(fn(nullptr, 5) == 15);
    g_vt_test_hook = nullptr;
}

static fc::hook::StubHook* g_stub_test_hook = nullptr;
static int __fastcall stub_orig_target(int x) { return x + 7; }
static int __fastcall stub_detour_fn(int x) {
    fc::hook::StubHook::ScopedCall guard(*g_stub_test_hook);
    auto orig = g_stub_test_hook->original<int(__fastcall*)(int)>();
    return orig(x) * 3;
}

void test_stub_hook() {
    // Allocate RWX page containing a synthetic `E9 rel32` + 0xCC-padded stub and a nearby target thunk
    uint8_t* page = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    EXPECT_TRUE(page != nullptr);
    std::memset(page, 0xCC, 4096);

    // Put absolute jump to stub_orig_target at page + 0x100
    uint8_t* target_thunk = page + 0x100;
    target_thunk[0] = 0xFF;
    target_thunk[1] = 0x25;
    std::memset(target_thunk + 2, 0, 4);
    uint64_t orig_va = reinterpret_cast<uint64_t>(&stub_orig_target);
    std::memcpy(target_thunk + 6, &orig_va, 8);

    // Put `E9 rel32` stub at page + 0x00 jumping to target_thunk (+0x100)
    page[0] = 0xE9;
    int32_t rel = static_cast<int32_t>((page + 0x100) - (page + 5));
    std::memcpy(page + 1, &rel, 4);
    FlushInstructionCache(GetCurrentProcess(), page, 4096);

    auto call_stub = reinterpret_cast<int(__fastcall*)(int)>(page);
    EXPECT_TRUE(call_stub(3) == 10);

    fc::hook::StubHook sh;
    g_stub_test_hook = &sh;
    EXPECT_TRUE(sh.install("test_stub", reinterpret_cast<uintptr_t>(page), reinterpret_cast<void*>(&stub_detour_fn)));
    EXPECT_TRUE(sh.is_installed());
    EXPECT_TRUE(call_stub(3) == 30); // (3 + 7) * 3

    sh.uninstall();
    EXPECT_TRUE(!sh.is_installed());
    EXPECT_TRUE(call_stub(3) == 10); // Original bytes cleanly restored
    g_stub_test_hook = nullptr;

    VirtualFree(page, 0, MEM_RELEASE);
}

void test_world_composer_rules() {
    fc::bf1::factory::RuleAction act{};
    EXPECT_TRUE(fc::bf1::factory::WorldComposer::parse_action("delete", act) && act == fc::bf1::factory::RuleAction::Delete);
    EXPECT_TRUE(fc::bf1::factory::WorldComposer::parse_action("replace_mesh", act) && act == fc::bf1::factory::RuleAction::ReplaceMesh);
    EXPECT_TRUE(fc::bf1::factory::WorldComposer::parse_action("move", act) && act == fc::bf1::factory::RuleAction::Move);
    EXPECT_TRUE(fc::bf1::factory::WorldComposer::parse_action("disable_collision", act) && act == fc::bf1::factory::RuleAction::DisableCollision);
    EXPECT_TRUE(!fc::bf1::factory::WorldComposer::parse_action("invalid_op", act));

    fc::bf1::factory::WorldRule r{};
    r.action = fc::bf1::factory::RuleAction::Delete;
    r.entity_class = "ClientStaticModelEntity";
    r.match_asset = "wallplanks_01";
    r.has_bounds = true;
    r.center[0] = 214.0f; r.center[1] = 64.0f; r.center[2] = 127.0f;
    r.radius = 5.0f;

    const float near_pos[3] = {215.0f, 64.2f, 127.5f};
    const float far_pos[3]  = {250.0f, 64.0f, 127.0f};
    EXPECT_TRUE(fc::bf1::factory::WorldComposer::matches_rule(
        r, "ClientStaticModelEntity", "artassets/architecture/wallplanks_01/wallplanks_01_b_Mesh", 0x1234, near_pos));
    EXPECT_TRUE(!fc::bf1::factory::WorldComposer::matches_rule(
        r, "ClientStaticModelEntity", "artassets/architecture/wallplanks_01/wallplanks_01_b_Mesh", 0x1234, far_pos));
    EXPECT_TRUE(!fc::bf1::factory::WorldComposer::matches_rule(
        r, "ClientBreakableModelEntity", "artassets/architecture/wallplanks_01/wallplanks_01_b_Mesh", 0x1234, near_pos));

    fc::bf1::factory::WorldRule va_rule{};
    va_rule.entity_class = "*";
    va_rule.match_asset = "0xA9F7C0660";
    EXPECT_TRUE(fc::bf1::factory::WorldComposer::matches_rule(
        va_rule, "ClientStaticModelEntity", "anything", 0xA9F7C0660ULL, far_pos));
    EXPECT_TRUE(!fc::bf1::factory::WorldComposer::matches_rule(
        va_rule, "ClientStaticModelEntity", "anything", 0xA9F7C0661ULL, far_pos));

    fc::bf1::factory::WorldComposer wc;
    const uint64_t id1 = wc.add_rule(r);
    const uint64_t id2 = wc.add_rule(va_rule);
    EXPECT_TRUE(id1 == 1 && id2 == 2);
    EXPECT_TRUE(wc.list_rules().size() == 2);
    EXPECT_TRUE(wc.remove_rule(id1));
    EXPECT_TRUE(wc.list_rules().size() == 1);
    wc.clear_rules();
    EXPECT_TRUE(wc.list_rules().empty());
}

void test_asset_composer_rules() {
    using namespace fc::bf1::assets;

    AssetRuleKind kind{};
    EXPECT_TRUE(AssetComposer::parse_rule_kind("replace_weapon", kind) && kind == AssetRuleKind::ReplaceWeapon);
    EXPECT_TRUE(AssetComposer::parse_rule_kind("replace_soldier_part", kind) && kind == AssetRuleKind::ReplaceSoldierPart);
    EXPECT_TRUE(AssetComposer::parse_rule_kind("add_part", kind) && kind == AssetRuleKind::AddSoldierPart);
    EXPECT_TRUE(!AssetComposer::parse_rule_kind("invalid_action", kind));

    EXPECT_TRUE(std::string(AssetComposer::mesh_type_to_string(0)) == "Rigid");
    EXPECT_TRUE(std::string(AssetComposer::mesh_type_to_string(1)) == "Skinned");
    EXPECT_TRUE(std::string(AssetComposer::mesh_type_to_string(2)) == "Composite");
    EXPECT_TRUE(AssetComposer::icase_contains("xpack2/gameplay/weapons/mosinnagant1891/mosinnagant1891_mesh3p_Mesh", "MosinNagant1891"));
    EXPECT_TRUE(AssetComposer::is_root_level_bundle_path("xpack2/levels/mp/mp_tsaritsyn/mp_tsaritsyn"));
    EXPECT_TRUE(AssetComposer::is_root_level_bundle_path("Win32/levels/mp/mp_amiens/mp_amiens"));
    EXPECT_TRUE(!AssetComposer::is_root_level_bundle_path("weapons/gewehr98_1p_bpb"));
    EXPECT_TRUE(!AssetComposer::is_root_level_bundle_path("xpack2/levels/mp/mp_tsaritsyn/gameplay"));

    AssetComposer composer;
    AssetRule r1{};
    r1.kind = AssetRuleKind::ReplaceWeapon;
    r1.match = "active";
    r1.view = "both";
    r1.target_mesh = "mosinnagant1891_mesh3p_Mesh";
    const uint64_t id1 = composer.add_rule(r1);

    AssetRule r2{};
    r2.kind = AssetRuleKind::AddSoldierPart;
    r2.target_mesh = "ger_medic_classgear_Mesh";
    const uint64_t id2 = composer.add_rule(r2);

    EXPECT_TRUE(id1 != 0 && id2 > id1);
    EXPECT_TRUE(composer.list_rules().size() == 2);
    EXPECT_TRUE(composer.remove_rule(id1));
    EXPECT_TRUE(composer.list_rules().size() == 1);
    composer.clear_rules();
    EXPECT_TRUE(composer.list_rules().empty());
}

void test_conflict_solver_shared_vectors() {
    using namespace fc::conflict;

    // Locate tests/conflict_solver_vectors.json from CWD or parent directory
    std::filesystem::path vec_path = std::filesystem::path("tests") / "conflict_solver_vectors.json";
    if (!std::filesystem::exists(vec_path)) {
        vec_path = std::filesystem::path("..") / "tests" / "conflict_solver_vectors.json";
    }
    EXPECT_TRUE(std::filesystem::exists(vec_path));

    std::ifstream ifs(vec_path, std::ios::binary);
    EXPECT_TRUE(ifs.good());
    std::ostringstream ss;
    ss << ifs.rdbuf();
    const std::string raw = ss.str();

    std::string vectors_arr;
    EXPECT_TRUE(fc::json::extract_raw_param(raw, "vectors", vectors_arr));

    auto split_array = [](std::string_view arr) -> std::vector<std::string> {
        std::vector<std::string> out;
        size_t i = 0;
        fc::json::detail::skip_ws(arr, i);
        if (i >= arr.size() || arr[i] != '[') return out;
        ++i;
        while (i < arr.size()) {
            fc::json::detail::skip_ws(arr, i);
            if (i < arr.size() && arr[i] == ']') break;
            std::string elem;
            if (!fc::json::detail::skip_value(arr, i, elem)) break;
            out.push_back(std::move(elem));
            fc::json::detail::skip_ws(arr, i);
            if (i < arr.size() && arr[i] == ',') ++i;
            else break;
        }
        return out;
    };

    const auto vec_objs = split_array(vectors_arr);
    EXPECT_TRUE(vec_objs.size() == 10u);

    for (const auto& vobj : vec_objs) {
        std::string vname;
        EXPECT_TRUE(fc::json::extract_string_param(vobj, "name", vname));

        bool force_launch = false;
        fc::json::extract_bool_param(vobj, "force_launch", force_launch);

        std::string mods_arr;
        EXPECT_TRUE(fc::json::extract_raw_param(vobj, "mods", mods_arr));
        std::vector<ModManifest> manifests;
        for (const auto& mraw : split_array(mods_arr)) {
            ModManifest m{};
            EXPECT_TRUE(parse_mod_manifest_json(mraw, m));
            manifests.push_back(std::move(m));
        }

        const auto res = solve_mod_graph(manifests, force_launch);

        std::string exp_obj;
        EXPECT_TRUE(fc::json::extract_raw_param(vobj, "expect", exp_obj));

        bool exp_fatal = false, exp_sem = false, exp_norm = false, exp_force = false;
        EXPECT_TRUE(fc::json::extract_bool_param(exp_obj, "has_fatal_errors", exp_fatal));
        EXPECT_TRUE(fc::json::extract_bool_param(exp_obj, "has_semantic_conflicts", exp_sem));
        EXPECT_TRUE(fc::json::extract_bool_param(exp_obj, "can_launch_normally", exp_norm));
        EXPECT_TRUE(fc::json::extract_bool_param(exp_obj, "can_force_launch", exp_force));

        EXPECT_TRUE(res.has_fatal_errors() == exp_fatal);
        EXPECT_TRUE(res.has_semantic_conflicts() == exp_sem);
        EXPECT_TRUE(res.can_launch_normally() == exp_norm);
        EXPECT_TRUE(res.can_force_launch() == exp_force);

        std::string exp_order_arr;
        EXPECT_TRUE(fc::json::extract_raw_param(exp_obj, "load_order", exp_order_arr));
        const auto exp_order_raw = split_array(exp_order_arr);
        EXPECT_TRUE(res.load_order.size() == exp_order_raw.size());
        for (size_t k = 0; k < exp_order_raw.size() && k < res.load_order.size(); ++k) {
            std::string id;
            size_t p = 0;
            EXPECT_TRUE(fc::json::detail::parse_string(exp_order_raw[k], p, id));
            EXPECT_TRUE(res.load_order[k] == id);
        }

        std::string exp_states_obj;
        EXPECT_TRUE(fc::json::extract_raw_param(exp_obj, "states", exp_states_obj));
        for (const auto& m : res.mods) {
            std::string exp_st;
            if (fc::json::extract_string_param(exp_states_obj, m.id, exp_st)) {
                EXPECT_TRUE(std::string(lifecycle_state_to_string(m.state)) == exp_st);
            }
        }

        std::string exp_kinds_arr;
        EXPECT_TRUE(fc::json::extract_raw_param(exp_obj, "diagnostic_kinds", exp_kinds_arr));
        const auto exp_kinds_raw = split_array(exp_kinds_arr);
        EXPECT_TRUE(res.diagnostics.size() == exp_kinds_raw.size());
        for (size_t k = 0; k < exp_kinds_raw.size() && k < res.diagnostics.size(); ++k) {
            std::string kind;
            size_t p = 0;
            EXPECT_TRUE(fc::json::detail::parse_string(exp_kinds_raw[k], p, kind));
            EXPECT_TRUE(res.diagnostics[k].kind == kind);
        }

        const std::string diag_json = format_diagnostics_json(res, "runtime");
        EXPECT_TRUE(diag_json.find("\"stage_completed\":\"runtime\"") != std::string::npos);
    }
}

using SampleMathFn = int (*)(int, int);

volatile int g_hook_sink = 0;

__attribute__((noinline))
int sample_hook_target_a(int x, int y) {
    asm volatile("nop\nnop\nnop\nnop\nnop\nnop\nnop\nnop\n");
    g_hook_sink = x + y;
    return x * 3 + y;
}

__attribute__((noinline))
int sample_hook_target_b(int x, int y) {
    asm volatile("nop\nnop\nnop\nnop\nnop\nnop\nnop\nnop\n");
    g_hook_sink = x - y;
    return x * 5 + y;
}

SampleMathFn g_orig_plus100 = nullptr;
int detour_plus100(int x, int y) {
    return g_orig_plus100(x, y) + 100;
}

SampleMathFn g_orig_double_x = nullptr;
int detour_double_x(int x, int y) {
    return g_orig_double_x(x * 2, y);
}

SampleMathFn g_orig_b = nullptr;
int detour_b_add7(int x, int y) {
    return g_orig_b(x, y) + 7;
}

void test_inline_hook_chaining_and_audit() {
    using namespace fc::core;
    InlineHookManager mgr;

    SampleMathFn volatile call_a = &sample_hook_target_a;
    EXPECT_TRUE(call_a(10, 5) == 35);

    // 1. EXPECT mismatch must fail cleanly without patching
    const uint8_t bad_expect[4] = {0xCC, 0xCC, 0xCC, 0xCC};
    void* dummy_tramp = nullptr;
    uint64_t bad_id = 0;
    std::string err;
    EXPECT_TRUE(!mgr.install("mod-bad", reinterpret_cast<uintptr_t>(&sample_hook_target_a),
                             reinterpret_cast<void*>(&detour_plus100), &dummy_tramp,
                             bad_expect, sizeof(bad_expect), 0, bad_id, err));
    EXPECT_TRUE(mgr.active_hook_count() == 0);
    EXPECT_TRUE(call_a(10, 5) == 35);

    // 2. Install lower-priority (prio=10) detour first
    uint64_t h1 = 0;
    void* t1 = nullptr;
    EXPECT_TRUE(mgr.install("mod-a", reinterpret_cast<uintptr_t>(&sample_hook_target_a),
                            reinterpret_cast<void*>(&detour_plus100), &t1,
                            nullptr, 0, 10, h1, err));
    g_orig_plus100 = reinterpret_cast<SampleMathFn>(t1);
    EXPECT_TRUE(call_a(10, 5) == 135);

    // 3. Install higher-priority (prio=0) detour second -> must execute BEFORE prio=10!
    // (10 * 2) * 3 + 5 + 100 = 165
    uint64_t h2 = 0;
    void* t2 = nullptr;
    EXPECT_TRUE(mgr.install("mod-b", reinterpret_cast<uintptr_t>(&sample_hook_target_a),
                            reinterpret_cast<void*>(&detour_double_x), &t2,
                            nullptr, 0, 0, h2, err));
    g_orig_double_x = reinterpret_cast<SampleMathFn>(t2);
    EXPECT_TRUE(mgr.active_hook_count() == 2);
    EXPECT_TRUE(mgr.active_target_count() == 1);
    EXPECT_TRUE(call_a(10, 5) == 165);

    // 4. Integrity check passes while untouched
    EXPECT_TRUE(mgr.verify_integrity().empty());

    // 5. Non-LIFO uninstall (remove h1 while h2 remains active) -> (10 * 2) * 3 + 5 = 65
    EXPECT_TRUE(mgr.uninstall(h1));
    EXPECT_TRUE(mgr.active_hook_count() == 1);
    EXPECT_TRUE(call_a(10, 5) == 65);

    // 6. Remove last hook -> original bytes restored -> 35
    EXPECT_TRUE(mgr.uninstall(h2));
    EXPECT_TRUE(mgr.active_hook_count() == 0);
    EXPECT_TRUE(mgr.active_target_count() == 0);
    EXPECT_TRUE(call_a(10, 5) == 35);
}

void test_resource_registry_arbitration_and_rollback() {
    using namespace fc::core;
    InlineHookManager hooks;
    ResourceRegistry reg(&hooks);

    SampleMathFn volatile call_a = &sample_hook_target_a;
    SampleMathFn volatile call_b = &sample_hook_target_b;
    EXPECT_TRUE(call_a(4, 1) == 13);
    EXPECT_TRUE(call_b(4, 1) == 21);

    // 1. Resource claim EXCLUSIVE collision + FcConflictInfo + Observe non-conflict
    FcConflictInfo ci{};
    ci.struct_size = sizeof(ci);
    EXPECT_TRUE(reg.claim_resource("mod-a", "sparta:localeState", FC_ACCESS_REPLACE, 0, &ci) == FC_OK);
    EXPECT_TRUE(reg.claim_resource("mod-obs", "sparta:localeState", FC_ACCESS_OBSERVE, 0, &ci) == FC_OK);
    EXPECT_TRUE(reg.claim_resource("mod-b", "sparta:localeState", FC_ACCESS_REPLACE, 0, &ci) == FC_ERR_CONFLICT);
    EXPECT_TRUE(std::string(ci.existing_owner) == "mod-a");
    EXPECT_TRUE(std::string(ci.resource_key) == "sparta:localestate");

    std::string owner;
    EXPECT_TRUE(reg.is_resource_claimed("sparta:localeState", owner) && owner == "mod-a");

    // 2. Exclusive native inline hook collision
    void* t_a = nullptr;
    uint64_t hid_a = 0;
    EXPECT_TRUE(reg.hook_inline("mod-a", reinterpret_cast<uintptr_t>(&sample_hook_target_a),
                                reinterpret_cast<void*>(&detour_plus100), &t_a,
                                nullptr, 0, FC_ACCESS_REPLACE, 0, &hid_a, &ci) == FC_OK);
    g_orig_plus100 = reinterpret_cast<SampleMathFn>(t_a);
    EXPECT_TRUE(call_a(4, 1) == 113);

    void* t_fail = nullptr;
    uint64_t hid_fail = 0;
    FcConflictInfo hook_ci{};
    hook_ci.struct_size = sizeof(hook_ci);
    EXPECT_TRUE(reg.hook_inline("mod-b", reinterpret_cast<uintptr_t>(&sample_hook_target_a),
                                reinterpret_cast<void*>(&detour_double_x), &t_fail,
                                nullptr, 0, FC_ACCESS_LAYER, 0, &hid_fail, &hook_ci) == FC_ERR_CONFLICT);
    EXPECT_TRUE(std::string(hook_ci.existing_owner) == "mod-a");

    // 3. Per-mod atomic rollback: mod-b claims a resource + hooks target_b, then rolls back cleanly
    void* t_b = nullptr;
    uint64_t hid_b = 0;
    EXPECT_TRUE(reg.claim_resource("mod-b", "cap:custom.b", FC_ACCESS_REPLACE, 0, nullptr) == FC_OK);
    EXPECT_TRUE(reg.hook_inline("mod-b", reinterpret_cast<uintptr_t>(&sample_hook_target_b),
                                reinterpret_cast<void*>(&detour_b_add7), &t_b,
                                nullptr, 0, FC_ACCESS_REPLACE, 0, &hid_b, nullptr) == FC_OK);
    g_orig_b = reinterpret_cast<SampleMathFn>(t_b);
    EXPECT_TRUE(call_b(4, 1) == 28);

    reg.rollback_mod("mod-b");
    EXPECT_TRUE(!reg.is_resource_claimed("cap:custom.b", owner));
    EXPECT_TRUE(call_b(4, 1) == 21); // Restored!
    EXPECT_TRUE(call_a(4, 1) == 113); // mod-a completely untouched!

    // 4. External Byte Integrity Audit catches unmanaged memory overwrite
    auto* target_bytes = reinterpret_cast<uint8_t*>(&sample_hook_target_a);
    const uint8_t saved_b0 = target_bytes[0];
    DWORD old_prot = 0;
    EXPECT_TRUE(VirtualProtect(target_bytes, 1, PAGE_EXECUTE_READWRITE, &old_prot) != 0);
    target_bytes[0] = 0x90u; // Simulate rogue black-box overwrite
    FlushInstructionCache(GetCurrentProcess(), target_bytes, 1);

    const auto audit = reg.audit_managed_hooks();
    EXPECT_TRUE(audit.size() == 1u && audit[0].kind == "external_memory_collision");

    target_bytes[0] = saved_b0;
    FlushInstructionCache(GetCurrentProcess(), target_bytes, 1);
    DWORD dummy = 0;
    VirtualProtect(target_bytes, 1, old_prot, &dummy);

    reg.rollback_mod("mod-a");
    EXPECT_TRUE(call_a(4, 1) == 13);
    EXPECT_TRUE(hooks.active_hook_count() == 0);
}

void test_declarative_rules_extraction_and_conflict() {
    using namespace fc::conflict;

    const char* rule_json_a = R"({
        "world_rules": [
            { "action": "delete", "entity_class": "ClientStaticModelEntity", "match_asset": "wallplanks_01" }
        ],
        "asset_rules": [
            { "kind": "replace_weapon", "match": "M1911", "view": "both", "target": "peacekeeper_mesh" },
            { "kind": "add_soldier_part", "target": "ger_medic_gear" }
        ]
    })";
    const char* rule_json_b = R"({
        "world_rules": [
            { "action": "move", "entity_class": "ClientStaticModelEntity", "match_asset": "wallplanks_01" }
        ],
        "asset_rules": [
            { "kind": "replace_weapon", "match": "M1911", "view": "both", "target": "kolibri_mesh" },
            { "kind": "add_soldier_part", "target": "ger_medic_gear" }
        ]
    })";

    ModManifest a{};
    a.id = "rule-mod-a";
    a.enabled = true;
    EXPECT_TRUE(extract_rule_claims_from_json(rule_json_a, a.capabilities));
    EXPECT_TRUE(a.capabilities.size() == 3u);

    ModManifest b{};
    b.id = "rule-mod-b";
    b.enabled = true;
    EXPECT_TRUE(extract_rule_claims_from_json(rule_json_b, b.capabilities));
    EXPECT_TRUE(b.capabilities.size() == 3u);

    const auto res = solve_mod_graph({a, b}, false);
    EXPECT_TRUE(!res.has_fatal_errors());
    EXPECT_TRUE(res.has_semantic_conflicts());
    EXPECT_TRUE(res.can_force_launch());

    int replace_conflicts = 0;
    int shared_adds = 0;
    for (const auto& d : res.diagnostics) {
        if (d.kind == "semantic_replace_conflict") ++replace_conflicts;
        if (d.kind == "shared_resource" && d.resource == "rule:asset:soldier_part_add:ger_medic_gear") ++shared_adds;
    }
    EXPECT_TRUE(replace_conflicts == 2); // weapon + world rule collisions
    EXPECT_TRUE(shared_adds == 1);       // additive soldier part coexists cleanly
}

using TestLoadLibraryExWFn = HMODULE (WINAPI*)(LPCWSTR, HANDLE, DWORD);
void* volatile g_test_orig_ll_ex_w = nullptr;
std::atomic<int> g_test_ll_redirect_hits{0};

HMODULE WINAPI test_ll_ex_w_detour(LPCWSTR lpLibFileName, HANDLE hFile, DWORD dwFlags) {
    void* raw = InterlockedCompareExchangePointer(&g_test_orig_ll_ex_w, nullptr, nullptr);
    auto orig = reinterpret_cast<TestLoadLibraryExWFn>(reinterpret_cast<uintptr_t>(raw));
    if (lpLibFileName && wcsstr(lpLibFileName, L"__fc_synthetic_2042LSX_test__.dll") != nullptr) {
        g_test_ll_redirect_hits.fetch_add(1, std::memory_order_acq_rel);
        return orig(L"kernel32.dll", nullptr, 0);
    }
    return orig(lpLibFileName, hFile, dwFlags);
}

using TestWs2ConnectFn = int (WINAPI*)(uintptr_t, const void*, int);
void* volatile g_test_orig_ws2_connect = nullptr;

int WINAPI test_ws2_connect_detour(uintptr_t s, const void* name, int namelen) {
    void* raw = InterlockedCompareExchangePointer(&g_test_orig_ws2_connect, nullptr, nullptr);
    auto orig = reinterpret_cast<TestWs2ConnectFn>(reinterpret_cast<uintptr_t>(raw));
    return orig(s, name, namelen);
}

void test_inline_hook_win32_loader_and_ws2_prologues() {
    fc::core::InlineHookManager mgr;

    HMODULE hKbase = GetModuleHandleW(L"kernelbase.dll");
    if (!hKbase) hKbase = GetModuleHandleW(L"kernel32.dll");
    FARPROC pLoadLibExW = hKbase ? GetProcAddress(hKbase, "LoadLibraryExW") : nullptr;
    EXPECT_TRUE(pLoadLibExW != nullptr);

    HMODULE hWs2 = LoadLibraryW(L"ws2_32.dll");
    FARPROC pConnect = hWs2 ? GetProcAddress(hWs2, "connect") : nullptr;
    EXPECT_TRUE(pConnect != nullptr);

    uint8_t orig_ll_bytes[16]{};
    uint8_t orig_ws2_bytes[16]{};
    std::memcpy(orig_ll_bytes, reinterpret_cast<const void*>(pLoadLibExW), sizeof(orig_ll_bytes));
    std::memcpy(orig_ws2_bytes, reinterpret_cast<const void*>(pConnect), sizeof(orig_ws2_bytes));

    uint64_t ll_id = 0;
    uint64_t ws2_id = 0;
    std::string err;
    g_test_ll_redirect_hits.store(0, std::memory_order_release);

    EXPECT_TRUE(mgr.install("test_host", reinterpret_cast<uintptr_t>(pLoadLibExW),
                            reinterpret_cast<void*>(&test_ll_ex_w_detour),
                            const_cast<void**>(&g_test_orig_ll_ex_w),
                            nullptr, 0, -100, ll_id, err));
    EXPECT_TRUE(ll_id != 0);

    EXPECT_TRUE(mgr.install("test_host", reinterpret_cast<uintptr_t>(pConnect),
                            reinterpret_cast<void*>(&test_ws2_connect_detour),
                            const_cast<void**>(&g_test_orig_ws2_connect),
                            nullptr, 0, -100, ws2_id, err));
    EXPECT_TRUE(ws2_id != 0);

    // Call LoadLibraryExW with LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS (0x1100)
    // on a nonexistent path; detour should intercept and redirect cleanly.
    HMODULE redirected = LoadLibraryExW(
        L"Z:\\__fc_nonexistent_dir__\\__fc_synthetic_2042LSX_test__.dll",
        nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    EXPECT_TRUE(redirected != nullptr);
    EXPECT_TRUE(g_test_ll_redirect_hits.load(std::memory_order_acquire) == 1);
    if (redirected) FreeLibrary(redirected);

    // Also verify LoadLibraryW routes through kernelbase!LoadLibraryExW.
    HMODULE redirected_w = LoadLibraryW(L"Z:\\__fc_nonexistent_dir__\\__fc_synthetic_2042LSX_test__.dll");
    EXPECT_TRUE(redirected_w != nullptr);
    EXPECT_TRUE(g_test_ll_redirect_hits.load(std::memory_order_acquire) == 2);
    if (redirected_w) FreeLibrary(redirected_w);

    EXPECT_TRUE(mgr.uninstall(ws2_id));
    EXPECT_TRUE(mgr.uninstall(ll_id));
    EXPECT_TRUE(std::memcmp(orig_ll_bytes, reinterpret_cast<const void*>(pLoadLibExW), sizeof(orig_ll_bytes)) == 0);
    EXPECT_TRUE(std::memcmp(orig_ws2_bytes, reinterpret_cast<const void*>(pConnect), sizeof(orig_ws2_bytes)) == 0);
}

} // namespace

int main() {
    struct Case { const char* name; void (*fn)(); };
    const Case cases[] = {
        {"logger", test_logger},
        {"safe_memory", test_safe_memory},
        {"pe_fingerprint", test_pe_fingerprint},
        {"pattern_scanner", test_pattern_scanner},
        {"hook_hub", test_hook_hub},
        {"vtable_hook", test_vtable_hook},
        {"stub_hook", test_stub_hook},
        {"ipc_server", test_ipc_server},
        {"synthetic_bf1_rtti_probe", test_synthetic_bf1_rtti_probe},
        {"world_composer_rules", test_world_composer_rules},
        {"asset_composer_rules", test_asset_composer_rules},
        {"conflict_solver_shared_vectors", test_conflict_solver_shared_vectors},
        {"inline_hook_chaining_and_audit", test_inline_hook_chaining_and_audit},
        {"resource_registry_arbitration_and_rollback", test_resource_registry_arbitration_and_rollback},
        {"declarative_rules_extraction_and_conflict", test_declarative_rules_extraction_and_conflict},
        {"inline_hook_win32_loader_and_ws2_prologues", test_inline_hook_win32_loader_and_ws2_prologues}
    };

    for (const auto& c : cases) {
        const int before = g_failed;
        c.fn();
        if (g_failed == before) {
            std::cout << "[PASS] " << c.name << "\n";
        }
    }

    if (g_failed != 0) {
        std::cerr << "Tests failed: " << g_failed << "\n";
        return 1;
    }
    std::cout << "All " << std::size(cases) << " test suites passed.\n";
    return 0;
}
