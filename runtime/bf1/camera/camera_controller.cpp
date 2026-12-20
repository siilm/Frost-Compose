#include "bf1/camera/camera_controller.hpp"
#include "core/log.hpp"
#include "core/memory.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace fc::bf1::camera {

std::atomic<CameraController*> CameraController::s_active_{nullptr};

namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kDegToRad = kPi / 180.0f;
constexpr float kRadToDeg = 180.0f / kPi;

// Verified prologue of RenderView::CopyToWorldView on bf1_no_drm.exe (5161504, RVA 0xF75600):
//   48 89 5C 24 08   mov [rsp+8], rbx
//   57               push rdi
//   48 83 EC 20      sub rsp, 0x20
constexpr uint8_t kRvCopyDirectPrologue[10] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20
};
constexpr const char* kCameraHookOwner = "__fc_camera__";

void mul_mat4(const float a[16], const float b[16], float out[16]) noexcept {
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k) {
                sum += a[r * 4 + k] * b[k * 4 + c];
            }
            out[r * 4 + c] = sum;
        }
    }
}

struct EnumWinCtx {
    DWORD pid = 0;
    HWND  found = nullptr;
    LONG  best_area = 0;
};

BOOL CALLBACK enum_windows_cb(HWND hwnd, LPARAM lparam) {
    auto* ctx = reinterpret_cast<EnumWinCtx*>(lparam);
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == ctx->pid && IsWindowVisible(hwnd)) {
        const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        if ((ex & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT)) != 0) {
            return TRUE;
        }
        wchar_t cls[64]{};
        GetClassNameW(hwnd, cls, 64);
        if (_wcsicmp(cls, L"ConsoleWindowClass") == 0) {
            return TRUE;
        }
        RECT rc{};
        if (GetClientRect(hwnd, &rc)) {
            const LONG w = rc.right - rc.left;
            const LONG h = rc.bottom - rc.top;
            if (w >= 320 && h >= 200 && w * h > ctx->best_area) {
                ctx->best_area = w * h;
                ctx->found = hwnd;
            }
        }
    }
    return TRUE;
}

} // namespace

CameraController::~CameraController() {
    shutdown();
}

bool CameraController::init(const fc::pe::ModuleFingerprint& mod,
                            const fc::bf1::world::WorldService* world,
                            fc::core::InlineHookManager* inline_hooks) {
    detach_renderer();
    if (!world || !world->is_ready()) {
        return false;
    }

    world_ = world;
    inline_hooks_ = inline_hooks;

    const uintptr_t gr = world_->get_game_renderer();
    if (!gr) {
        fc::log::warn("camera", "GameRenderer instance is null; skipping render hook");
        return false;
    }

    uintptr_t vtable_va = 0;
    if (!fc::mem::safe_read(gr, vtable_va) ||
        vtable_va < mod.image_base || vtable_va >= mod.image_base + mod.size_of_image) {
        fc::log::warn("camera", "GameRenderer vtable outside host module; refusing hook");
        return false;
    }

    render_tid_.store(0, std::memory_order_release);
    last_tick_ms_ = GetTickCount64();
    CameraController* expected = nullptr;
    if (!s_active_.compare_exchange_strong(expected, this, std::memory_order_acq_rel)) {
        fc::log::warn("camera", "another CameraController instance is already active");
        return false;
    }

    if (!render_hook_.install("GameRenderer::Render",
                              vtable_va,
                              fc::bf1::world::VerifiedWorldOffsets::kGrVtableRender,
                              reinterpret_cast<void*>(&CameraController::hooked_game_renderer_frame),
                              mod.image_base,
                              mod.size_of_image)) {
        s_active_.store(nullptr, std::memory_order_release);
        world_ = nullptr;
        inline_hooks_ = nullptr;
        return false;
    }

    const uintptr_t rv_target = world_->singletons().fn_render_view_copy;
    if (rv_target != 0 && inline_hooks_ != nullptr) {
        uint64_t hid = 0;
        std::string err;
        if (inline_hooks_->install(
                kCameraHookOwner,
                rv_target,
                reinterpret_cast<void*>(&CameraController::hooked_render_view_copy),
                &rv_copy_trampoline_,
                kRvCopyDirectPrologue,
                sizeof(kRvCopyDirectPrologue),
                0,
                hid,
                err)) {
            rv_copy_hook_id_ = hid;
            fc::log::info("camera", "installed RenderView::CopyToWorldView inline hook", {
                {"hook_id", std::to_string(hid)}
            });
        } else {
            fc::log::warn("camera", "RenderView::CopyToWorldView inline hook failed", {
                {"error", err}
            });
        }
    }

    fc::log::info("camera", "camera & render-frame service initialized", {
        {"render_hook", render_hook_.is_installed() ? "true" : "false"},
        {"world_view_hook", rv_copy_hook_id_ != 0 ? "true" : "false"}
    });
    return true;
}

void CameraController::detach_renderer() {
    render_hook_.uninstall();
    detach_input_suppression();
    if (inline_hooks_ && rv_copy_hook_id_ != 0) {
        inline_hooks_->uninstall(rv_copy_hook_id_);
        rv_copy_hook_id_ = 0;
        while (rv_copy_in_flight_.load(std::memory_order_acquire) != 0) {
            Sleep(1);
        }
        rv_copy_trampoline_ = nullptr;
    }
    CameraController* expected = this;
    s_active_.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);

    world_ = nullptr;
    inline_hooks_ = nullptr;
}

void CameraController::shutdown() {
    detach_renderer();
    std::vector<std::shared_ptr<FrameCallbackSlot>> slots;
    {
        std::lock_guard<std::mutex> lk(mu_);
        override_active_ = false;
        want_input_suppressed_ = false;
        input_suppressed_ = false;
        slots.swap(frame_callbacks_);
    }
    const DWORD self_tid = GetCurrentThreadId();
    for (auto& slot : slots) {
        slot->active.store(false, std::memory_order_release);
        while (slot->in_flight.load(std::memory_order_acquire) != 0) {
            if (dispatch_tid_.load(std::memory_order_acquire) == self_tid) {
                break;
            }
            Sleep(1);
        }
    }

}

CameraServiceStatus CameraController::get_status() const {
    std::lock_guard<std::mutex> lk(mu_);
    CameraServiceStatus st{};
    st.render_hooked = render_hook_.is_installed();
    st.world_view_hooked = (rv_copy_hook_id_ != 0);
    st.override_active = override_active_;
    st.input_suppressed = input_suppressed_;
    st.hooked_frames = hooked_frames_;
    st.thread_id = render_tid_.load(std::memory_order_acquire);
    st.override_pose = override_pose_;
    return st;
}

bool CameraController::get_current_camera_pose(FcCameraPose& out_pose) const {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (override_active_ && override_pose_.valid) {
            out_pose = override_pose_;
            out_pose.struct_size = static_cast<uint32_t>(sizeof(FcCameraPose));
            out_pose.abi_version = FC_SDK_ABI_VERSION;
            return true;
        }
    }

    if (!world_) return false;
    const auto snap = world_->read_camera_snapshot();
    out_pose.struct_size = static_cast<uint32_t>(sizeof(FcCameraPose));
    out_pose.abi_version = FC_SDK_ABI_VERSION;
    out_pose.valid = snap.valid ? 1u : 0u;
    if (!snap.valid) return false;

    for (int i = 0; i < 3; ++i) {
        out_pose.pos[i] = snap.pos[i];
        out_pose.right[i] = snap.right[i];
        out_pose.up[i] = snap.up[i];
        out_pose.forward[i] = snap.forward[i];
    }
    out_pose.fov_deg = snap.fov_y_rad * kRadToDeg;
    return true;
}

bool CameraController::set_camera_override(const FcCameraPose& pose) {
    if (pose.struct_size < sizeof(FcCameraPose) ||
        (pose.abi_version != 0 && pose.abi_version != FC_SDK_ABI_VERSION)) {
        return false;
    }
    std::lock_guard<std::mutex> lk(mu_);
    override_pose_ = pose;
    override_pose_.struct_size = static_cast<uint32_t>(sizeof(FcCameraPose));
    override_pose_.abi_version = FC_SDK_ABI_VERSION;
    override_pose_.fov_deg = std::clamp(pose.fov_deg, 10.0f, 140.0f);
    override_pose_.valid = 1u;
    override_active_ = true;
    return true;
}

void CameraController::clear_camera_override() {
    std::lock_guard<std::mutex> lk(mu_);
    override_active_ = false;
}

bool CameraController::is_override_active() const {
    std::lock_guard<std::mutex> lk(mu_);
    return override_active_;
}

void CameraController::set_input_suppressed(bool suppressed) {
    std::lock_guard<std::mutex> lk(mu_);
    want_input_suppressed_ = suppressed;
}

uint64_t CameraController::register_frame_callback(FcFrameCallback fn, void* user_data,
                                                     std::shared_ptr<core::CallbackOwner> owner) {
    if (!fn) return 0;
    std::lock_guard<std::mutex> lk(mu_);
    auto slot = std::make_shared<FrameCallbackSlot>();
    slot->id = next_cb_id_++;
    slot->owner = std::move(owner);
    slot->fn = fn;
    slot->user_data = user_data;
    const uint64_t id = slot->id;
    frame_callbacks_.push_back(std::move(slot));
    return id;
}

void CameraController::remove_owner(const std::shared_ptr<core::CallbackOwner>& owner) {
    std::lock_guard lock(mu_);
    std::erase_if(frame_callbacks_, [&](const auto& slot) {
        if (slot->owner != owner) return false;
        slot->active.store(false, std::memory_order_release);
        return true;
    });
}

bool CameraController::unregister_frame_callback(uint64_t callback_id) {
    if (callback_id == 0) return false;
    std::shared_ptr<FrameCallbackSlot> removed;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto it = frame_callbacks_.begin(); it != frame_callbacks_.end(); ++it) {
            if ((*it)->id == callback_id) {
                removed = std::move(*it);
                frame_callbacks_.erase(it);
                break;
            }
        }
    }
    if (!removed) return false;
    removed->active.store(false, std::memory_order_release);
    const DWORD self_tid = GetCurrentThreadId();
    while (removed->in_flight.load(std::memory_order_acquire) != 0) {
        if (dispatch_tid_.load(std::memory_order_acquire) == self_tid) {
            break;
        }
        Sleep(1);
    }
    return true;
}

HWND CameraController::find_game_window() const {
    EnumWinCtx ctx{};
    ctx.pid = GetCurrentProcessId();
    EnumWindows(&enum_windows_cb, reinterpret_cast<LPARAM>(&ctx));
    return ctx.found;
}

void CameraController::attach_input_suppression() {
    if (subclassed_hwnd_ != nullptr) return;
    HWND hwnd = find_game_window();
    if (!hwnd) return;

    SetLastError(0);
    WNDPROC prev = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&CameraController::hooked_wndproc)));
    if (prev && prev != &CameraController::hooked_wndproc) {
        subclassed_hwnd_ = hwnd;
        orig_wndproc_ = prev;
        std::lock_guard<std::mutex> lk(mu_);
        input_suppressed_ = true;
        fc::log::info("camera", "reversible input suppression attached");
    } else if (!prev && !wndproc_warned_) {
        wndproc_warned_ = true;
        fc::log::warn("camera", "SetWindowLongPtrW failed", {{"err", std::to_string(GetLastError())}});
    }
}

void CameraController::detach_input_suppression() {
    if (subclassed_hwnd_ && orig_wndproc_) {
        SetWindowLongPtrW(subclassed_hwnd_, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(orig_wndproc_));
        fc::log::info("camera", "reversible input suppression released");
    }
    subclassed_hwnd_ = nullptr;
    orig_wndproc_ = nullptr;
    std::lock_guard<std::mutex> lk(mu_);
    input_suppressed_ = false;
}

LRESULT CALLBACK CameraController::hooked_wndproc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    CameraController* self = s_active_;
    WNDPROC orig = self ? self->orig_wndproc_ : nullptr;

    if (self) {
        if (msg == WM_KILLFOCUS || msg == WM_CLOSE || msg == WM_DESTROY ||
            msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP) {
            if (orig) return CallWindowProcW(orig, hwnd, msg, wparam, lparam);
            return DefWindowProcW(hwnd, msg, wparam, lparam);
        }

        switch (msg) {
            case WM_KEYDOWN:
            case WM_KEYUP:
            case WM_CHAR:
            case WM_LBUTTONDOWN:
            case WM_LBUTTONUP:
            case WM_RBUTTONDOWN:
            case WM_RBUTTONUP:
            case WM_MBUTTONDOWN:
            case WM_MBUTTONUP:
            case WM_MOUSEWHEEL:
            case WM_MOUSEMOVE:
            case WM_INPUT:
                return 0;
            default:
                break;
        }
    }

    if (orig) {
        return CallWindowProcW(orig, hwnd, msg, wparam, lparam);
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

void CameraController::apply_override_to_buffer(uint8_t* rv_buf, size_t rv_size, const FcCameraPose& pose) const {
    if (!rv_buf || rv_size < 0x4A0) return;

    const float back[3] = {-pose.forward[0], -pose.forward[1], -pose.forward[2]};

    fc::bf1::world::Mat4 world_mat{};
    world_mat.m[0]  = pose.right[0]; world_mat.m[1]  = pose.right[1]; world_mat.m[2]  = pose.right[2]; world_mat.m[3]  = 0.0f;
    world_mat.m[4]  = pose.up[0];    world_mat.m[5]  = pose.up[1];    world_mat.m[6]  = pose.up[2];    world_mat.m[7]  = 0.0f;
    world_mat.m[8]  = back[0];       world_mat.m[9]  = back[1];       world_mat.m[10] = back[2];       world_mat.m[11] = 0.0f;
    world_mat.m[12] = pose.pos[0];   world_mat.m[13] = pose.pos[1];   world_mat.m[14] = pose.pos[2];   world_mat.m[15] = 1.0f;

    fc::bf1::world::Mat4 view_mat{};
    view_mat.m[0]  = pose.right[0]; view_mat.m[1]  = pose.up[0]; view_mat.m[2]  = back[0]; view_mat.m[3]  = 0.0f;
    view_mat.m[4]  = pose.right[1]; view_mat.m[5]  = pose.up[1]; view_mat.m[6]  = back[1]; view_mat.m[7]  = 0.0f;
    view_mat.m[8]  = pose.right[2]; view_mat.m[9]  = pose.up[2]; view_mat.m[10] = back[2]; view_mat.m[11] = 0.0f;
    view_mat.m[12] = -(pose.right[0] * pose.pos[0] + pose.right[1] * pose.pos[1] + pose.right[2] * pose.pos[2]);
    view_mat.m[13] = -(pose.up[0] * pose.pos[0]    + pose.up[1] * pose.pos[1]    + pose.up[2] * pose.pos[2]);
    view_mat.m[14] = -(back[0] * pose.pos[0]       + back[1] * pose.pos[1]       + back[2] * pose.pos[2]);
    view_mat.m[15] = 1.0f;

    fc::bf1::world::Mat4 view_t{};
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            view_t.m[r * 4 + c] = view_mat.m[c * 4 + r];
        }
    }

    fc::bf1::world::Mat4 proj_mat{};
    std::memcpy(&proj_mat, rv_buf + fc::bf1::world::VerifiedWorldOffsets::kRvProjMatrix, sizeof(proj_mat));

    float orig_fov_rad = 0.0f;
    std::memcpy(&orig_fov_rad, rv_buf + fc::bf1::world::VerifiedWorldOffsets::kRvFovY, sizeof(orig_fov_rad));
    const float fov_rad = pose.fov_deg * kDegToRad;
    if (orig_fov_rad > 0.05f && orig_fov_rad < 3.0f && std::abs(fov_rad - orig_fov_rad) > 1e-4f) {
        const float scale = std::tan(orig_fov_rad * 0.5f) / std::tan(fov_rad * 0.5f);
        proj_mat.m[0] *= scale;
        proj_mat.m[5] *= scale;
        std::memcpy(rv_buf + fc::bf1::world::VerifiedWorldOffsets::kRvProjMatrix, &proj_mat, sizeof(proj_mat));
    }

    fc::bf1::world::Mat4 view_proj{};
    mul_mat4(view_mat.m, proj_mat.m, view_proj.m);

    const float zero_origin[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    std::memcpy(rv_buf + fc::bf1::world::VerifiedWorldOffsets::kRvLocalTransform, &world_mat, sizeof(world_mat));
    std::memcpy(rv_buf + fc::bf1::world::VerifiedWorldOffsets::kRvWorldTransform, &world_mat, sizeof(world_mat));
    std::memcpy(rv_buf + 0x80, zero_origin, sizeof(zero_origin));
    std::memcpy(rv_buf + fc::bf1::world::VerifiedWorldOffsets::kRvFovYAlt, &fov_rad, sizeof(fov_rad));
    std::memcpy(rv_buf + fc::bf1::world::VerifiedWorldOffsets::kRvFovY, &fov_rad, sizeof(fov_rad));
    std::memcpy(rv_buf + fc::bf1::world::VerifiedWorldOffsets::kRvViewMatrix, &view_mat, sizeof(view_mat));
    std::memcpy(rv_buf + fc::bf1::world::VerifiedWorldOffsets::kRvViewMatrixT, &view_t, sizeof(view_t));
    std::memcpy(rv_buf + fc::bf1::world::VerifiedWorldOffsets::kRvViewMatrixInv, &world_mat, sizeof(world_mat));
    std::memcpy(rv_buf + fc::bf1::world::VerifiedWorldOffsets::kRvViewProj, &view_proj, sizeof(view_proj));
}

void CameraController::apply_override_to_live_views(const FcCameraPose& pose) {
    if (!world_) return;
    const uintptr_t hud_rv = world_->get_render_view();
    uintptr_t targets[2] = {hud_rv, 0};

    const uintptr_t gr = world_->get_game_renderer();
    if (gr) {
        uintptr_t world_rv = 0;
        if (fc::mem::safe_read(gr + fc::bf1::world::VerifiedWorldOffsets::kGrWorldRenderView, world_rv) &&
            fc::mem::is_canonical_user_ptr(world_rv) && world_rv != hud_rv) {
            targets[1] = world_rv;
        }
    }

    for (uintptr_t t : targets) {
        if (!t) continue;
        alignas(16) uint8_t buf[0x520]{};
        if (fc::mem::safe_read_bytes(t, buf, sizeof(buf))) {
            apply_override_to_buffer(buf, sizeof(buf), pose);
            std::memcpy(reinterpret_cast<void*>(t), buf, sizeof(buf));
        }
    }
}

void __fastcall CameraController::hooked_game_renderer_frame(void* game_renderer) {
    CameraController* self = s_active_.load(std::memory_order_acquire);
    if (!self) return;

    fc::hook::VTableHook::ScopedCall guard(self->render_hook_);
    auto orig = self->render_hook_.original<void(__fastcall*)(void*)>();

    self->on_render_frame(game_renderer);

    if (orig) {
        orig(game_renderer);
    }
}

void __fastcall CameraController::hooked_render_view_copy(void* dst_rv, void* src_rv) {
    CameraController* self = s_active_.load(std::memory_order_acquire);
    if (!self) return;

    self->rv_copy_in_flight_.fetch_add(1, std::memory_order_acq_rel);
    struct FlightGuard {
        std::atomic<uint32_t>& counter;
        ~FlightGuard() { counter.fetch_sub(1, std::memory_order_acq_rel); }
    } guard{self->rv_copy_in_flight_};

    self->on_render_view_copy(dst_rv, src_rv);
}

void CameraController::on_render_view_copy(void* dst_rv, void* src_rv) {
    auto orig = reinterpret_cast<void(__fastcall*)(void*, void*)>(
        std::atomic_ref<void*>(rv_copy_trampoline_).load(std::memory_order_acquire));
    if (!orig) return;

    bool active = false;
    FcCameraPose pose{};
    {
        std::lock_guard<std::mutex> lk(mu_);
        active = override_active_;
        pose = override_pose_;
    }

    if (!active || !src_rv) {
        orig(dst_rv, src_rv);
        return;
    }

    alignas(16) uint8_t src_copy[0x520]{};
    if (!fc::mem::safe_read_bytes(reinterpret_cast<uintptr_t>(src_rv), src_copy, sizeof(src_copy))) {
        orig(dst_rv, src_rv);
        return;
    }

    apply_override_to_buffer(src_copy, sizeof(src_copy), pose);
    orig(dst_rv, src_copy);
}

void CameraController::on_render_frame(void* /*game_renderer*/) {
    const DWORD tid = GetCurrentThreadId();
    render_tid_.store(tid, std::memory_order_release);
    dispatch_tid_.store(tid, std::memory_order_release);
    struct TidGuard {
        std::atomic<uint32_t>& dtid;
        ~TidGuard() { dtid.store(0, std::memory_order_release); }
    } tid_guard{dispatch_tid_};

    const ULONGLONG now = GetTickCount64();
    const float dt = std::clamp(static_cast<float>(now - last_tick_ms_) / 1000.0f, 0.0001f, 0.1f);
    last_tick_ms_ = now;

    // Auto-clear camera override & input suppression on level transitions.
    if (world_) {
        const uintptr_t cur_level = world_->get_client_level();
        if (last_level_va_ != 0 && cur_level != last_level_va_) {
            clear_camera_override();
            set_input_suppressed(false);
            detach_input_suppression();
            fc::log::info("camera", "level transition detected; camera override & input suppression cleared");
        }
        last_level_va_ = cur_level;
    }

    // Snapshot registered C-ABI render frame callbacks and invoke outside mutex
    std::vector<std::shared_ptr<FrameCallbackSlot>> cbs;
    bool want_suppress = false;
    bool override_active = false;
    FcCameraPose pose{};
    {
        std::lock_guard<std::mutex> lk(mu_);
        ++hooked_frames_;
        cbs = frame_callbacks_;
        want_suppress = want_input_suppressed_;
        override_active = override_active_;
        pose = override_pose_;
    }

    for (const auto& slot : cbs) {
        if (!slot->active.load(std::memory_order_acquire)) continue;
        core::CallbackOwner::Lease lease(slot->owner);
        if (slot->owner && !lease) continue;
        slot->in_flight.fetch_add(1, std::memory_order_acq_rel);
        if (slot->active.load(std::memory_order_acquire) && slot->fn) {
            try { slot->fn(dt, slot->user_data); }
            catch (...) {
                slot->active.store(false, std::memory_order_release);
                fc::log::error("camera", "Disabled throwing frame callback");
            }
        }
        slot->in_flight.fetch_sub(1, std::memory_order_acq_rel);
    }

    // Re-read override/suppression state after mod callbacks ran on this frame
    {
        std::lock_guard<std::mutex> lk(mu_);
        want_suppress = want_input_suppressed_;
        override_active = override_active_;
        pose = override_pose_;
    }

    if (want_suppress) {
        attach_input_suppression();
    } else if (subclassed_hwnd_ != nullptr) {
        detach_input_suppression();
    }

    if (override_active) {
        apply_override_to_live_views(pose);
    }
}

} // namespace fc::bf1::camera
