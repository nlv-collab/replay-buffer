#include "common/util.h"

#include <bcrypt.h>
#include <combaseapi.h>
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <vector>

namespace rb {

std::string to_utf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(std::max(n, 0)), '\0');
    if (n > 0) {
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    }
    return s;
}

std::wstring from_utf8(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string to_utf8(const std::filesystem::path& p) { return to_utf8(p.wstring()); }
std::filesystem::path from_utf8_path(const std::string& s) { return std::filesystem::path(from_utf8(s)); }

std::string hr_to_string(HRESULT hr) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%08lX", static_cast<unsigned long>(hr));
    return buf;
}

int64_t qpc_now() noexcept {
    LARGE_INTEGER v{};
    QueryPerformanceCounter(&v);
    return v.QuadPart;
}

int64_t qpc_frequency() noexcept {
    static const int64_t f = [] {
        LARGE_INTEGER v{};
        QueryPerformanceFrequency(&v);
        return v.QuadPart;
    }();
    return f;
}

int64_t qpc_to_100ns(int64_t qpc, int64_t freq) noexcept {
    return static_cast<int64_t>((static_cast<__int128>(qpc) * static_cast<__int128>(10'000'000)) / freq);
}

int64_t qpc_from_100ns(int64_t time_100ns, int64_t freq) noexcept {
    return static_cast<int64_t>((static_cast<__int128>(time_100ns) * freq) / static_cast<__int128>(10'000'000));
}

int64_t FrameTimeline::frame_index_at(int64_t qpc) const noexcept {
    if (qpc <= origin_qpc) return 0;
    const __int128 elapsed = qpc - origin_qpc;
    const __int128 num = elapsed * fps;
    return static_cast<int64_t>(num / freq);
}

int64_t FrameTimeline::frame_qpc(int64_t index) const noexcept {
    const __int128 num = static_cast<__int128>(index) * freq;
    return origin_qpc + static_cast<int64_t>(num / fps);
}

int64_t FrameTimeline::timestamp_100ns(int64_t frame_index) const noexcept {
    return static_cast<int64_t>((static_cast<__int128>(frame_index) * static_cast<__int128>(10'000'000)) / fps);
}

int64_t unwrap_mpegts_pts(int64_t raw, int64_t previous_unwrapped) noexcept {
    constexpr int64_t kMod = int64_t{1} << 33;
    constexpr int64_t kHalf = kMod / 2;
    raw %= kMod;
    if (raw < 0) raw += kMod;
    if (previous_unwrapped < 0) return raw;
    int64_t base = previous_unwrapped - (previous_unwrapped % kMod);
    int64_t candidate = base + raw;
    while (candidate - previous_unwrapped > kHalf) candidate -= kMod;
    while (previous_unwrapped - candidate > kHalf) candidate += kMod;
    return candidate;
}

std::string now_local_filename_stamp() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02u_%02u-%02u-%02u", st.wYear, st.wMonth, st.wDay, st.wHour,
                  st.wMinute, st.wSecond);
    return buf;
}

std::string random_suffix(size_t length) {
    static constexpr char kAlphabet[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    std::vector<uint8_t> bytes(length);
    BCryptGenRandom(nullptr, bytes.data(), static_cast<ULONG>(bytes.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    std::string out;
    out.reserve(length);
    for (uint8_t b : bytes) out.push_back(kAlphabet[b % (sizeof(kAlphabet) - 1)]);
    return out;
}

} // namespace rb
