#pragma once

#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <string>

namespace fc::pipe {

constexpr uint32_t kMaxFrame = 4u * 1024u * 1024u;

class Io {
    HANDLE pipe_;
    HANDLE event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    bool complete(OVERLAPPED& op, ULONGLONG deadline, DWORD& count) const {
        const auto now = GetTickCount64();
        if (now < deadline && WaitForSingleObject(event_, static_cast<DWORD>(deadline - now)) == WAIT_OBJECT_0)
            return GetOverlappedResult(pipe_, &op, &count, FALSE) != FALSE;
        CancelIoEx(pipe_, &op);
        // Drain cancellation before the stack OVERLAPPED and the caller's buffer expire.
        GetOverlappedResult(pipe_, &op, &count, TRUE);
        return false;
    }

    bool transfer(char* data, DWORD length, bool write, ULONGLONG deadline) const {
        while (length) {
            if (!event_ || GetTickCount64() >= deadline) return false;
            OVERLAPPED op{};
            op.hEvent = event_;
            ResetEvent(event_);
            DWORD count = 0;
            const BOOL ok = write ? WriteFile(pipe_, data, length, &count, &op)
                                  : ReadFile(pipe_, data, length, &count, &op);
            if (!ok && (GetLastError() != ERROR_IO_PENDING || !complete(op, deadline, count))) return false;
            if (!count) return false;
            data += count;
            length -= count;
        }
        return true;
    }

public:
    explicit Io(HANDLE pipe) : pipe_(pipe) {}
    ~Io() { if (event_) CloseHandle(event_); CloseHandle(pipe_); }
    Io(const Io&) = delete;
    Io& operator=(const Io&) = delete;

    bool accept(ULONGLONG deadline) const {
        if (!event_) return false;
        OVERLAPPED op{};
        op.hEvent = event_;
        if (ConnectNamedPipe(pipe_, &op)) return true;
        const DWORD err = GetLastError();
        DWORD count = 0;
        return err == ERROR_PIPE_CONNECTED || (err == ERROR_IO_PENDING && complete(op, deadline, count));
    }

    bool read(std::string& frame, ULONGLONG deadline) const {
        uint32_t size = 0;
        if (!transfer(reinterpret_cast<char*>(&size), sizeof(size), false, deadline) || !size || size > kMaxFrame)
            return false;
        frame.resize(size);
        return transfer(frame.data(), size, false, deadline);
    }

    bool write(const std::string& frame, ULONGLONG deadline) const {
        if (frame.empty() || frame.size() > kMaxFrame) return false;
        auto size = static_cast<uint32_t>(frame.size());
        return transfer(reinterpret_cast<char*>(&size), sizeof(size), true, deadline) &&
               transfer(const_cast<char*>(frame.data()), size, true, deadline);
    }
};

inline bool call(const std::wstring& name, const std::string& request, std::string& response,
                 uint32_t timeout_ms, HANDLE* server = nullptr, DWORD expected_pid = 0) {
    response.clear();
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    HANDLE pipe;
    for (;;) {
        pipe = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OVERLAPPED, nullptr);
        if (pipe != INVALID_HANDLE_VALUE) break;
        if (GetLastError() != ERROR_PIPE_BUSY) return false;
        const auto now = GetTickCount64();
        if (now >= deadline) return false;
        WaitNamedPipeW(name.c_str(), static_cast<DWORD>((std::min)(deadline - now, 100ULL)));
    }
    Io io(pipe);
    ULONG pid = 0;
    if ((expected_pid || server) && (!GetNamedPipeServerProcessId(pipe, &pid) || !pid ||
                                    (expected_pid && expected_pid != pid))) return false;
    if (!io.write(request, deadline) || !io.read(response, deadline)) return false;
    if (server) {
        *server = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!*server) return false;
    }
    return true;
}

} // namespace fc::pipe
