#pragma once

#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <system_error>

namespace rb {

struct WinError : std::system_error {
    explicit WinError(DWORD code, const std::string& what)
        : std::system_error(static_cast<int>(code), std::system_category(), what) {}
};

inline void throw_if_failed(HRESULT hr, const char* what) {
    if (FAILED(hr)) {
        throw WinError(static_cast<DWORD>(hr), what);
    }
}

inline void throw_last_error(const char* what) {
    throw WinError(GetLastError(), what);
}

// RAII wrapper for HANDLE-like Win32 resources.
class UniqueHandle {
public:
    UniqueHandle() = default;
    explicit UniqueHandle(HANDLE h) noexcept : h_(h) {}
    ~UniqueHandle() { reset(); }

    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;

    UniqueHandle(UniqueHandle&& other) noexcept : h_(other.release()) {}
    UniqueHandle& operator=(UniqueHandle&& other) noexcept {
        if (this != &other) reset(other.release());
        return *this;
    }

    [[nodiscard]] HANDLE get() const noexcept { return h_; }
    [[nodiscard]] bool valid() const noexcept { return h_ != nullptr && h_ != INVALID_HANDLE_VALUE; }
    explicit operator bool() const noexcept { return valid(); }

    HANDLE release() noexcept {
        HANDLE h = h_;
        h_ = nullptr;
        return h;
    }

    void reset(HANDLE h = nullptr) noexcept {
        if (h_ && h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
        h_ = h;
    }

private:
    HANDLE h_ = nullptr;
};

std::string to_utf8(const std::wstring& w);
std::wstring from_utf8(const std::string& s);
std::string to_utf8(const std::filesystem::path& p);
std::filesystem::path from_utf8_path(const std::string& s);

std::string hr_to_string(HRESULT hr);

// Monotonic, event-driven time helpers. All media timestamps use the 100 ns unit.
int64_t qpc_now() noexcept;
int64_t qpc_frequency() noexcept;
int64_t qpc_to_100ns(int64_t qpc, int64_t freq) noexcept;
int64_t qpc_from_100ns(int64_t time_100ns, int64_t freq) noexcept;

struct FrameTimeline {
    int64_t origin_qpc = 0;
    int64_t freq = 1;
    int fps = 60;

    int64_t frame_index_at(int64_t qpc) const noexcept;
    int64_t frame_qpc(int64_t index) const noexcept;
    int64_t timestamp_100ns(int64_t frame_index) const noexcept;
    int64_t frames_for_duration(int seconds) const noexcept { return static_cast<int64_t>(seconds) * fps; }
};

// Unwraps a 33-bit MPEG-TS timestamp into a monotonic 64-bit timeline.
int64_t unwrap_mpegts_pts(int64_t raw, int64_t previous_unwrapped) noexcept;

std::string now_local_filename_stamp();
std::string random_suffix(size_t length = 6);

} // namespace rb
