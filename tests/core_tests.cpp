#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winioctl.h>
#include <bcrypt.h>

#include "bf1/assets/asset_composer.hpp"
#include "bf1/camera/camera_controller.hpp"
#include "bf1/factory/world_composer.hpp"
#include "bf1/lsx/lsx_crypto.hpp"
#include "bf1/lsx/native_lsx_server.hpp"
#include "bf1/lsx/offline_bootstrap.hpp"
#include "bf1/tick/engine_tick_pump.hpp"
#include "bf1/typeinfo/typeinfo_scanner.hpp"
#include "core/conflict_solver.hpp"
#include "core/exit_intent.hpp"
#include "core/external_asset.hpp"
#include "core/hook_hub.hpp"
#include "core/inline_hook.hpp"
#include "core/startup_headroom.hpp"
#include "core/ipc_server.hpp"
#include "core/json_mini.hpp"
#include "core/log.hpp"
#include "core/memory.hpp"
#include "core/mod_audit.hpp"
#include "core/mod_manager.hpp"
#include "core/mod_state.hpp"
#include "core/install_root.hpp"
#include "core/state_migration.hpp"
#include "core/pattern_scanner.hpp"
#include "core/pe_info.hpp"
#include "core/resource_registry.hpp"
#include "core/vtable_hook.hpp"
#include "server_core.hpp"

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

void test_startup_headroom() {
    const auto anchor = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    void* held = nullptr;
    MEMORY_BASIC_INFORMATION region{};
    {
        fc::core::StartupHeadroom headroom;
        EXPECT_TRUE(!headroom.reserve(0));
        EXPECT_TRUE(headroom.reserve(anchor));
        EXPECT_TRUE(!headroom.reserve(anchor));
        EXPECT_TRUE(VirtualQuery(headroom.base(), &region, sizeof(region)) != 0);
        EXPECT_TRUE(region.State == MEM_RESERVE && region.AllocationProtect == PAGE_NOACCESS);
        EXPECT_TRUE(headroom.release() && !headroom.base());
        EXPECT_TRUE(headroom.release());
        EXPECT_TRUE(headroom.reserve(anchor));
        held = headroom.base();
    }
    EXPECT_TRUE(VirtualQuery(held, &region, sizeof(region)) != 0 && region.State == MEM_FREE);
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
    srv.register_method("echo_queue", [&srv](const std::string&, std::string& res, std::string& err) {
        auto fut = srv.engine_queue().enqueue([]() { return 12345; });
        const auto outcome = fut.get();
        if (outcome.status != fc::ipc::EngineTaskStatus::Completed) {
            err = fc::ipc::engine_task_status_to_string(outcome.status);
            return false;
        }
        res = "{\"val\":" + std::to_string(outcome.value) + "}";
        return true;
    });

    EXPECT_TRUE(srv.start(pipe_name));
    Sleep(50);

    // Duplicate pipe name must fail closed at kernel level (FILE_FLAG_FIRST_PIPE_INSTANCE)
    fc::ipc::PipeServer dup_srv;
    EXPECT_TRUE(!dup_srv.start(pipe_name));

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
        // The previous client can close before the server has recycled its single pipe instance.
        EXPECT_TRUE(WaitNamedPipeW(pipe_name.c_str(), 2000));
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
    EXPECT_TRUE(vec_objs.size() == 32u);

    for (const auto& vobj : vec_objs) {
        std::string vname;
        EXPECT_TRUE(fc::json::extract_string_param(vobj, "name", vname));

        SolveOptions sopts{};
        fc::json::extract_bool_param(vobj, "force_launch", sopts.force_launch);
        std::string rp_str;
        if (fc::json::extract_string_param(vobj, "runtime_profile", rp_str) && !rp_str.empty()) {
            sopts.runtime_profile = rp_str;
        }
        std::string hb_str;
        if (fc::json::extract_string_param(vobj, "host_build", hb_str) && !hb_str.empty()) {
            sopts.host_build = hb_str;
        }
        std::string hp_str;
        if (fc::json::extract_string_param(vobj, "host_profile", hp_str) && !hp_str.empty()) {
            sopts.host_profile = hp_str;
        }

        std::string mods_arr;
        EXPECT_TRUE(fc::json::extract_raw_param(vobj, "mods", mods_arr));
        std::vector<ModManifest> manifests;
        for (const auto& mraw : split_array(mods_arr)) {
            ModManifest m{};
            EXPECT_TRUE(parse_mod_manifest_json(mraw, m));
            manifests.push_back(std::move(m));
        }

        const auto res = solve_mod_graph(manifests, sopts);

        std::string exp_obj;
        EXPECT_TRUE(fc::json::extract_raw_param(vobj, "expect", exp_obj));

        std::string exp_slots;
        if (fc::json::extract_string_param(exp_obj, "network_slots", exp_slots)) {
            EXPECT_TRUE(res.network_slots == exp_slots);
        }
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

        std::string exp_tiers_obj;
        if (fc::json::extract_raw_param(exp_obj, "network_tiers", exp_tiers_obj)) {
            for (const auto& m : res.mods) {
                std::string exp_tier;
                if (fc::json::extract_string_param(exp_tiers_obj, m.id, exp_tier)) {
                    EXPECT_TRUE(std::string(network_tier_to_string(m.network_tier)) == exp_tier);
                }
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

void test_inline_hook_live_slab_isolation() {
    fc::core::InlineHookManager mgr;
    auto sealed_base = [](void* stub) -> void* {
        MEMORY_BASIC_INFORMATION code{}, slots{};
        if (!VirtualQuery(stub, &code, sizeof(code)) || code.Protect != PAGE_EXECUTE_READ ||
            code.BaseAddress != code.AllocationBase) return nullptr;
        auto* data = static_cast<uint8_t*>(code.BaseAddress) + code.RegionSize;
        if (!VirtualQuery(data, &slots, sizeof(slots)) || slots.Protect != PAGE_READWRITE ||
            slots.AllocationBase != code.AllocationBase) return nullptr;
        return code.AllocationBase;
    };

    std::string err;
    uint64_t a = 0;
    void* first = nullptr;
    EXPECT_TRUE(mgr.install("a", reinterpret_cast<uintptr_t>(&sample_hook_target_a),
                            reinterpret_cast<void*>(&detour_plus100), &first, nullptr, 0, 0, a, err));
    g_orig_plus100 = reinterpret_cast<SampleMathFn>(first);
    void* live_page = sealed_base(first);
    EXPECT_TRUE(live_page != nullptr);

    // Only the caller executes A; only the installer patches B. Do not race a prologue rewrite.
    std::atomic<unsigned> calls{0};
    bool correct = true;
    std::jthread caller([&](std::stop_token stop) {
        SampleMathFn volatile call_a = &sample_hook_target_a;
        while (!stop.stop_requested()) {
            if (call_a(10, 5) != 135) correct = false;
            ++calls;
        }
    });
    for (int i = 0; !calls.load() && i < 1000; ++i) Sleep(1);
    EXPECT_TRUE(calls.load() != 0);
    const auto target_b = reinterpret_cast<uintptr_t>(&sample_hook_target_b);
    for (int i = 0; i < 64; ++i) {
        uint64_t b = 0, layer = 0;
        void* next = nullptr;
        void* chained = nullptr;
        EXPECT_TRUE(mgr.install("b", target_b, reinterpret_cast<void*>(&detour_b_add7),
                                &next, nullptr, 0, 10, b, err));
        void* new_page = sealed_base(next);
        EXPECT_TRUE(new_page && new_page != live_page);
        EXPECT_TRUE(mgr.install("layer", target_b, reinterpret_cast<void*>(&detour_double_x),
                                &chained, nullptr, 0, 0, layer, err));
        void* layer_page = sealed_base(chained);
        EXPECT_TRUE(layer_page && layer_page != live_page && layer_page != new_page);
        EXPECT_TRUE(sealed_base(first) == live_page && sealed_base(next) == new_page);
        EXPECT_TRUE(mgr.uninstall(layer) && mgr.uninstall(b));
    }
    caller.request_stop();
    caller.join();
    EXPECT_TRUE(correct && mgr.verify_integrity().empty());
    EXPECT_TRUE(mgr.uninstall(a));
    EXPECT_TRUE(sealed_base(first) == live_page);
    EXPECT_TRUE(mgr.shutdown());
    MEMORY_BASIC_INFORMATION released{};
    EXPECT_TRUE(VirtualQuery(first, &released, sizeof(released)) && released.State == MEM_FREE);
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
    ci.struct_size = sizeof(ci) - 1;
    EXPECT_TRUE(reg.claim_resource("a", "cap:small", FC_ACCESS_REPLACE, 0, &ci) == FC_ERR_BUFFER_TOO_SMALL);
    ci.struct_size = sizeof(ci);
    EXPECT_TRUE(reg.claim_resource("a", "cap:small", FC_ACCESS_REPLACE, 0, &ci) == FC_ERR_ABI_MISMATCH);
    ci.abi_version = FC_SDK_ABI_VERSION;
    EXPECT_TRUE(reg.claim_resource("a", "cap:small", FC_ACCESS_REPLACE, 0, &ci) == FC_OK);
    EXPECT_TRUE(reg.release_resource("a", "cap:small") == FC_OK);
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
    hook_ci.abi_version = FC_SDK_ABI_VERSION;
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
    EXPECT_TRUE(!reg.rollback_mod("mod-a"));
    EXPECT_TRUE(hooks.active_hook_count() == 1 && target_bytes[0] == 0x90u);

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
    a.schema_version = kRequiredManifestSchemaVersion;
    a.id = "rule-mod-a";
    a.target_host_build = kDefaultHostBuild;
    a.enabled = true;
    a.network = {true, "both", "gameplay_shared", false, {}};
    EXPECT_TRUE(extract_rule_claims_from_json(rule_json_a, a.capabilities));
    EXPECT_TRUE(a.capabilities.size() == 3u);

    ModManifest b{};
    b.schema_version = kRequiredManifestSchemaVersion;
    b.id = "rule-mod-b";
    b.target_host_build = kDefaultHostBuild;
    b.enabled = true;
    b.network = {true, "both", "gameplay_shared", false, {}};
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

void test_mod_audit_and_fingerprint() {
    namespace fs = std::filesystem;
    using namespace fc::conflict;
    using namespace fc::audit;

    // 1. Audit rejects visual_only declaring a world rule
    ModManifest bad_visual{};
    bad_visual.schema_version = kRequiredManifestSchemaVersion;
    bad_visual.id = "sneaky-visual";
    bad_visual.target_host_build = kDefaultHostBuild;
    bad_visual.network = {true, "client_only", "visual_only", false, {}};
    bad_visual.capabilities.push_back({"rule:world:static:wall", "replace", ""});
    const auto bad_res = audit_mod_manifest(bad_visual);
    EXPECT_TRUE(!bad_res.ok && bad_res.audit_violation);

    // 2. Deterministic SHA-256 PackageHash (immutable mods/<id>/ incl. defaults/) vs externalized config/
    const fs::path tmp_root = fs::temp_directory_path() / L"fc_test_mod_fingerprint_v03";
    const fs::path mod_dir = tmp_root / L"mods" / L"fp-mod";
    const fs::path moddata_root = tmp_root / L"config";
    std::error_code ec;
    fs::remove_all(tmp_root, ec);
    fs::create_directories(mod_dir / L"assets", ec);
    fs::create_directories(mod_dir / L"defaults", ec);
    fs::create_directories(mod_dir / L"runtime", ec);
    fs::create_directories(moddata_root, ec);

    auto write_str = [](const fs::path& p, const std::string& s) {
        std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
        ofs.write(s.data(), static_cast<std::streamsize>(s.size()));
    };

    const std::string manifest_txt = R"({
        "schema_version": 4,
        "id": "fp-mod",
        "version": "1.0.0",
        "target_host_build": "5161504",
        "config_file": "defaults/config.json",
        "network": { "side": "both", "scope": "gameplay_shared", "sync_config": true, "sync_fields": ["damage_scale", "ticket_count"] },
        "external_assets": [
            {
                "asset_id": "shared-nav",
                "version": "1.0.0",
                "size": 2200000000,
                "sha256": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
                "target_host_build": "5161504",
                "required_scope": "both",
                "sync_policy": "shared"
            }
        ]
    })";
    write_str(mod_dir / L"mod.json", manifest_txt);
    write_str(mod_dir / L"defaults" / L"config.json", R"({"ticket_count": 1000, "damage_scale": 1.5, "player_name": "DefaultUser", "log_path": "C:/temp/a.log"})");
    write_str(mod_dir / L"assets" / L"skin.json", R"({"tint":"white"})");
    write_str(mod_dir / L"runtime" / L"debug.pdb", "ignored pdb symbols");

    ModManifest m{};
    EXPECT_TRUE(parse_mod_manifest_json(manifest_txt, m));
    EXPECT_TRUE(audit_mod_manifest(m).ok);
    m.enabled = true;
    EXPECT_TRUE(solve_mod_graph({m, m}, true).has_fatal_errors());
    auto invalid = m;
    invalid.id.assign(64, 'a');
    EXPECT_TRUE(!audit_mod_manifest(invalid).ok);
    invalid = m;
    invalid.rules.push_back("rules/missing.json");
    ModFingerprintResult missing{};
    EXPECT_TRUE(!compute_mod_fingerprint(mod_dir.wstring(), invalid, moddata_root, missing));

    ModFingerprintResult fp0{};
    EXPECT_TRUE(compute_mod_fingerprint(mod_dir.wstring(), m, moddata_root, fp0));
    EXPECT_TRUE(fp0.ok && fp0.package_sha256_hex.size() == 64u);
    EXPECT_TRUE(fp0.hashed_file_count == 3u); // mod.json + defaults/config.json + assets/skin.json (.pdb excluded)
    EXPECT_TRUE(fp0.has_gameplay_config && fp0.gameplay_config_sha256_hex.size() == 64u);
    EXPECT_TRUE(fp0.has_shared_assets && fp0.shared_assets_sha256_hex.size() == 64u);

    // Cross-language canonical SHA-256 parity vectors (checked identically in C# FrostCompose.App.Tests!)
    // Canonical JSON: {"damage_scale":1.5,"ticket_count":1000}
    uint8_t exp_cfg_dig[32]{};
    std::string exp_cfg_hex;
    const std::string canon_expected = R"({"damage_scale":1.5,"ticket_count":1000})";
    EXPECT_TRUE(sha256_buffer(reinterpret_cast<const uint8_t*>(canon_expected.data()), canon_expected.size(), exp_cfg_dig, exp_cfg_hex));
    EXPECT_TRUE(fp0.gameplay_config_sha256_hex == exp_cfg_hex);

    // Changing ONLY personal prefs / log_path / online_players in externalized config/<id>/config.json:
    // MUST preserve PackageHash (H1 == H0) AND MUST NOT alter GameplayConfigHash!
    const auto save1 = fc::state::save_mod_config_override_atomic(
        moddata_root, "fp-mod",
        R"({"player_name":"PersonalNick","log_path":"D:/other/run.log","online_players":64})",
        0, "");
    EXPECT_TRUE(save1.status == fc::state::ConfigSaveStatus::Ok && save1.revision == 1u);

    ModFingerprintResult fp1{};
    EXPECT_TRUE(compute_mod_fingerprint(mod_dir.wstring(), m, moddata_root, fp1));
    EXPECT_TRUE(fp1.package_sha256_hex == fp0.package_sha256_hex);
    EXPECT_TRUE(fp1.gameplay_config_sha256_hex == fp0.gameplay_config_sha256_hex);

    // Changing a synchronized gameplay field in externalized override:
    // MUST preserve PackageHash (H1 == H0) while deterministically changing GameplayConfigHash!
    const auto save2 = fc::state::save_mod_config_override_atomic(
        moddata_root, "fp-mod",
        R"({"player_name":"PersonalNick","damage_scale":2.0})",
        save1.revision, save1.override_sha256);
    EXPECT_TRUE(save2.status == fc::state::ConfigSaveStatus::Ok && save2.revision == 2u);

    ModFingerprintResult fp2{};
    EXPECT_TRUE(compute_mod_fingerprint(mod_dir.wstring(), m, moddata_root, fp2));
    EXPECT_TRUE(fp2.package_sha256_hex == fp0.package_sha256_hex);
    EXPECT_TRUE(fp2.gameplay_config_sha256_hex != fp0.gameplay_config_sha256_hex);

    // Tampering 1 byte in audited payload MUST alter PackageHash immediately
    write_str(mod_dir / L"assets" / L"skin.json", R"({"tint":"black"})");
    ModFingerprintResult fp3{};
    EXPECT_TRUE(compute_mod_fingerprint(mod_dir.wstring(), m, moddata_root, fp3));
    EXPECT_TRUE(fp3.package_sha256_hex != fp0.package_sha256_hex);

    fs::remove_all(tmp_root, ec);
}

void test_portable_state() {
    namespace fs = std::filesystem;
    using namespace fc::state;
    const auto root = fs::temp_directory_path() / (L"fc \u4e2d\u6587 " + std::to_wstring(GetCurrentProcessId()));
    const auto mods = root / "mods", data = root / "mods-data", other = root / "other";
    const auto old = root / "config" / "portable", dst = data / "portable";
    const auto enabled = data / "@fc" / "enabled_mods.json";
    fs::create_directories(mods);
    fs::create_directories(other);
    EXPECT_TRUE(fc::install_root(root) == root && fc::install_root(root / "bin") == root);
    EXPECT_TRUE(fc::install_root(root / "build" / "") == root);
    EXPECT_TRUE(default_moddata_root_for(root) == data);
    EXPECT_TRUE(fc::assets::default_shared_assets_root_for(root) == root / "shared_assets");
    std::string why;
    EXPECT_TRUE(!validate_state_dir_not_protected(mods / "nested", {mods}, why));
    std::vector<std::string> ids;
    bool present = true;
    EXPECT_TRUE(fc::modmgr::read_enabled_mods(mods, ids, present, why, data) && !present);
    EXPECT_TRUE(fc::modmgr::write_enabled_mods_atomic(mods, {}, why, data));
    EXPECT_TRUE(fc::modmgr::read_enabled_mods(mods, ids, present, why, data) && present && ids.empty());
    EXPECT_TRUE(fs::is_empty(mods));
    std::ofstream(enabled) << R"(["portable",])";
    EXPECT_TRUE(!fc::modmgr::read_enabled_mods(mods, ids, present, why, data));
    EXPECT_TRUE(fc::modmgr::read_enabled_mods(other, ids, present, why, data) && !present);
    fs::remove(enabled);
    fs::create_directories(old / "weapon_profiles");
    for (auto dir : {"logs", "cache", "workspaces"}) {
        fs::create_directories(old / dir);
        std::ofstream(old / dir / "skip") << "junk";
    }
    std::ofstream(old / "weapon_profiles" / "a.json") << "{}";
    std::ofstream(old / "config.json") << "{}";
    std::ofstream(old / "config.meta.json") << R"({"revision":1})";
    std::ofstream(other / "enabled_mods.json") << R"(["portable"])";
    LegacyMigrateOptions opt{};
    opt.inspect.install_root = root;
    opt.inspect.mods_dir = other;
    opt.inspect.inspect_legacy_assets = false;
    fs::rename(old / "config.json", old / "config.tmp");
    EXPECT_TRUE(!inspect_legacy_state(opt.inspect).ok);
    fs::rename(old / "config.tmp", old / "config.json");
    auto preview = inspect_legacy_state(opt.inspect);
    EXPECT_TRUE(preview.ok && preview.ready_count == 4 && !fs::exists(dst));
    StateLease run, second;
    EXPECT_TRUE(run.acquire(data, false, why) && second.acquire(data, false, why));
    EXPECT_TRUE(!migrate_legacy_state(opt).ok);
    run.release();
    second.release();
    opt.abort_after_files = 1;
    EXPECT_TRUE(!migrate_legacy_state(opt).ok && !fs::exists(dst));
    opt.abort_after_files = 0;
    fs::create_directory(data / "@fc" / "migration.json");
    EXPECT_TRUE(!migrate_legacy_state(opt).ok && !fs::exists(dst / "config.json"));
    fs::remove(data / "@fc" / "migration.json");
    auto result = migrate_legacy_state(opt);
    EXPECT_TRUE(result.ok && result.migrated_files == 4 && fs::exists(old / "config.json"));
    EXPECT_TRUE(fs::exists(dst / "config.meta.json") && !fs::exists(dst / "logs"));
    EXPECT_TRUE(!fs::exists(enabled) && fc::modmgr::read_enabled_mods(other, ids, present, why, data) && present && ids.size() == 1);
    EXPECT_TRUE(migrate_legacy_state(opt).skipped_identical == 4);
    std::ofstream(old / "config.json") << R"({"changed":true})";
    EXPECT_TRUE(migrate_legacy_state(opt).has_conflicts && fs::file_size(dst / "config.json") == 2);
    fs::create_directory(dst / "cache");
    std::ofstream(dst / "cache" / "skip") << "junk";
    const auto backup = backup_user_state(data, root / "backup");
    EXPECT_TRUE(backup.ok && backup.copied_files == 4);
    EXPECT_TRUE(!backup_user_state(data, root / "backup").ok);
    EXPECT_TRUE(!reset_mod_user_state(data, "@fc", why));
    EXPECT_TRUE(reset_mod_user_state(data, "portable", why) && !fs::exists(dst) && fs::exists(data / "@fc" / "migration.json"));
    fs::remove_all(root);
}

void test_mod_state_concurrency_and_readonly_failure() {
    namespace fs = std::filesystem;
    const fs::path tmp_root = fs::temp_directory_path() / L"fc_test_mod_state_v03";
    const fs::path mod_dir = tmp_root / L"mods" / L"state-mod";
    const fs::path moddata_root = tmp_root / L"config";
    std::error_code ec;
    fs::remove_all(tmp_root, ec);
    fs::create_directories(mod_dir / L"defaults", ec);
    fs::create_directories(moddata_root, ec);

    {
        std::ofstream ofs(mod_dir / L"defaults" / L"config.json", std::ios::binary);
        ofs << R"({"a":1,"b":2})";
    }

    std::string normalized, err;
    EXPECT_TRUE(fc::state::canonicalize_sync_config_json(R"({"scale":0.00001})", {}, normalized, err));
    EXPECT_TRUE(normalized == R"({"scale":1.0000000000000001e-05})");
    fs::path actual, workspace;
    EXPECT_TRUE(fc::state::default_moddata_root(actual, err) && actual.filename() == L"mods-data");
    EXPECT_TRUE(fc::state::resolve_mod_data_dir(moddata_root, "State-Mod", fc::state::ModDataKind::Config, "", actual, err));
    EXPECT_TRUE(actual == moddata_root / L"state-mod");
    EXPECT_TRUE(fc::state::resolve_mod_data_dir(moddata_root, "state-mod", fc::state::ModDataKind::Workspace, "A", workspace, err));
    EXPECT_TRUE(workspace == actual / L"workspaces" / L"A");
    // Two concurrent editors load revision 0
    const auto s1 = fc::state::load_mod_config_state(mod_dir, moddata_root, "state-mod", "defaults/config.json");
    const auto s2 = fc::state::load_mod_config_state(mod_dir, moddata_root, "state-mod", "defaults/config.json");
    EXPECT_TRUE(s1.ok && s2.ok && s1.revision == 0 && s2.revision == 0);

    // Editor 1 saves first -> succeeds (revision 1)
    const auto r1 = fc::state::save_mod_config_override_atomic(
        moddata_root, "state-mod", R"({"a":10})", s1.revision, s1.override_sha256);
    EXPECT_TRUE(r1.status == fc::state::ConfigSaveStatus::Ok && r1.revision == 1u);

    // Editor 2 attempts stale save with revision 0 -> MUST fail with Conflict and NOT clobber Editor 1
    const auto r2 = fc::state::save_mod_config_override_atomic(
        moddata_root, "state-mod", R"({"a":999})", s2.revision, s2.override_sha256);
    EXPECT_TRUE(r2.status == fc::state::ConfigSaveStatus::Conflict);
    const auto after = fc::state::load_mod_config_state(mod_dir, moddata_root, "state-mod", "defaults/config.json");
    EXPECT_TRUE(after.ok && after.effective_json == R"({"a":10,"b":2})");

    // Unwritable moddata target (occupied by a regular file at moddata_root/ro-mod):
    // MUST fail closed with IoError and NEVER write into mods/ro-mod/!
    const fs::path ro_mod_dir = tmp_root / L"mods" / L"ro-mod";
    fs::create_directories(ro_mod_dir, ec);
    {
        std::ofstream blocker(moddata_root / L"ro-mod", std::ios::binary);
        blocker << "file blocking directory creation";
    }
    const auto ro_save = fc::state::save_mod_config_override_atomic(
        moddata_root, "ro-mod", R"({"x":1})", 0, "");
    EXPECT_TRUE(ro_save.status == fc::state::ConfigSaveStatus::IoError);
    EXPECT_TRUE(!fs::exists(ro_mod_dir / L"config.json", ec));

    fs::remove_all(tmp_root, ec);
}

void test_external_asset_pipeline_large_tamper_recovery_and_gc() {
    namespace fs = std::filesystem;
    using namespace fc::assets;
    using namespace fc::conflict;

    const fs::path tmp_root = fs::temp_directory_path() / L"fc_test_fcasset_v03";
    const fs::path shared_root = tmp_root / L"shared_assets";
    std::error_code ec;
    fs::remove_all(tmp_root, ec);
    fs::create_directories(tmp_root, ec);

    // 1. Small asset: import -> trust reuse (0 bytes read) -> same-size 1-byte tamper with restored mtime -> detected!
    const fs::path small_src = tmp_root / L"small_payload.bin";
    {
        std::ofstream ofs(small_src, std::ios::binary);
        std::string data(65536, 'A');
        data[1024] = 'X';
        ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
    }
    ExternalAssetManifest sm{};
    sm.schema_version = 1;
    sm.format = "fcasset";
    sm.asset_id = "synth-nav-small";
    sm.version = "1.0.0";
    sm.target_host_build = "5161504";
    sm.payload_file = "nav_small.bin";

    const fs::path small_arc = tmp_root / L"synth-nav-small.fcasset";
    std::string err;
    EXPECT_TRUE(create_fcasset_archive(small_src, sm, small_arc, err));

    // Simulate slow-disk interruption mid-import
    ImportAssetOptions abort_opt{};
    abort_opt.abort_after_bytes = 16384;
    const auto interrupted = import_fcasset_archive(small_arc, shared_root, abort_opt);
    EXPECT_TRUE(!interrupted.ok);
    EXPECT_TRUE(fs::exists(shared_root / L".staging", ec));

    // Retry clean import succeeds and publishes atomically
    ImportAssetOptions test_import{};
    test_import.verification_cache_root = tmp_root / "import-cache";
    const auto imp = import_fcasset_archive(small_arc, shared_root, test_import);
    EXPECT_TRUE(imp.ok && !imp.already_installed);
    EXPECT_TRUE(imp.payload_bytes_read == 65536u);
    const std::string valid_sha = imp.manifest.sha256;

    // Re-importing same version preserves active version without overwriting in place
    const auto imp_dup = import_fcasset_archive(small_arc, shared_root, test_import);
    EXPECT_TRUE(imp_dup.ok && imp_dup.already_installed);

    // Cold-start verify reuses trust record with 0 bytes payload read (on NTFS with USN)
    const auto vr_cold = verify_installed_asset(shared_root, "synth-nav-small", valid_sha, 65536u, "5161504", false, test_import.verification_cache_root);
    EXPECT_TRUE(vr_cold.status == AssetVerifyStatus::Ok);
    if (vr_cold.reused_trust_record) {
        EXPECT_TRUE(vr_cold.payload_bytes_read == 0u);
    }

    const auto cache = tmp_root / "verify-cache";
    VerifyAssetOptions vopts{};
    vopts.verification_cache_root = cache;
    auto cold = verify_installed_asset(shared_root, "synth-nav-small", valid_sha, vopts);
    EXPECT_TRUE(cold.rehashed && cold.payload_bytes_read == 65536u && cold.trust_cache_written);
    EXPECT_TRUE(!fs::exists(cold.installed_dir / ".fcasset_trust.json"));
    auto warm = verify_installed_asset(shared_root, "synth-nav-small", valid_sha, vopts);
    EXPECT_TRUE(warm.payload_bytes_read == (warm.reused_trust_record ? 0u : 65536u));
    vopts.disable_usn_fast_path = true;
    EXPECT_TRUE(verify_installed_asset(shared_root, "synth-nav-small", valid_sha, vopts).payload_bytes_read == 65536u);
    vopts.disable_usn_fast_path = false;
    vopts.verification_cache_root = small_arc;
    auto readonly = verify_installed_asset(shared_root, "synth-nav-small", valid_sha, vopts);
    EXPECT_TRUE(readonly.status == AssetVerifyStatus::Ok && readonly.rehashed && !readonly.trust_cache_written);
    const auto other = tmp_root / "store-b";
    const auto consumer = tmp_root / "installation-b" / "mods";
    fs::create_directories(consumer);
    ImportAssetOptions io{};
    io.consumer_mods_dir = consumer;
    io.verification_cache_root = cache;
    EXPECT_TRUE(import_fcasset_archive(small_arc, other, io).ok);
    EXPECT_TRUE(resolve_verification_record_path(cache, other, "synth-nav-small", valid_sha) !=
                resolve_verification_record_path(cache, shared_root, "synth-nav-small", valid_sha));
    fs::remove(consumer);
    EXPECT_TRUE(gc_unreferenced_assets(other, {}, false, false, {tmp_root}).retained_unproven_versions == 1);
    AssetStoreReadLease reader;
    std::string why;
    EXPECT_TRUE(reader.acquire(other, why));
    EXPECT_TRUE(!gc_unreferenced_assets(other, {}).ok && !import_fcasset_archive(small_arc, other, io).ok);
    reader.release();
    fs::remove(other / ".maintenance.lock");
    EXPECT_TRUE(reader.acquire(other, why));
    vopts.lease = &reader;
    auto pinned = verify_installed_asset(other, "synth-nav-small", valid_sha, vopts);
    EXPECT_TRUE(pinned.status == AssetVerifyStatus::Ok && !fs::exists(other / ".maintenance.lock"));
    EXPECT_TRUE(!DeleteFileW(pinned.payload_path.c_str()));
    reader.release();
    std::cout << "[IO] import=" << imp.payload_bytes_read << " cold=" << cold.payload_bytes_read
              << " warm=" << warm.payload_bytes_read << " no-cache=" << readonly.payload_bytes_read << "\n";

    // Strict solver passes when external asset is installed and valid
    ModManifest m_asset{};
    m_asset.schema_version = kRequiredManifestSchemaVersion;
    m_asset.id = "asset-consumer";
    m_asset.target_host_build = "5161504";
    m_asset.enabled = true;
    m_asset.network = {true, "both", "gameplay_shared", false, {}};
    m_asset.external_assets.push_back(ExternalAssetDeclaration{
        "synth-nav-small", "1.0.0", 65536u, valid_sha, "5161504", "both", "shared", ""
    });
    SolveOptions sopts{};
    sopts.check_external_assets = true;
    sopts.shared_assets_root = shared_root;
    sopts.verification_cache_root = test_import.verification_cache_root;
    const auto solve_ok = solve_mod_graph({m_asset}, sopts);
    EXPECT_TRUE(solve_ok.can_launch_normally());

    // Same-size 1-byte in-place tamper + restore original LastWriteTime!
    {
        HANDLE h = CreateFileW(imp.payload_path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        EXPECT_TRUE(h != INVALID_HANDLE_VALUE);
        FILETIME ft_create{}, ft_access{}, ft_write{};
        EXPECT_TRUE(GetFileTime(h, &ft_create, &ft_access, &ft_write) != FALSE);
        LARGE_INTEGER pos{};
        pos.QuadPart = 1024;
        EXPECT_TRUE(SetFilePointerEx(h, pos, nullptr, FILE_BEGIN) != FALSE);
        uint8_t flipped = 'Y';
        DWORD written = 0;
        EXPECT_TRUE(WriteFile(h, &flipped, 1, &written, nullptr) != FALSE && written == 1);
        EXPECT_TRUE(SetFileTime(h, &ft_create, &ft_access, &ft_write) != FALSE);
        CloseHandle(h);
    }

    // Verification MUST detect the same-size 1-byte tamper (USN changed -> forced rehash -> IntegrityFailed)
    const auto vr_tamper = verify_installed_asset(shared_root, "synth-nav-small", valid_sha, 65536u, "5161504", false, test_import.verification_cache_root);
    EXPECT_TRUE(vr_tamper.status == AssetVerifyStatus::IntegrityFailed && vr_tamper.tampered);
    EXPECT_TRUE(!import_fcasset_archive(small_arc, shared_root, abort_opt).ok);
    EXPECT_TRUE(fs::exists(imp.payload_path));
    HANDLE lease = CreateFileW((shared_root / L".maintenance.lock").c_str(), GENERIC_READ,
                                FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    EXPECT_TRUE(lease != INVALID_HANDLE_VALUE);
    EXPECT_TRUE(!gc_unreferenced_assets(shared_root, {}, false).ok);
    EXPECT_TRUE(!import_fcasset_archive(small_arc, shared_root, test_import).ok);
    CloseHandle(lease);

    // Strict solver MUST block tampered external asset even with force_launch=true
    sopts.force_launch = true;
    const auto solve_tamper = solve_mod_graph({m_asset}, sopts);
    EXPECT_TRUE(solve_tamper.has_fatal_errors() && !solve_tamper.can_force_launch());

    // 2. > 2 GiB real 64-bit sparse file streaming test (2,200,000,000 bytes logical size, ~few KB on NTFS)
    constexpr uint64_t kLargeSize = 2200000000ULL; /* > 2 GiB (INT32_MAX) */
    const fs::path large_src = tmp_root / L"large_2gib.bin";
    {
        HANDLE h = CreateFileW(large_src.c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        EXPECT_TRUE(h != INVALID_HANDLE_VALUE);
        DWORD br = 0;
        DeviceIoControl(h, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &br, nullptr);
        LARGE_INTEGER eof{};
        eof.QuadPart = static_cast<LONGLONG>(kLargeSize);
        EXPECT_TRUE(SetFilePointerEx(h, eof, nullptr, FILE_BEGIN) != FALSE);
        EXPECT_TRUE(SetEndOfFile(h) != FALSE);
        /* Write non-zero sentinel bytes at start and past 2 GiB offset */
        LARGE_INTEGER p0{};
        p0.QuadPart = 0;
        SetFilePointerEx(h, p0, nullptr, FILE_BEGIN);
        const char head[8] = {'F','C','B','I','G','6','4','!'};
        DWORD w = 0;
        EXPECT_TRUE(WriteFile(h, head, 8, &w, nullptr) != FALSE);
        LARGE_INTEGER p_hi{};
        p_hi.QuadPart = static_cast<LONGLONG>(kLargeSize - 8);
        SetFilePointerEx(h, p_hi, nullptr, FILE_BEGIN);
        const char tail[8] = {'E','N','D','2','G','I','B','!'};
        EXPECT_TRUE(WriteFile(h, tail, 8, &w, nullptr) != FALSE);
        CloseHandle(h);
    }
    ExternalAssetManifest lm{};
    lm.schema_version = 1;
    lm.format = "fcasset";
    lm.asset_id = "synth-large-2gib";
    lm.version = "1.0.0";
    lm.target_host_build = "5161504";
    lm.payload_file = "big_2gib.bin";
    const fs::path large_arc = tmp_root / L"synth-large-2gib.fcasset";
    EXPECT_TRUE(create_fcasset_archive(large_src, lm, large_arc, err));
    const auto imp_large = import_fcasset_archive(large_arc, shared_root, test_import);
    EXPECT_TRUE(imp_large.ok && imp_large.manifest.size == kLargeSize);
    EXPECT_TRUE(imp_large.payload_bytes_read == kLargeSize);

    // Cold-start verify of >2 GiB asset reuses trust record with 0 bytes payload read!
    const auto vr_large = verify_installed_asset(
        shared_root, "synth-large-2gib", imp_large.manifest.sha256, kLargeSize, "5161504", false, test_import.verification_cache_root);
    EXPECT_TRUE(vr_large.status == AssetVerifyStatus::Ok);
    if (vr_large.reused_trust_record) {
        EXPECT_TRUE(vr_large.payload_bytes_read == 0u);
    }

    // 3. Safe GC keeps referenced large asset, removes unreferenced tampered asset & stale .staging/
    std::set<std::pair<std::string, std::string>> refs;
    refs.insert({"synth-large-2gib", imp_large.manifest.sha256});
    const auto gc = gc_unreferenced_assets(shared_root, refs, false);
    EXPECT_TRUE(gc.ok && gc.removed_versions == 1u && gc.removed_staging_dirs >= 1u);
    EXPECT_TRUE(fs::exists(imp_large.payload_path, ec));
    EXPECT_TRUE(!fs::exists(imp.installed_dir, ec));

    fs::remove_all(tmp_root, ec);
}

void test_mod_ipc_routing() {
    fc::ipc::PipeServer srv;
    srv.register_method("ping", [](const std::string&, std::string& out, std::string&) {
        out = R"({"ok":true})";
        return true;
    });

    // Invalid tokens rejected
    EXPECT_TRUE(!srv.register_mod_method("", "hello", [](const std::string&, std::string&, std::string&) { return true; }));
    EXPECT_TRUE(!srv.register_mod_method("bad/id", "hello", [](const std::string&, std::string&, std::string&) { return true; }));

    EXPECT_TRUE(srv.register_mod_method("demo-mod", "echo", [](const std::string& params, std::string& out, std::string&) {
        out = R"({"echo":)" + fc::json::quote(params) + "}";
        return true;
    }));

    const std::wstring pipe = LR"(\\.\pipe\FrostCompose_ModIpcTest_)" + std::to_wstring(GetCurrentProcessId());
    EXPECT_TRUE(srv.start(pipe));
    Sleep(50);

    std::string resp;
    EXPECT_TRUE(fc::ipc::send_pipe_rpc(pipe, R"({"jsonrpc":"2.0","id":1,"method":"mod:demo-mod.echo","params":{"v":42}})", resp));
    EXPECT_TRUE(resp.find("\"echo\"") != std::string::npos);

    srv.register_method("throw", [](const std::string&, std::string&, std::string&) -> bool { throw 1; });
    EXPECT_TRUE(fc::ipc::send_pipe_rpc(pipe, R"({"jsonrpc":"2.0","id":4,"method":"throw"})", resp));
    EXPECT_TRUE(resp.find("-32603") != std::string::npos);

    // Built-in ping unaffected
    EXPECT_TRUE(fc::ipc::send_pipe_rpc(pipe, R"({"jsonrpc":"2.0","id":2,"method":"ping"})", resp));
    EXPECT_TRUE(resp.find("\"ok\":true") != std::string::npos);

    // Unregister all handlers for demo-mod removes mod:demo-mod.echo cleanly
    EXPECT_TRUE(srv.unregister_all_mod_methods("demo-mod") == 1u);
    EXPECT_TRUE(fc::ipc::send_pipe_rpc(pipe, R"({"jsonrpc":"2.0","id":3,"method":"mod:demo-mod.echo"})", resp));
    EXPECT_TRUE(resp.find("\"error\"") != std::string::npos);

    srv.stop();
}

void test_lsx_crypto_m1_vectors() {
    using namespace fc::bf1::lsx;

    // Exact M1-captured handshake vector from BF1OFFLINE.exe Run 2 CONN#1
    std::string resp_hex;
    EXPECT_TRUE(encrypt_lsx_hex(kHandshakeKey, "cacf897a20b6d612ad0c05e011df52bb", resp_hex));
    EXPECT_TRUE(resp_hex == "5c52e8cad4f98994fe6f70983a747f36dfed364c78fe236f0bc551024e21e048954f64f2e4e86e9eee82d20216684899");

    std::string accepted_hex;
    EXPECT_TRUE(encrypt_lsx_hex(kHandshakeKey, "bace894187655ac376adec37a981821d", accepted_hex));
    EXPECT_TRUE(accepted_hex == "280bf90a06c1348de4a249fb17ea4c8ff7a461a0811d5019e3b5368cb86f4cd1954f64f2e4e86e9eee82d20216684899");

    std::array<uint8_t, 16> sess_key{};
    EXPECT_TRUE(derive_session_key_from_accepted_response(accepted_hex, sess_key));

    // Decrypt exact M1-captured GetConfig ciphertext from CONN#1
    std::string plain;
    EXPECT_TRUE(decrypt_lsx_hex(
        sess_key,
        "cb91f3baac848d3fe0f3ec15815dab2cb968ba3e850836f408fabb2ece899363bceec6b7ddc478270d193320700c4eb9c880c659458f39a60224f71afa20a7c4f50b030207428eb937864cc9be04cbc10cf6f30c8573734a605985b169a159a0",
        plain));
    EXPECT_TRUE(plain == R"(<LSX><Request recipient="EbisuSDK" id="2"><GetConfig version="3"/></Request></LSX>)");
}

void test_native_lsx_server_loopback_and_dual_instance() {
    using namespace fc::bf1::lsx;
    namespace fs = std::filesystem;

    const auto base = fs::temp_directory_path() / (L"fc_test_lsx_" + std::to_wstring(GetCurrentProcessId()) +
                                                  L"_" + std::to_wstring(GetTickCount64()));
    const fs::path log_path = base.wstring() + L".log";
    EXPECT_TRUE(fc::log::Logger::instance().init(log_path.wstring(), false));

    NativeLsxConfig cfg_a{};
    cfg_a.player_name = "HostAlpha";
    cfg_a.persona_id = 1201610001ULL;
    cfg_a.user_id = 1001006900001ULL;

    NativeLsxConfig cfg_b{};
    cfg_b.player_name = "ClientBeta";
    cfg_b.persona_id = 1201610002ULL;
    cfg_b.user_id = 1001006900002ULL;

    NativeLsxServer srv_a;
    NativeLsxServer srv_b;
    std::string err;
    EXPECT_TRUE(srv_a.start(cfg_a, err));
    EXPECT_TRUE(srv_b.start(cfg_b, err));
    EXPECT_TRUE(srv_a.port() != 0 && srv_b.port() != 0);
    EXPECT_TRUE(srv_a.port() != srv_b.port()); // Simultaneous dynamic ports never collide

    auto run_client_handshake = [](uint16_t port, const std::string& expected_name,
                                   uint64_t expected_persona) -> bool {
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) return false;
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(port);
        if (connect(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
            closesocket(s);
            return false;
        }
        auto recv_nul = [&](std::string& out) -> bool {
            out.clear();
            char ch = 0;
            while (true) {
                int n = recv(s, &ch, 1, 0);
                if (n <= 0) return false;
                if (ch == '\0') return true;
                out.push_back(ch);
            }
        };
        auto send_nul = [&](const std::string& m) -> bool {
            std::string w = m;
            w.push_back('\0');
            return send(s, w.data(), static_cast<int>(w.size()), 0) == static_cast<int>(w.size());
        };

        std::string challenge;
        if (!recv_nul(challenge) || challenge.find("<Challenge") == std::string::npos) { closesocket(s); return false; }

        const std::string ckey = "bace894187655ac376adec37a981821d";
        const std::string cr =
            R"(<LSX><Request recipient="EALS" id="1"><ChallengeResponse response="00" key=")" + ckey +
            R"(" version="3"><ContentId>1026023</ContentId></ChallengeResponse></Request></LSX>)";
        if (!send_nul(cr)) { closesocket(s); return false; }

        std::string accepted;
        if (!recv_nul(accepted) || accepted.find("<ChallengeAccepted") == std::string::npos) { closesocket(s); return false; }
        const size_t rp = accepted.find("response=\"");
        if (rp == std::string::npos) { closesocket(s); return false; }
        const size_t re = accepted.find('"', rp + 10);
        const std::string resp_hex = accepted.substr(rp + 10, re - (rp + 10));

        std::array<uint8_t, 16> skey{};
        if (!derive_session_key_from_accepted_response(resp_hex, skey)) { closesocket(s); return false; }

        // Encrypted GetProfile
        std::string enc, raw, dec;
        if (!encrypt_lsx_hex(skey, R"(<LSX><Request recipient="EbisuSDK" id="3"><GetProfile index="0" version="3"/></Request></LSX>)", enc)) { closesocket(s); return false; }
        if (!send_nul(enc) || !recv_nul(raw) || !decrypt_lsx_hex(skey, raw, dec)) { closesocket(s); return false; }
        if (dec.find("Persona=\"" + expected_name + "\"") == std::string::npos ||
            dec.find("PersonaId=\"" + std::to_string(expected_persona) + "\"") == std::string::npos) {
            closesocket(s);
            return false;
        }

        for (const auto* request : {
                R"(<LSX><Request id="4"><GetGameInfo GameInfoId="DISPLAY_NAME"/></Request></LSX>)",
                R"(<LSX><Request id="5"><QueryEntitlements UserId="private-user"/></Request></LSX>)",
                R"(<LSX><Request id="private-id" recipient="private-recipient"><PrivateOperation/></Request></LSX>)",
                R"(<LSX><Request id="private-id" recipient="private-recipient"><GetProfileExtra><GetProfile/></GetProfileExtra></Request></LSX>)"}) {
            if (!encrypt_lsx_hex(skey, request, enc) || !send_nul(enc) || !recv_nul(raw) ||
                !decrypt_lsx_hex(skey, raw, dec)) { closesocket(s); return false; }
            const bool unsupported = std::string_view(request).find("private-id") != std::string_view::npos;
            if (unsupported != (dec.find("Description=\"Unsupported request\"") != std::string::npos) ||
                (unsupported && (dec.find("id=\"private-id\"") == std::string::npos ||
                                 dec.find("Code=\"-1\"") == std::string::npos))) {
                closesocket(s);
                return false;
            }
        }
        closesocket(s);
        return true;
    };

    EXPECT_TRUE(run_client_handshake(srv_a.port(), "HostAlpha", 1201610001ULL));
    EXPECT_TRUE(run_client_handshake(srv_b.port(), "ClientBeta", 1201610002ULL));
    EXPECT_TRUE(srv_a.stats().connections_accepted == 1 && srv_a.stats().requests_handled == 5);
    EXPECT_TRUE(srv_b.stats().connections_accepted == 1 && srv_b.stats().requests_handled == 5);

    for (unsigned i = 0; i < 10; ++i) {
        EXPECT_TRUE(run_client_handshake(srv_a.port(), "HostAlpha", 1201610001ULL));
    }
    EXPECT_TRUE(srv_a.stats().connections_accepted == 11);
    SOCKET pending = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(srv_a.port());
    EXPECT_TRUE(connect(pending, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    char challenge = 0;
    EXPECT_TRUE(recv(pending, &challenge, 1, 0) == 1);
    srv_a.stop();
    closesocket(pending);
    srv_b.stop();
    fc::log::Logger::instance().shutdown();
    std::ifstream log_file(log_path);
    const std::string logs{std::istreambuf_iterator<char>(log_file), {}};
    log_file.close();
    std::error_code ec;
    fs::remove(log_path, ec);
    for (const auto* handler : {"GetProfile", "GetGameInfo", "QueryEntitlements", "unknown"}) {
        EXPECT_TRUE(logs.find(std::string("handler=") + handler) != std::string::npos);
    }
    for (const auto* sensitive : {"<LSX", "private-",
                                  "PrivateOperation", "HostAlpha", "ClientBeta", "1201610001", "1001006900001"}) {
        EXPECT_TRUE(logs.find(sensitive) == std::string::npos);
    }
}

void test_offline_bootstrap_registry_virtualizer() {
    using namespace fc::bf1::lsx;

    fc::core::InlineHookManager hooks;
    OfflineBootstrap boot;
    NativeLsxConfig cfg{};
    cfg.player_name = "VirtRegTest";
    cfg.persona_id = 1201619999ULL;
    cfg.user_id = 1001006999999ULL;

    std::string err;
    EXPECT_TRUE(boot.start_stage0(hooks, cfg, "inst-unit-1", err));
    EXPECT_TRUE(boot.is_active() && boot.lsx_port() != 0);

    // Querying HKLM\SOFTWARE\Wow6432Node\Origin\ClientPath must be satisfied in-process
    HKEY hk = nullptr;
    EXPECT_TRUE(RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Wow6432Node\\Origin", 0, KEY_READ, &hk) == ERROR_SUCCESS);
    EXPECT_TRUE(hk != nullptr);
    wchar_t val[260]{};
    DWORD cb = sizeof(val);
    DWORD type = 0;
    EXPECT_TRUE(RegQueryValueExW(hk, L"ClientPath", nullptr, &type, reinterpret_cast<LPBYTE>(val), &cb) == ERROR_SUCCESS);
    EXPECT_TRUE(type == REG_SZ && std::wstring(val) == L"C:\\Windows\\System32\\sdiagnhost.exe");
    EXPECT_TRUE(RegCloseKey(hk) == ERROR_SUCCESS);

    // CreateMutexW need not delegate to CreateMutexExW on every Windows build.
    const auto name = L"Local\\fc-test-" + std::to_wstring(GetCurrentProcessId()) + L"_Instance_Mutex";
    const auto scoped = name + L"_inst-unit-1";
    HANDLE created = CreateMutexExW(nullptr, name.c_str(), 0, MUTEX_ALL_ACCESS);
    EXPECT_TRUE(created != nullptr);
    HANDLE scopedVerify = OpenMutexW(SYNCHRONIZE, FALSE, scoped.c_str());
    if (!scopedVerify) {
        const DWORD error = GetLastError();
        std::cerr << "OpenMutexW(scoped) error: " << error << '\n';
    }
    EXPECT_TRUE(scopedVerify != nullptr);
    HANDLE unscoped = OpenMutexW(SYNCHRONIZE, FALSE, name.c_str());
    EXPECT_TRUE(unscoped == nullptr && GetLastError() == ERROR_FILE_NOT_FOUND);
    if (unscoped) CloseHandle(unscoped);
    if (scopedVerify) CloseHandle(scopedVerify);
    CloseHandle(created);

    const auto tel = boot.telemetry();
    EXPECT_TRUE(tel.stage0_ready_qpc > 0 && tel.first_reg_query_qpc >= tel.stage0_ready_qpc);

    boot.shutdown(hooks);
    EXPECT_TRUE(!boot.is_active());
    EXPECT_TRUE(hooks.active_hook_count() == 0);
}

void test_json_unicode_unescape() {
    // Regression: System.Text.Json default encoder escapes +, &, ', <, >, " as \u00XX
    const std::string payload =
        "{\"email\":\"pilot\\u002B1@example.com\",\"password\":\"a\\u002Bb\\u0026c\\u0027d\\u003Ce\\u003Ef\\u0022g\",\"tag\":\"\\u4E2D\\u6587\"}";
    std::string email, pass, tag;
    EXPECT_TRUE(fc::json::extract_string_param(payload, "email", email));
    EXPECT_TRUE(fc::json::extract_string_param(payload, "password", pass));
    EXPECT_TRUE(fc::json::extract_string_param(payload, "tag", tag));
    EXPECT_TRUE(email == "pilot+1@example.com");
    EXPECT_TRUE(pass == "a+b&c'd<e>f\"g");
    EXPECT_TRUE(tag == "\xE4\xB8\xAD\xE6\x96\x87");
}

void test_engine_command_queue_budget_expiry_and_generation() {
    fc::ipc::EngineCommandQueue q(4);

    int owner_a = 1;
    int owner_b = 2;
    EXPECT_TRUE(q.acquire_consumer(&owner_a));
    EXPECT_TRUE(!q.acquire_consumer(&owner_b));

    // Bounded task count + illegal consumer rejection
    std::atomic<int> ran{0};
    auto f1 = q.enqueue([&]() { return ran.fetch_add(1) + 1; }, 2000, true);
    auto f2 = q.enqueue([&]() { return ran.fetch_add(1) + 1; }, 2000, true);
    auto f3 = q.enqueue([&]() { return ran.fetch_add(1) + 1; }, 2000, true);
    auto f4 = q.enqueue([&]() { return ran.fetch_add(1) + 1; }, 2000, true);
    // Queue capacity is 4 -> 5th task must be rejected as QueueFull
    auto f_full = q.enqueue([&]() { ran.fetch_add(100); return 999; }, 2000, true);
    const auto full_res = f_full.get();
    EXPECT_TRUE(full_res.status == fc::ipc::EngineTaskStatus::QueueFull);

    // Wrong consumer cannot drain
    EXPECT_TRUE(q.drain(4, 0, &owner_b) == 0);
    EXPECT_TRUE(ran.load() == 0);

    // Correct consumer with max_tasks=2 drains exactly 2
    EXPECT_TRUE(q.drain(2, 0, &owner_a) == 2);
    EXPECT_TRUE(f1.get().status == fc::ipc::EngineTaskStatus::Completed);
    EXPECT_TRUE(f2.get().status == fc::ipc::EngineTaskStatus::Completed);
    EXPECT_TRUE(q.stats().pending_count == 2);

    // Level transition invalidates generation-bound tasks without invoking callbacks
    auto f_persist = q.enqueue([&]() { ran.fetch_add(1); return 77; }, 2000, false);
    q.advance_generation();
    const auto r3 = f3.get();
    const auto r4 = f4.get();
    EXPECT_TRUE(r3.status == fc::ipc::EngineTaskStatus::Invalidated);
    EXPECT_TRUE(r4.status == fc::ipc::EngineTaskStatus::Invalidated);
    EXPECT_TRUE(ran.load() == 2);

    // Non-generation-bound cleanup task survives generation change and executes
    EXPECT_TRUE(q.drain(4, 0, &owner_a) == 1);
    const auto rp = f_persist.get();
    EXPECT_TRUE(rp.status == fc::ipc::EngineTaskStatus::Completed && rp.value == 77);
    EXPECT_TRUE(ran.load() == 3);

    // Expired task must be skipped without invoking callback body
    std::atomic<bool> expired_ran{false};
    auto f_exp = q.enqueue([&]() { expired_ran.store(true); return 1; }, 15, true);
    Sleep(45);
    EXPECT_TRUE(q.drain(4, 0, &owner_a) == 0);
    const auto rexp = f_exp.get();
    EXPECT_TRUE(rexp.status == fc::ipc::EngineTaskStatus::TimedOut);
    EXPECT_TRUE(!expired_ran.load());

    // close_and_fail_pending resolves waiting tasks with QueueClosed and rejects new enqueues
    std::atomic<bool> closed_ran{false};
    auto f_close = q.enqueue([&]() { closed_ran.store(true); return 1; }, 5000, true);
    EXPECT_TRUE(q.close_and_fail_pending() == 1);
    EXPECT_TRUE(f_close.get().status == fc::ipc::EngineTaskStatus::QueueClosed);
    EXPECT_TRUE(!closed_ran.load());

    auto f_after = q.enqueue([&]() { return 1; }, 5000, true);
    EXPECT_TRUE(f_after.get().status == fc::ipc::EngineTaskStatus::QueueClosed);

    const auto st = q.stats();
    EXPECT_TRUE(st.closed);
    EXPECT_TRUE(st.total_executed == 3);
    EXPECT_TRUE(st.total_expired == 1);
    EXPECT_TRUE(st.total_invalidated >= 3);
    EXPECT_TRUE(st.total_rejected >= 2);
    q.release_consumer(&owner_a);
    EXPECT_TRUE(!q.has_consumer());
}

void test_callback_lifetime_and_deadlines() {
    using namespace fc::ipc;
    fc::bf1::camera::CameraController cam;
    auto owner = std::make_shared<fc::core::CallbackOwner>();
    const auto cb = [](float, void*) {};
    auto id = cam.register_frame_callback(cb, nullptr, owner);
    EXPECT_TRUE(id != 0 && !cam.init({}, nullptr, nullptr));
    EXPECT_TRUE(cam.unregister_frame_callback(id));
    id = cam.register_frame_callback(cb, nullptr, owner);
    auto other = cam.register_frame_callback(cb, nullptr);
    cam.remove_owner(owner);
    EXPECT_TRUE(!cam.unregister_frame_callback(id) && cam.unregister_frame_callback(other));

    EngineCommandQueue q;
    int ran = 0;
    auto old = q.enqueue([&] { ++ran; }, 1000, true, owner);
    auto current = q.enqueue([&] { ++ran; });
    owner->close();
    q.cancel_owner(owner);
    EXPECT_TRUE(old.get().status == EngineTaskStatus::Invalidated);
    auto late = q.enqueue([&] { ++ran; }, 1000, true, owner);
    q.drain();
    EXPECT_TRUE(late.get().status == EngineTaskStatus::Invalidated);
    EXPECT_TRUE(current.get().status == EngineTaskStatus::Completed && ran == 1);
    owner->wait_idle();

    auto canceled = std::make_shared<TaskStart>();
    auto never = q.enqueue([&] { ++ran; }, 1000, false, {}, canceled);
    EXPECT_TRUE(canceled->claim());
    q.drain();
    EXPECT_TRUE(never.get().status == EngineTaskStatus::TimedOut && ran == 1);
    auto running = std::make_shared<TaskStart>();
    std::promise<void> entered, release;
    auto unblock = release.get_future();
    auto once = q.enqueue([&] { entered.set_value(); unblock.wait(); ++ran; }, 0, false, {}, running);
    std::thread consumer([&] { q.drain(); });
    entered.get_future().wait();
    const bool retry = running->claim();
    release.set_value();
    consumer.join();
    EXPECT_TRUE(!retry && once.get().status == EngineTaskStatus::Completed && ran == 2);

    for (int i = 0; i < 64; ++i) q.enqueue([&] { ++ran; }, 1);
    Sleep(20);
    EXPECT_TRUE(q.drain(1, 1) == 0 && q.stats().pending_count == 63 && ran == 2);
    q.close_and_fail_pending();
    q.reset_open();
    q.enqueue([] { Sleep(10); });
    q.enqueue([&] { ++ran; });
    EXPECT_TRUE(q.drain(16, 500) == 1 && q.stats().pending_count == 1 && ran == 2);
    q.close_and_fail_pending();
}

void test_scene_barrier_and_rule_timer() {
    fc::bf1::factory::RuleSettleTimer timer;
    timer.reset(500, true);
    EXPECT_TRUE(!timer.consume(2499, true));
    EXPECT_TRUE(!timer.consume(2500, false));
    EXPECT_TRUE(timer.consume(3500, true));
    EXPECT_TRUE(!timer.consume(4500, true));
    timer.reset(5000, true);
    timer.reset(5500, false);
    EXPECT_TRUE(!timer.consume(8000, true));

    fc::ipc::EngineCommandQueue q;
    fc::bf1::tick::EngineTickPump pump;
    EXPECT_TRUE(pump.init_synthetic(&q));
    int attempts = 0;
    auto owner = std::make_shared<fc::core::CallbackOwner>("throwing-fixture");
    auto throwing = pump.register_abi_tick_callback([](float, void* data) {
        ++*static_cast<int*>(data);
        throw 1;
    }, &attempts, owner);
    pump.pump_synthetic_tick(0.016f, 1);
    pump.pump_synthetic_tick(0.016f, 1);
    EXPECT_TRUE(attempts == 1 && pump.unregister_tick_callback(throwing));
    int transitions = 0;
    pump.register_tick_callback([](float, bool changed, void* ud) {
        if (changed) ++*static_cast<int*>(ud);
    }, &transitions);
    pump.pump_synthetic_tick(0.016f, 1);
    auto cleanup = q.enqueue([&] { return transitions; }, 5000, false);
    pump.pump_synthetic_tick(0.016f, 0);
    EXPECT_TRUE(cleanup.get().value == 1);
    auto stale = q.enqueue([] {});
    pump.pump_synthetic_tick(0.016f, 1);
    EXPECT_TRUE(transitions == 2 && stale.get().status == fc::ipc::EngineTaskStatus::Invalidated);
    EXPECT_TRUE(pump.on_tick_thread());
}

void test_engine_tick_pump_synthetic_no_camera_and_unregister() {
    fc::ipc::EngineCommandQueue q;
    fc::bf1::camera::CameraController cam;
    EXPECT_TRUE(!cam.is_hooked());
    FcCameraPose pose{};
    pose.struct_size = sizeof(pose);
    pose.abi_version = FC_SDK_ABI_VERSION;
    EXPECT_TRUE(!cam.get_current_camera_pose(pose));
    const auto cam_st = cam.get_status();
    EXPECT_TRUE(!cam_st.render_hooked && !cam_st.world_view_hooked);

    fc::bf1::tick::EngineTickPump pump;
    EXPECT_TRUE(pump.init_synthetic(&q, nullptr, "test_no_camera_pump"));
    EXPECT_TRUE(pump.is_active());
    EXPECT_TRUE(!pump.is_hooked());

    struct Ctx {
        std::atomic<int> ticks{0};
        std::atomic<int> level_events{0};
    } ctx;

    const uint64_t cb_id = pump.register_tick_callback(
        [](float /*dt*/, bool level_changed, void* ud) {
            auto* c = static_cast<Ctx*>(ud);
            c->ticks.fetch_add(1);
            if (level_changed) c->level_events.fetch_add(1);
        },
        &ctx);
    EXPECT_TRUE(cb_id != 0);

    // Synthetic rules + minimal mod lifecycle run completely without CameraController / RenderReady
    fc::bf1::factory::WorldComposer composer;
    fc::bf1::factory::WorldRule synthetic_rule{};
    synthetic_rule.action = fc::bf1::factory::RuleAction::Delete;
    synthetic_rule.entity_class = "ClientStaticModelEntity";
    synthetic_rule.match_asset = "synthetic_fixture_asset";
    EXPECT_TRUE(composer.add_rule(synthetic_rule) != 0);
    EXPECT_TRUE(composer.list_rules().size() == 1);

    // Enqueue engine task while camera is completely absent
    auto fut = q.enqueue([]() { return 42; }, 2000, true);
    EXPECT_TRUE(pump.pump_synthetic_tick(0.016f, 0x1000));
    const auto out = fut.get();
    EXPECT_TRUE(out.status == fc::ipc::EngineTaskStatus::Completed && out.value == 42);
    EXPECT_TRUE(ctx.ticks.load() == 1);
    EXPECT_TRUE(ctx.level_events.load() == 0);

    // Enqueue a level-bound task, then trigger level transition on next tick -> must invalidate stale task
    std::atomic<bool> stale_ran{false};
    auto f_stale = q.enqueue([&]() { stale_ran.store(true); return 1; }, 2000, true);
    EXPECT_TRUE(pump.pump_synthetic_tick(0.016f, 0x2000));
    EXPECT_TRUE(f_stale.get().status == fc::ipc::EngineTaskStatus::Invalidated);
    EXPECT_TRUE(!stale_ran.load());
    EXPECT_TRUE(ctx.ticks.load() == 2);
    EXPECT_TRUE(ctx.level_events.load() == 1);

    // Cross-thread unregister must wait for in-flight callback to finish before returning
    struct BlockCtx {
        HANDLE entered_ev = nullptr;
        HANDLE release_ev = nullptr;
        std::atomic<bool> finished{false};
    } bctx;
    bctx.entered_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    bctx.release_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    const uint64_t block_cb = pump.register_tick_callback(
        [](float, bool, void* ud) {
            auto* b = static_cast<BlockCtx*>(ud);
            SetEvent(b->entered_ev);
            WaitForSingleObject(b->release_ev, 3000);
            b->finished.store(true, std::memory_order_release);
        },
        &bctx);

    std::thread tick_thread([&]() {
        pump.pump_synthetic_tick(0.016f, 0x2000);
    });
    EXPECT_TRUE(WaitForSingleObject(bctx.entered_ev, 2000) == WAIT_OBJECT_0);

    std::atomic<bool> unreg_done{false};
    std::thread unreg_thread([&]() {
        pump.unregister_tick_callback(block_cb);
        unreg_done.store(true, std::memory_order_release);
    });
    Sleep(30);
    // Must still be waiting because callback is still in flight
    EXPECT_TRUE(!unreg_done.load(std::memory_order_acquire));
    SetEvent(bctx.release_ev);
    unreg_thread.join();
    tick_thread.join();
    EXPECT_TRUE(bctx.finished.load(std::memory_order_acquire));
    EXPECT_TRUE(unreg_done.load(std::memory_order_acquire));

    CloseHandle(bctx.entered_ev);
    CloseHandle(bctx.release_ev);

    EXPECT_TRUE(pump.unregister_tick_callback(cb_id));
    const auto st = pump.get_status();
    EXPECT_TRUE(st.tick_source == "test_no_camera_pump");
    EXPECT_TRUE(st.tick_count == 3);
    EXPECT_TRUE(st.level_transitions == 1);

    pump.shutdown();
    EXPECT_TRUE(!pump.is_active());
    EXPECT_TRUE(!q.has_consumer());
}

void test_mod_manager_cli_lifecycle_and_server_profile_filtering() {
    namespace fs = std::filesystem;
    const fs::path base = fs::temp_directory_path() /
        ("fc_modmgr_test_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(GetTickCount64()));
    const fs::path src_root = base / "src";
    const fs::path mods_dir = base / "mods";
    const fs::path data = base / "mods-data";
    std::error_code ec;
    fs::remove_all(base, ec);
    fs::create_directories(src_root, ec);

    auto write_text = [](const fs::path& p, const std::string& content) {
        std::error_code wec;
        fs::create_directories(p.parent_path(), wec);
        std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    };

    // 1. Valid client-only visual mod (standard profile only)
    write_text(src_root / "client_pkg" / "mod.json", R"({
        "schema_version": 4,
        "id": "test-client-ui",
        "name": "Test Client UI",
        "version": "1.0.0",
        "target_host_build": "5161504",
        "runtime_profiles": ["standard"],
        "enabled_by_default": true,
        "network": { "side": "client_only", "scope": "visual_only", "sync_config": false },
        "capabilities": []
    })");

    // 2. Valid server-only logic mod (server profile only)
    write_text(src_root / "server_pkg" / "mod.json", R"({
        "schema_version": 4,
        "id": "test-server-admin",
        "name": "Test Server Admin",
        "version": "1.0.0",
        "target_host_build": "5161504",
        "runtime_profiles": ["server"],
        "enabled_by_default": true,
        "network": { "side": "server_only", "scope": "server_logic", "sync_config": false },
        "capabilities": []
    })");

    // 3. Valid shared gameplay mod (both standard & server profiles)
    write_text(src_root / "shared_pkg" / "mod.json", R"({
        "schema_version": 4,
        "id": "test-shared-rules",
        "name": "Test Shared Rules",
        "version": "1.0.0",
        "target_host_build": "5161504",
        "runtime_profiles": ["standard", "server"],
        "enabled_by_default": true,
        "network": { "side": "both", "scope": "gameplay_shared", "sync_config": false },
        "capabilities": []
    })");

    // 4. Invalid legacy v3 manifest must be rejected on install
    write_text(src_root / "bad_v3_pkg" / "mod.json", R"({
        "schema_version": 3,
        "id": "test-bad-v3",
        "version": "0.1.0"
    })");

    const auto r_bad = fc::modmgr::install_mod_from_directory(src_root / "bad_v3_pkg", mods_dir, -1, data);
    EXPECT_TRUE(!r_bad.ok);
    EXPECT_TRUE(!fs::exists(mods_dir / "test-bad-v3"));

    const auto r_cli = fc::modmgr::install_mod_from_directory(src_root / "client_pkg", mods_dir, -1, data);
    const auto r_srv = fc::modmgr::install_mod_from_directory(src_root / "server_pkg", mods_dir, -1, data);
    const auto r_shr = fc::modmgr::install_mod_from_directory(src_root / "shared_pkg", mods_dir, -1, data);
    EXPECT_TRUE(r_cli.ok && r_cli.enabled && r_cli.package_sha256.size() == 64);
    EXPECT_TRUE(r_srv.ok && r_srv.enabled && r_srv.package_sha256.size() == 64);
    EXPECT_TRUE(r_shr.ok && r_shr.enabled && r_shr.package_sha256.size() == 64);

    // Server profile resolution: client-only skipped, server-only & shared active
    fc::conflict::SolveOptions srv_opts{};
    srv_opts.moddata_root = data;
    srv_opts.runtime_profile = "server";
    srv_opts.check_external_assets = false;
    const auto srv_plan = fc::audit::resolve_installed_mods(mods_dir, srv_opts);
    EXPECT_TRUE(!srv_plan.resolution.has_fatal_errors());
    auto find_state = [](const fc::conflict::ResolutionResult& r, const std::string& id) {
        for (const auto& m : r.mods) {
            if (m.id == id) return m.state;
        }
        return fc::conflict::LifecycleState::Disabled;
    };
    auto find_tier = [](const fc::conflict::ResolutionResult& r, const std::string& id) {
        for (const auto& m : r.mods) {
            if (m.id == id) return m.network_tier;
        }
        return fc::conflict::NetworkTier::OpaqueCode;
    };
    EXPECT_TRUE(find_state(srv_plan.resolution, "test-client-ui") == fc::conflict::LifecycleState::ProfileSkipped);
    EXPECT_TRUE(find_state(srv_plan.resolution, "test-server-admin") == fc::conflict::LifecycleState::Active);
    EXPECT_TRUE(find_tier(srv_plan.resolution, "test-server-admin") == fc::conflict::NetworkTier::ServerOnly);
    EXPECT_TRUE(find_state(srv_plan.resolution, "test-shared-rules") == fc::conflict::LifecycleState::Active);
    EXPECT_TRUE(find_tier(srv_plan.resolution, "test-shared-rules") == fc::conflict::NetworkTier::GameplayShared);

    // Standard profile resolution: server-only skipped, client-only & shared active
    fc::conflict::SolveOptions std_opts{};
    std_opts.moddata_root = data;
    std_opts.runtime_profile = "standard";
    std_opts.check_external_assets = false;
    const auto std_plan = fc::audit::resolve_installed_mods(mods_dir, std_opts);
    EXPECT_TRUE(!std_plan.resolution.has_fatal_errors());
    EXPECT_TRUE(find_state(std_plan.resolution, "test-server-admin") == fc::conflict::LifecycleState::ProfileSkipped);
    EXPECT_TRUE(find_state(std_plan.resolution, "test-client-ui") == fc::conflict::LifecycleState::Active);
    EXPECT_TRUE(find_state(std_plan.resolution, "test-shared-rules") == fc::conflict::LifecycleState::Active);

    // Disable -> verify preserved across update -> re-enable -> remove
    bool changed = false;
    std::string err;
    EXPECT_TRUE(fc::modmgr::set_mod_enabled(mods_dir, "test-shared-rules", false, changed, err, data));
    EXPECT_TRUE(changed);

    write_text(src_root / "shared_pkg" / "mod.json", R"({
        "schema_version": 4,
        "id": "test-shared-rules",
        "name": "Test Shared Rules",
        "version": "1.1.0",
        "target_host_build": "5161504",
        "runtime_profiles": ["standard", "server"],
        "enabled_by_default": true,
        "network": { "side": "both", "scope": "gameplay_shared", "sync_config": false },
        "capabilities": []
    })");
    const auto list = data / "@fc" / "enabled_mods.json";
    HANDLE lease = CreateFileW(list.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    EXPECT_TRUE(lease != INVALID_HANDLE_VALUE);
    auto failed_update = fc::modmgr::install_mod_from_directory(src_root / "shared_pkg", mods_dir, 1, data);
    const bool removed = fc::modmgr::remove_installed_mod(mods_dir, "test-server-admin", err, data);
    CloseHandle(lease);
    EXPECT_TRUE(!failed_update.ok && failed_update.error.find("enabled_mods.json") != std::string::npos);
    std::ifstream original(mods_dir / "test-shared-rules" / "mod.json");
    std::string old_manifest((std::istreambuf_iterator<char>(original)), {});
    original.close();
    EXPECT_TRUE(old_manifest.find("1.0.0") != std::string::npos);
    EXPECT_TRUE(!removed && fs::is_regular_file(mods_dir / "test-server-admin" / "mod.json"));

    const auto r_upd = fc::modmgr::install_mod_from_directory(src_root / "shared_pkg", mods_dir, -1, data);
    EXPECT_TRUE(r_upd.ok && r_upd.updated_existing && r_upd.version == "1.1.0" && !r_upd.enabled);

    EXPECT_TRUE(fc::modmgr::set_mod_enabled(mods_dir, "test-shared-rules", true, changed, err, data));
    EXPECT_TRUE(changed);
    EXPECT_TRUE(fc::modmgr::remove_installed_mod(mods_dir, "test-shared-rules", err, data));
    EXPECT_TRUE(!fs::exists(mods_dir / "test-shared-rules"));

    std::vector<std::string> enabled_after;
    bool explicit_flag = false;
    EXPECT_TRUE(fc::modmgr::read_enabled_mods(mods_dir, enabled_after, explicit_flag, err, data));
    EXPECT_TRUE(explicit_flag && enabled_after.size() == 2);

    fs::remove_all(base, ec);
}

void test_server_exit_intent() {
    using fc::core::ExitIntent;
    EXPECT_TRUE(ExitIntent::notify_supervisor()); // standalone
    {
        ExitIntent marker(GetCurrentProcess());
        EXPECT_TRUE(marker.valid() && !marker.requested());
        EXPECT_TRUE(ExitIntent::notify_supervisor());
        EXPECT_TRUE(marker.requested() && marker.requested());
    }
    ExitIntent next(GetCurrentProcess());
    EXPECT_TRUE(next.valid() && !next.requested());
}

void test_server_readiness_and_hook_results() {
    using namespace fc::server;
    auto status = [](const char* stage, bool dedicated = true) {
        return fc::json::make_rpc_ok("1", std::string(R"({"instance_id":"ds","runtime_profile":"server","pid":7,"stage":)") +
            fc::json::quote(stage) + ",\"dedicated_mode\":" + (dedicated ? "true" : "false") + "}");
    };
    EXPECT_TRUE(check_status(status("platform_ready"), "ds", 7) == Readiness::Waiting);
    EXPECT_TRUE(check_status(status("engine_ready"), "ds", 7) == Readiness::Waiting);
    EXPECT_TRUE(check_status(status("activation_failed"), "ds", 7) == Readiness::Failed);
    EXPECT_TRUE(check_status(status("mods_ready"), "ds", 8) == Readiness::Failed);
    EXPECT_TRUE(check_status(status("mods_ready"), "other", 7) == Readiness::Failed);
    EXPECT_TRUE(check_status(status("mods_ready", false), "ds", 7) == Readiness::Failed);
    EXPECT_TRUE(check_status(status("mods_ready"), "ds", 7) == Readiness::Ready);
    std::string result;
    EXPECT_TRUE(!rpc_succeeded(fc::json::make_rpc_error("1", -32601, "missing"), 1, result));
    EXPECT_TRUE(!rpc_succeeded(fc::json::make_rpc_ok("1", R"({"ok":false})"), 1, result));
    EXPECT_TRUE(rpc_succeeded(fc::json::make_rpc_ok("1", R"({"ok":true,"error":""})"), 1, result));
}

void test_server_config_security_and_storage_boundaries() {
    namespace fs = std::filesystem;
    const fs::path base = fs::temp_directory_path() / "fc_srv_cfg_test";

    // 1. Valid example config parses cleanly
    const std::string example = fc::server::format_example_server_config_json(
        "srv-alpha", "datapacks-v3/dp1", "D:/Games/BF1");
    fc::server::ServerConfig cfg{};
    std::string err;
    EXPECT_TRUE(fc::server::parse_server_config_json(example, base, cfg, err));
    EXPECT_TRUE(cfg.instance_id == "srv-alpha");
    EXPECT_TRUE(cfg.control_api.pipe_name == R"(\\.\pipe\FrostCompose_server_srv-alpha)");
    EXPECT_TRUE(!cfg.control_api.tcp_enabled);

    // 2. Non-loopback TCP without >=16-char auth_token MUST be rejected
    const std::string unsafe_tcp = R"({
        "schema_version": 1,
        "instance_id": "srv-net",
        "datapack_dir": "dp",
        "game_assets_dir": "D:/Games/BF1",
        "control_api": { "tcp_enabled": true, "tcp_bind": "0.0.0.0", "tcp_port": 25300, "auth_token": "short" }
    })";
    EXPECT_TRUE(!fc::server::parse_server_config_json(unsafe_tcp, base, cfg, err));
    EXPECT_TRUE(err.find("auth_token") != std::string::npos);

    // 3. Non-loopback TCP with >=16-char auth_token succeeds + IPC hooks parse cleanly
    const std::string safe_tcp = R"({
        "schema_version": 1,
        "instance_id": "srv-net",
        "datapack_dir": "dp",
        "game_assets_dir": "D:/Games/BF1",
        "control_api": { "tcp_enabled": true, "tcp_bind": "0.0.0.0", "tcp_port": 25301, "auth_token": "0123456789abcdef_secret" },
        "on_ready_ipc": [{"method": "ping", "params": {}, "delay_ms": 500, "optional": true}],
        "on_stop_ipc": [{"method": "status", "params": {}}]
    })";
    EXPECT_TRUE(fc::server::parse_server_config_json(safe_tcp, base, cfg, err));
    EXPECT_TRUE(cfg.control_api.tcp_enabled && cfg.control_api.tcp_port == 25301);
    EXPECT_TRUE(cfg.on_ready_ipc.size() == 1 && cfg.on_ready_ipc[0].method == "ping" && cfg.on_ready_ipc[0].delay_ms == 500);
    EXPECT_TRUE(cfg.on_stop_ipc.size() == 1 && cfg.on_stop_ipc[0].method == "status");

    // 4. Storage boundary: log.dir inside game_assets_dir / datapack_dir / mods_dir MUST be rejected
    const std::string bad_log_game = R"({
        "schema_version": 1,
        "instance_id": "srv-badlog",
        "datapack_dir": "dp",
        "game_assets_dir": "D:/Games/BF1",
        "log": { "dir": "D:/Games/BF1/fc_logs" }
    })";
    EXPECT_TRUE(!fc::server::parse_server_config_json(bad_log_game, base, cfg, err));
    EXPECT_TRUE(err.find("log.dir") != std::string::npos);

    const std::string bad_log_mods = R"({
        "schema_version": 1,
        "instance_id": "srv-badlog2",
        "datapack_dir": "dp",
        "game_assets_dir": "D:/Games/BF1",
        "mods_dir": "mods",
        "log": { "dir": "mods/logs" }
    })";
    EXPECT_TRUE(!fc::server::parse_server_config_json(bad_log_mods, base, cfg, err));

    const std::string external = R"({"schema_version":1,"instance_id":"external",
        "datapack_dir":"dp","game_assets_dir":"D:/Games/BF1",
        "log":{"dir":"../portable/shared_assets/logs"}})";
    EXPECT_TRUE(!fc::server::parse_server_config_json(external, base / "cfg", cfg, err, base / "portable"));
    EXPECT_TRUE(err.find("log.dir") != std::string::npos);
    EXPECT_TRUE(fc::server::parse_server_config_json(external, base / "cfg", cfg, err, base / "other"));
    EXPECT_TRUE(fs::path(cfg.mods_dir).lexically_normal() == (base / "other" / "mods").lexically_normal());

    // 5. Bearer token extraction and constant-time equality
    std::string tok;
    EXPECT_TRUE(fc::server::extract_bearer_token("Bearer my-token-12345678", tok) && tok == "my-token-12345678");
    EXPECT_TRUE(fc::server::extract_bearer_token("  bearer   another-tok  ", tok) && tok == "another-tok");
    EXPECT_TRUE(!fc::server::extract_bearer_token("Basic dXNlcjpwYXNz", tok));
    EXPECT_TRUE(fc::server::constant_time_equals("abc123", "abc123"));
    EXPECT_TRUE(!fc::server::constant_time_equals("abc123", "abc124"));
    EXPECT_TRUE(!fc::server::constant_time_equals("abc123", "abc12"));
    EXPECT_TRUE(fc::server::is_loopback_bind("127.0.0.1") && fc::server::is_loopback_bind("::1") &&
                fc::server::is_loopback_bind("localhost") && !fc::server::is_loopback_bind("0.0.0.0"));
}

void test_server_restart_tracker_and_rotating_logger() {
    namespace fs = std::filesystem;
    fc::server::RestartPolicy pol{};
    pol.enabled = true;
    pol.max_restarts = 3;
    pol.window_seconds = 60;
    pol.initial_backoff_ms = 1000;
    pol.max_backoff_ms = 3500;
    pol.stable_reset_seconds = 30;

    fc::server::RestartTracker tracker(pol);
    auto d1 = tracker.record_unexpected_exit(10000, 5000);
    EXPECT_TRUE(d1.should_restart && d1.backoff_ms == 1000 && d1.restarts_in_window == 1);
    auto d2 = tracker.record_unexpected_exit(20000, 5000);
    EXPECT_TRUE(d2.should_restart && d2.backoff_ms == 2000 && d2.restarts_in_window == 2);
    auto d3 = tracker.record_unexpected_exit(30000, 5000);
    EXPECT_TRUE(d3.should_restart && d3.backoff_ms == 3500 && d3.restarts_in_window == 3);
    // 4th exit within 60s window triggers crash loop stop
    auto d4 = tracker.record_unexpected_exit(40000, 5000);
    EXPECT_TRUE(!d4.should_restart && d4.restarts_in_window == 4);

    // After window elapses & stable uptime >= 30s, backoff resets to initial_backoff_ms
    auto d5 = tracker.record_unexpected_exit(200000, 60000);
    EXPECT_TRUE(d5.should_restart && d5.backoff_ms == 1000 && d5.restarts_in_window == 1);

    pol.enabled = false;
    tracker.update_policy(pol);
    auto d6 = tracker.record_unexpected_exit(210000, 1000);
    EXPECT_TRUE(!d6.should_restart);

    // RotatingFileLogger rotation & max_files cap
    const fs::path log_dir = fs::temp_directory_path() /
        ("fc_srv_log_test_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(GetTickCount64()));
    std::error_code ec;
    fs::remove_all(log_dir, ec);
    fc::server::RotatingFileLogger logger;
    std::string err;
    EXPECT_TRUE(logger.configure(log_dir, "srv.log", 4096, 3, err));
    const std::string payload(1000, 'X');
    for (int i = 0; i < 16; ++i) {
        logger.log("INFO", payload);
    }
    EXPECT_TRUE(fs::exists(log_dir / "srv.log"));
    EXPECT_TRUE(fs::exists(log_dir / "srv.log.1"));
    EXPECT_TRUE(fs::exists(log_dir / "srv.log.2"));
    EXPECT_TRUE(!fs::exists(log_dir / "srv.log.3"));
    fs::remove_all(log_dir, ec);
}

void test_external_asset_multifile_bundle_import_usn_and_tamper() {
    namespace fs = std::filesystem;
    const fs::path base = fs::temp_directory_path() / L"fc_multifile_fcasset_test";
    std::error_code ec;
    fs::remove_all(base, ec);
    fs::create_directories(base / L"src", ec);

    const fs::path f1 = base / L"src" / L"backend.dll";
    const fs::path f2 = base / L"src" / L"nav.pack";
    {
        std::ofstream o1(f1, std::ios::binary);
        o1 << "MULTI_BUNDLE_BACKEND_PAYLOAD_V1";
        std::ofstream o2(f2, std::ios::binary);
        for (int i = 0; i < 4096; ++i) o2 << "NAVDATA_01234567";
    }

    fc::assets::ExternalAssetManifest mf{};
    mf.asset_id = "sample-bundle";
    mf.version = "1.0.0";
    mf.target_host_build = "5161504";
    mf.payload_file = "nav.pack";

    const fs::path arc = base / L"sample-bundle.fcasset";
    fc::assets::ExternalAssetManifest built{};
    std::string err;
    EXPECT_TRUE(fc::assets::create_fcasset_bundle_archive(
        {{"backend.dll", f1}, {"nav.pack", f2}}, mf, arc, &built, err));
    EXPECT_TRUE(built.files.size() == 2u);
    EXPECT_TRUE(built.size == fs::file_size(f1) + fs::file_size(f2));
    EXPECT_TRUE(built.sha256 == fc::assets::compute_bundle_sha256(built.files));

    const fs::path store = base / L"shared_assets";
    const fs::path cache = base / L"cache";
    fc::assets::ImportAssetOptions iopts{};
    iopts.verification_cache_root = cache;
    const auto imp = fc::assets::import_fcasset_archive(arc, store, iopts);
    EXPECT_TRUE(imp.ok);
    EXPECT_TRUE(fs::is_regular_file(imp.installed_dir / L"backend.dll"));
    EXPECT_TRUE(fs::is_regular_file(imp.installed_dir / L"nav.pack"));
    EXPECT_TRUE(imp.payload_path == imp.installed_dir / L"nav.pack");

    // Warm verify should reuse v3 trust record (0 bytes read on NTFS USN)
    fc::assets::VerifyAssetOptions vopts{};
    vopts.expected_size = built.size;
    vopts.expected_host_build = "5161504";
    vopts.verification_cache_root = cache;
    fc::assets::AssetStoreReadLease lease;
    EXPECT_TRUE(lease.acquire(store, err));
    vopts.lease = &lease;
    const auto warm = fc::assets::verify_installed_asset(store, built.asset_id, built.sha256, vopts);
    EXPECT_TRUE(warm.status == fc::assets::AssetVerifyStatus::Ok);
    EXPECT_TRUE(warm.reused_trust_record || warm.rehashed);
    lease.release();

    // Tamper the NON-primary file (backend.dll) -> MUST be detected as IntegrityFailed!
    {
        std::ofstream t(imp.installed_dir / L"backend.dll", std::ios::binary | std::ios::in | std::ios::out);
        t.seekp(0);
        t.put('X');
    }
    vopts.lease = nullptr;
    const auto tampered = fc::assets::verify_installed_asset(store, built.asset_id, built.sha256, vopts);
    EXPECT_TRUE(tampered.status == fc::assets::AssetVerifyStatus::IntegrityFailed);
    EXPECT_TRUE(tampered.tampered);

    fs::remove_all(base, ec);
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
        {"ipc_server", test_ipc_server},
        {"synthetic_bf1_rtti_probe", test_synthetic_bf1_rtti_probe},
        {"world_composer_rules", test_world_composer_rules},
        {"asset_composer_rules", test_asset_composer_rules},
        {"conflict_solver_shared_vectors", test_conflict_solver_shared_vectors},
        {"startup_headroom", test_startup_headroom},
        {"inline_hook_chaining_and_audit", test_inline_hook_chaining_and_audit},
        {"inline_hook_live_slab_isolation", test_inline_hook_live_slab_isolation},
        {"resource_registry_arbitration_and_rollback", test_resource_registry_arbitration_and_rollback},
        {"declarative_rules_extraction_and_conflict", test_declarative_rules_extraction_and_conflict},
        {"mod_audit_and_fingerprint", test_mod_audit_and_fingerprint},
        {"portable_state", test_portable_state},
        {"mod_state_concurrency_and_readonly_failure", test_mod_state_concurrency_and_readonly_failure},
        {"external_asset_pipeline_large_tamper_recovery_and_gc", test_external_asset_pipeline_large_tamper_recovery_and_gc},
        {"external_asset_multifile_bundle_import_usn_and_tamper", test_external_asset_multifile_bundle_import_usn_and_tamper},
        {"mod_ipc_routing", test_mod_ipc_routing},
        {"lsx_crypto_m1_vectors", test_lsx_crypto_m1_vectors},
        {"native_lsx_server_loopback_and_dual_instance", test_native_lsx_server_loopback_and_dual_instance},
        {"offline_bootstrap_registry_virtualizer", test_offline_bootstrap_registry_virtualizer},
        {"json_unicode_unescape", test_json_unicode_unescape},
        {"engine_command_queue_budget_expiry_and_generation", test_engine_command_queue_budget_expiry_and_generation},
        {"callback_lifetime_and_deadlines", test_callback_lifetime_and_deadlines},
        {"scene_barrier_and_rule_timer", test_scene_barrier_and_rule_timer},
        {"engine_tick_pump_synthetic_no_camera_and_unregister", test_engine_tick_pump_synthetic_no_camera_and_unregister},
        {"mod_manager_cli_lifecycle_and_server_profile_filtering", test_mod_manager_cli_lifecycle_and_server_profile_filtering},
        {"server_exit_intent", test_server_exit_intent},
        {"server_readiness_and_hook_results", test_server_readiness_and_hook_results},
        {"server_config_security_and_storage_boundaries", test_server_config_security_and_storage_boundaries},
        {"server_restart_tracker_and_rotating_logger", test_server_restart_tracker_and_rotating_logger}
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
