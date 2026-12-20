#include "runtime_host.hpp"

#include <windows.h>

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID) {
    switch (fdwReason) {
        case DLL_PROCESS_ATTACH:
            fc::RuntimeHost::instance().on_dll_attach(hinstDLL);
            break;
        default:
            break;
    }
    return TRUE;
}
