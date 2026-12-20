#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <string_view>

int main(int argc, char** argv) {
    DWORD duration_ms = 30000;
    if (argc >= 2) {
        duration_ms = static_cast<DWORD>(std::strtoul(argv[1], nullptr, 10));
    }
    std::printf("READY %lu\n", static_cast<unsigned long>(GetCurrentProcessId()));
    std::fflush(stdout);
    if (argc > 2 && std::string_view(argv[2]) == "--window") {
        FILE* marker = std::fopen("fixture.cwd", "wx");
        if (!marker) return 3;
        std::fprintf(marker, "%lu\n%s", static_cast<unsigned long>(GetCurrentProcessId()), std::getenv("PATH"));
        std::fclose(marker);
        HWND window = CreateWindowExW(WS_EX_APPWINDOW, L"STATIC", L"FC test", WS_OVERLAPPEDWINDOW,
                                      0, 0, 1, 1, nullptr, nullptr, nullptr, nullptr);
        if (!window) return 2;
        const auto deadline = GetTickCount64() + duration_ms;
        while (IsWindow(window) && GetTickCount64() < deadline) {
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
            Sleep(10);
        }
    } else Sleep(duration_ms);
    if (argc > 2 && std::string_view(argv[2]) == "--exit-test") return 37;
    return 0;
}
