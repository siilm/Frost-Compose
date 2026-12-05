#include "runtime_host.hpp"

#include <windows.h>

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    switch (fdwReason) {
        case DLL_PROCESS_ATTACH:
            fc::RuntimeHost::instance().on_dll_attach(hinstDLL);
            break;
        case DLL_PROCESS_DETACH:
            // Only perform full cleanup when dynamically unloaded (lpvReserved == nullptr).
            // During process termination, OS tears down threads/handles safely.
            if (lpvReserved == nullptr) {
                fc::RuntimeHost::instance().on_dll_detach();
            }
            break;
        default:
            break;
    }
    return TRUE;
}
