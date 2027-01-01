#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace rb {

constexpr int kSettingsSchemaVersion = 1;
constexpr int kMinHistorySeconds = 30;
constexpr int kMaxHistorySeconds = 300;
constexpr std::uint64_t kGiB = 1024ull * 1024ull * 1024ull;

enum class QualityMode { Cbr, Cqp };
enum class AudioLayout { Mix, Separate };

struct HotkeyConfig {
    std::uint32_t virtual_key = 0x78; // VK_F9
    std::uint32_t modifiers = 0;      // MOD_CONTROL | MOD_ALT | MOD_SHIFT
    bool operator==(const HotkeyConfig&) const = default;
};

struct Settings {
    int schema_version = kSettingsSchemaVersion;

    // Empty until the user explicitly picks a local clip directory.
    std::filesystem::path clip_folder;
    std::string encoder = "auto"; // auto | h264_nvenc | h264_amf | h264_qsv

    int width = 1920;
    int height = 1080;
    bool native_resolution = false;
    int fps = 60;

    QualityMode quality = QualityMode::Cbr;
    int video_bitrate_mbps = 20;
    int qp_i = 20;
    int qp_p = 22;

    int history_seconds = 300;
    int save_seconds = 60;

    HotkeyConfig hotkey{};

    bool system_audio_enabled = true;
    // Empty endpoint id means the default eConsole render endpoint.
    std::wstring render_endpoint_id;

    // Microphone is off by default and is enabled only by explicit user choice.
    bool mic_enabled = false;
    std::wstring mic_endpoint_id;

    AudioLayout audio_layout = AudioLayout::Mix;
    int mic_gain_percent = 100;
    int system_gain_percent = 100;
    int av_offset_ms = 0;

    std::uint64_t temp_budget_bytes = 4 * kGiB;
    std::uint64_t ring_budget_bytes = 1 * kGiB;

    bool minimize_to_tray = true;
    std::vector<std::wstring> extra_excluded_exe;

    int negotiated_width = 0;  // 0 = follow source
    int negotiated_height = 0;
};

bool valid_hotkey(const HotkeyConfig& cfg, std::string* reason = nullptr);
std::string hotkey_to_text(const HotkeyConfig& cfg);
std::string quality_to_string(QualityMode m);
std::string audio_layout_to_string(AudioLayout l);

bool validate_settings(const Settings& s, std::string* error = nullptr);

Settings load_settings(const std::filesystem::path& file);
bool save_settings_atomic(const Settings& s, const std::filesystem::path& file, std::string* error = nullptr);

std::filesystem::path default_config_dir();
std::filesystem::path default_settings_file();
std::filesystem::path default_clips_dir();

} // namespace rb
