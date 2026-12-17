#pragma once

#include <windows.h>
#include <string>

namespace fc::core {

// The supervisor keeps this event alive until the process has actually exited.
// Include creation time so a recycled PID cannot inherit a previous stop request.
inline std::wstring exit_event_name(HANDLE process) {
    FILETIME birth{}, end{}, kernel{}, user{};
    const DWORD pid = GetProcessId(process);
    if (!pid || !GetProcessTimes(process, &birth, &end, &kernel, &user)) return {};
    return L"Local\\FrostCompose_exit_" + std::to_wstring(pid) + L"_" +
        std::to_wstring((static_cast<ULONGLONG>(birth.dwHighDateTime) << 32) | birth.dwLowDateTime);
}

class ExitIntent {
public:
    explicit ExitIntent(HANDLE process) {
        const auto name = exit_event_name(process);
        if (!name.empty()) event_ = CreateEventW(nullptr, TRUE, FALSE, name.c_str());
    }
    ~ExitIntent() { if (event_) CloseHandle(event_); }
    ExitIntent(const ExitIntent&) = delete;
    ExitIntent& operator=(const ExitIntent&) = delete;
    bool valid() const { return event_ != nullptr; }
    bool requested() const { return event_ && WaitForSingleObject(event_, 0) == WAIT_OBJECT_0; }

    static bool notify_supervisor() {
        const auto name = exit_event_name(GetCurrentProcess());
        if (name.empty()) return false;
        HANDLE event = OpenEventW(EVENT_MODIFY_STATE, FALSE, name.c_str());
        if (!event) return GetLastError() == ERROR_FILE_NOT_FOUND; // standalone or desktop
        const bool ok = SetEvent(event) != FALSE;
        CloseHandle(event);
        return ok;
    }
private:
    HANDLE event_ = nullptr;
};

} // namespace fc::core
