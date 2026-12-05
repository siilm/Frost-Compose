#include <windows.h>

#include <cstdio>
#include <cstdlib>

int main(int argc, char** argv) {
    DWORD duration_ms = 30000;
    if (argc >= 2) {
        duration_ms = static_cast<DWORD>(std::strtoul(argv[1], nullptr, 10));
    }
    std::printf("READY %lu\n", static_cast<unsigned long>(GetCurrentProcessId()));
    std::fflush(stdout);
    Sleep(duration_ms);
    return 0;
}
