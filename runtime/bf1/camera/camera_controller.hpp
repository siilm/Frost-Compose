#pragma once

#include "bf1/world/world_service.hpp"
#include "core/ipc_server.hpp"
#include "core/vtable_hook.hpp"
#include "sdk/fc_sdk.h"

#include <windows.h>

#include <cstdint>
#include <mutex>
#include <vector>

namespace fc::bf1::camera {

struct CameraServiceStatus {
    bool     render_hooked = false;
    bool     world_view_hooked = false;
    bool     override_active = false;
    bool     input_suppressed = false;
    uint64_t hooked_frames = 0;
    FcCameraPose override_pose{};
};

/*
 * BF1 Camera, Frame-Tick & Reversible Input Suppression Service (Level 2 Section 3.3):
 * - Framework primitive layer ONLY (zero FreeCam keybinds or mod-specific flight controls).
 * - Hooks GameRenderer::vtable[8] to drain EngineCommandQueue & dispatch registered frame callbacks.
 * - Hooks RenderView::CopyToWorldView (0x140F72590) to apply any active camera pose override
 *   uniformly to both UI/HUD (GR+0x60) and 3D World GPU RenderViews (GR+0x7720).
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
              fc::ipc::EngineCommandQueue* engine_queue);
    void shutdown();

    bool is_hooked() const noexcept { return render_hook_.is_installed(); }
    CameraServiceStatus get_status() const;

    /* Pure framework primitives exposed to C ABI (FcHostApi) and IPC */
    bool get_current_camera_pose(FcCameraPose& out_pose) const;
    bool set_camera_override(const FcCameraPose& pose);
    void clear_camera_override();
    bool is_override_active() const;

    void set_input_suppressed(bool suppressed);

    uint64_t register_frame_callback(FcFrameCallback fn, void* user_data);
    bool unregister_frame_callback(uint64_t callback_id);

    HWND get_game_window() const { return find_game_window(); }

private:
    struct FrameCallbackEntry {
        uint64_t        id = 0;
        FcFrameCallback fn = nullptr;
        void*           user_data = nullptr;
    };

    static void __fastcall hooked_game_renderer_frame(void* game_renderer);
    static void __fastcall hooked_render_view_copy(void* dst_rv, void* src_rv);
    static LRESULT CALLBACK hooked_wndproc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);

    void on_engine_frame(void* game_renderer);
    void on_render_view_copy(void* dst_rv, void* src_rv);

    void apply_override_to_buffer(uint8_t* rv_buf, size_t rv_size, const FcCameraPose& pose) const;
    void apply_override_to_live_views(const FcCameraPose& pose);

    void attach_input_suppression();
    void detach_input_suppression();
    HWND find_game_window() const;

    static CameraController* s_active_;

    const fc::bf1::world::WorldService* world_ = nullptr;
    fc::ipc::EngineCommandQueue*        engine_queue_ = nullptr;
    fc::hook::VTableHook                render_hook_;
    fc::hook::StubHook                  rv_copy_hook_;

    mutable std::mutex              mu_;
    bool                            override_active_ = false;
    FcCameraPose                    override_pose_{};
    bool                            want_input_suppressed_ = false;
    bool                            input_suppressed_ = false;
    uint64_t                        hooked_frames_ = 0;
    uint64_t                        next_cb_id_ = 1;
    std::vector<FrameCallbackEntry> frame_callbacks_;

    uintptr_t                       last_level_va_ = 0;
    ULONGLONG                       last_tick_ms_ = 0;

    HWND                            subclassed_hwnd_ = nullptr;
    WNDPROC                         orig_wndproc_ = nullptr;
    bool                            wndproc_warned_ = false;
};

} // namespace fc::bf1::camera
