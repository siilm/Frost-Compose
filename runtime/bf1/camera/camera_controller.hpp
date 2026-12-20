#pragma once

#include "bf1/world/world_service.hpp"
#include "core/inline_hook.hpp"
#include "core/callback_owner.hpp"
#include "core/vtable_hook.hpp"
#include "sdk/fc_sdk.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace fc::bf1::camera {

struct CameraServiceStatus {
    bool     render_hooked = false;
    bool     world_view_hooked = false;
    bool     override_active = false;
    bool     input_suppressed = false;
    uint64_t hooked_frames = 0;
    uint32_t thread_id = 0;
    FcCameraPose override_pose{};
};

/*
 * BF1 Camera, Render-Frame & Reversible Input Suppression Service (Phase 1B):
 * - Render-layer primitive ONLY (never drains EngineCommandQueue; optional RenderReady branch).
 * - Hooks GameRenderer::vtable[8] to dispatch registered render frame callbacks & apply overrides.
 * - Hooks RenderView::CopyToWorldView (bf1_no_drm.exe 5161504 RVA 0xF75600) via InlineHookManager
 *   to apply any active camera pose override uniformly to both UI/HUD (GR+0x60) and 3D World GPU
 *   RenderViews (GR+0x7720).
 * - Provides scoped, reversible WndProc input suppression (auto-released on level change or detach).
 */
class CameraController {
public:
    CameraController() = default;
    ~CameraController();

    CameraController(const CameraController&) = delete;
    CameraController& operator=(const CameraController&) = delete;

    bool init(const fc::pe::ModuleFingerprint& mod,
              const fc::bf1::world::WorldService* world,
              fc::core::InlineHookManager* inline_hooks);
    void shutdown();

    bool is_hooked() const noexcept { return render_hook_.is_installed(); }
    CameraServiceStatus get_status() const;

    /* Pure framework primitives exposed to C ABI (FcHostApi) and IPC */
    bool get_current_camera_pose(FcCameraPose& out_pose) const;
    bool set_camera_override(const FcCameraPose& pose);
    void clear_camera_override();
    bool is_override_active() const;

    void set_input_suppressed(bool suppressed);

    uint64_t register_frame_callback(FcFrameCallback fn, void* user_data,
                                     std::shared_ptr<core::CallbackOwner> owner = {});
    void remove_owner(const std::shared_ptr<core::CallbackOwner>& owner);
    bool unregister_frame_callback(uint64_t callback_id);

    HWND get_game_window() const { return find_game_window(); }

private:
    struct FrameCallbackSlot {
        std::shared_ptr<core::CallbackOwner> owner;
        uint64_t              id = 0;
        FcFrameCallback       fn = nullptr;
        void*                 user_data = nullptr;
        std::atomic<bool>     active{true};
        std::atomic<uint32_t> in_flight{0};
    };

    static void __fastcall hooked_game_renderer_frame(void* game_renderer);
    static void __fastcall hooked_render_view_copy(void* dst_rv, void* src_rv);
    static LRESULT CALLBACK hooked_wndproc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);

    void detach_renderer();
    void on_render_frame(void* game_renderer);
    void on_render_view_copy(void* dst_rv, void* src_rv);

    void apply_override_to_buffer(uint8_t* rv_buf, size_t rv_size, const FcCameraPose& pose) const;
    void apply_override_to_live_views(const FcCameraPose& pose);

    void attach_input_suppression();
    void detach_input_suppression();
    HWND find_game_window() const;

    static std::atomic<CameraController*> s_active_;

    const fc::bf1::world::WorldService* world_ = nullptr;
    fc::core::InlineHookManager*        inline_hooks_ = nullptr;
    fc::hook::VTableHook                render_hook_;
    std::atomic<uint64_t>               rv_copy_hook_id_{0};
    void*                               rv_copy_trampoline_ = nullptr;
    std::atomic<uint32_t>               rv_copy_in_flight_{0};
    std::atomic<uint32_t>               dispatch_tid_{0};
    std::atomic<uint32_t>               render_tid_{0};

    mutable std::mutex                                mu_;
    bool                                              override_active_ = false;
    FcCameraPose                                      override_pose_{};
    bool                                              want_input_suppressed_ = false;
    bool                                              input_suppressed_ = false;
    uint64_t                                          hooked_frames_ = 0;
    uint64_t                                          next_cb_id_ = 1;
    std::vector<std::shared_ptr<FrameCallbackSlot>>   frame_callbacks_;

    uintptr_t                       last_level_va_ = 0;
    ULONGLONG                       last_tick_ms_ = 0;

    HWND                            subclassed_hwnd_ = nullptr;
    WNDPROC                         orig_wndproc_ = nullptr;
    bool                            wndproc_warned_ = false;
};

} // namespace fc::bf1::camera
