#include "common/settings.h"

#include "common/util.h"

#include <nlohmann/json.hpp>

#include <windows.h>
#include <shlobj.h>

#include <fstream>
#include <sstream>

namespace rb {

using nlohmann::json;

std::string quality_to_string(QualityMode m) { return m == QualityMode::Cqp ? "cqp" : "cbr"; }
std::string audio_layout_to_string(AudioLayout l) { return l == AudioLayout::Separate ? "separate" : "mix"; }

bool valid_hotkey(const HotkeyConfig& cfg, std::string* reason) {
    auto fail = [&](const char* r) {
        if (reason) *reason = r;
        return false;
    };
    constexpr std::uint32_t kAllowed = MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_WIN;
    if ((cfg.modifiers & ~kAllowed) != 0) return fail("Недопустимая маска модификаторов");
    if ((cfg.modifiers & (MOD_WIN | MOD_NOREPEAT)) != 0) return fail("Win и MOD_NOREPEAT задаются приложением, не пользователем");
    if (cfg.virtual_key == 0 || cfg.virtual_key > 0xFE) return fail("Некорректный virtual-key code");
    switch (cfg.virtual_key) {
        case VK_SHIFT: case VK_CONTROL: case VK_MENU: case VK_LWIN: case VK_RWIN:
        case VK_LSHIFT: case VK_RSHIFT: case VK_LCONTROL: case VK_RCONTROL:
        case VK_LMENU: case VK_RMENU: case VK_CAPITAL:
            return fail("Нужна отдельная основная клавиша, а не один модификатор");
        default: break;
    }
    if (cfg.virtual_key == VK_F12 || cfg.virtual_key == VK_SNAPSHOT) {
        return fail("Клавиша зарезервирована системой");
    }
    return true;
}

std::string hotkey_to_text(const HotkeyConfig& cfg) {
    std::string out;
    if (cfg.modifiers & MOD_CONTROL) out += "Ctrl+";
    if (cfg.modifiers & MOD_ALT) out += "Alt+";
    if (cfg.modifiers & MOD_SHIFT) out += "Shift+";

    if (cfg.virtual_key >= 'A' && cfg.virtual_key <= 'Z') {
        out.push_back(static_cast<char>(cfg.virtual_key));
        return out;
    }
    if (cfg.virtual_key >= '0' && cfg.virtual_key <= '9') {
        out.push_back(static_cast<char>(cfg.virtual_key));
        return out;
    }
    if (cfg.virtual_key >= VK_F1 && cfg.virtual_key <= VK_F24) {
        out += "F" + std::to_string(cfg.virtual_key - VK_F1 + 1);
        return out;
    }
    switch (cfg.virtual_key) {
        case VK_SPACE: out += "Space"; break;
        case VK_RETURN: out += "Enter"; break;
        case VK_TAB: out += "Tab"; break;
        case VK_ESCAPE: out += "Esc"; break;
        case VK_BACK: out += "Backspace"; break;
        case VK_INSERT: out += "Insert"; break;
        case VK_DELETE: out += "Delete"; break;
        case VK_HOME: out += "Home"; break;
        case VK_END: out += "End"; break;
        case VK_PRIOR: out += "PageUp"; break;
        case VK_NEXT: out += "PageDown"; break;
        case VK_LEFT: out += "Left"; break;
        case VK_RIGHT: out += "Right"; break;
        case VK_UP: out += "Up"; break;
        case VK_DOWN: out += "Down"; break;
        case VK_OEM_3: out += "`"; break;
        case VK_OEM_MINUS: out += "-"; break;
        case VK_OEM_PLUS: out += "="; break;
        case VK_OEM_4: out += "["; break;
        case VK_OEM_6: out += "]"; break;
        case VK_OEM_5: out += "\\"; break;
        case VK_OEM_1: out += ";"; break;
        case VK_OEM_7: out += "'"; break;
        case VK_OEM_COMMA: out += ","; break;
        case VK_OEM_PERIOD: out += "."; break;
        case VK_OEM_2: out += "/"; break;
        default: out += "VK_" + std::to_string(cfg.virtual_key); break;
    }
    return out;
}

bool validate_settings(const Settings& s, std::string* error) {
    auto fail = [&](const std::string& r) {
        if (error) *error = r;
        return false;
    };
    if (s.schema_version != kSettingsSchemaVersion) return fail("Неподдерживаемая schema_version");
    if (s.encoder != "auto" && s.encoder != "h264_nvenc" && s.encoder != "h264_amf" && s.encoder != "h264_qsv") {
        return fail("Неизвестный кодировщик");
    }
    if (!s.native_resolution) {
        if (s.width < 320 || s.height < 180 || s.width > 3840 || s.height > 2160 || (s.width & 1) || (s.height & 1)) {
            return fail("Недопустимое разрешение: 320x180..3840x2160, размеры должны быть чётными");
        }
    }
    if (s.fps != 30 && s.fps != 60) return fail("FPS должен быть 30 или 60");
    if (s.video_bitrate_mbps < 1 || s.video_bitrate_mbps > 200) return fail("Битрейт вне диапазона 1..200 Мбит/с");
    if (s.qp_i < 1 || s.qp_i > 51 || s.qp_p < 1 || s.qp_p > 51) return fail("QP вне диапазона 1..51");
    if (s.history_seconds < kMinHistorySeconds || s.history_seconds > kMaxHistorySeconds) {
        return fail("История должна быть в диапазоне 30..300 с");
    }
    if (s.save_seconds < 30 || s.save_seconds > s.history_seconds) {
        return fail("Длительность сохранения должна быть 30..история");
    }
    if (!valid_hotkey(s.hotkey, error)) return false;
    if (s.audio_layout == AudioLayout::Separate && s.mic_enabled && !s.system_audio_enabled) {
        // Still valid: mic-only separate layout is reduced to a single Microphone track.
    }
    if (s.mic_enabled && !s.mic_endpoint_id.empty() && s.mic_endpoint_id.size() > 512) return fail("Некорректный id микрофона");
    if (s.av_offset_ms < -2000 || s.av_offset_ms > 2000) return fail("Коррекция A/V offset вне диапазона ±2000 мс");
    if (s.temp_budget_bytes < 256ull * 1024 * 1024) return fail("Временный бюджет слишком мал");
    if (s.ring_budget_bytes < 128ull * 1024 * 1024 || s.ring_budget_bytes > s.temp_budget_bytes) {
        return fail("Бюджет кольца должен быть 128 MiB..общий временный бюджет");
    }
    if (!s.clip_folder.empty()) {
        std::error_code ec;
        if (!std::filesystem::is_directory(s.clip_folder, ec)) return fail("Папка клипов не существует");
        if (std::filesystem::exists(s.clip_folder / L"placeholder", ec)) {
            // placeholder to keep ec checked; no actual requirement on file names
        }
        wchar_t fs[MAX_PATH + 1]{};
        if (!GetVolumePathNameW(s.clip_folder.c_str(), fs, MAX_PATH)) return fail("Папка клипов недоступна");
        wchar_t fsName[MAX_PATH + 1]{};
        if (!GetVolumeInformationW(fs, nullptr, 0, nullptr, nullptr, nullptr, fsName, MAX_PATH)) return fail("Том недоступен");
        if (wcscmp(fsName, L"NTFS") != 0) return fail("Поддерживается только локальный NTFS");
        if (GetDriveTypeW(fs) == DRIVE_REMOTE) return fail("Сетевые папки не поддерживаются");
    }
    return true;
}

static json to_json(const Settings& s) {
    json j;
    j["schema_version"] = s.schema_version;
    j["clip_folder"] = to_utf8(s.clip_folder);
    j["encoder"] = s.encoder;
    j["width"] = s.width;
    j["height"] = s.height;
    j["native_resolution"] = s.native_resolution;
    j["fps"] = s.fps;
    j["quality"] = quality_to_string(s.quality);
    j["video_bitrate_mbps"] = s.video_bitrate_mbps;
    j["qp_i"] = s.qp_i;
    j["qp_p"] = s.qp_p;
    j["history_seconds"] = s.history_seconds;
    j["save_seconds"] = s.save_seconds;
    j["hotkey"] = {{"virtual_key", s.hotkey.virtual_key}, {"modifiers", s.hotkey.modifiers}};
    j["system_audio_enabled"] = s.system_audio_enabled;
    j["render_endpoint_id"] = to_utf8(s.render_endpoint_id);
    j["mic_enabled"] = s.mic_enabled;
    j["mic_endpoint_id"] = to_utf8(s.mic_endpoint_id);
    j["audio_layout"] = audio_layout_to_string(s.audio_layout);
    j["mic_gain_percent"] = s.mic_gain_percent;
    j["system_gain_percent"] = s.system_gain_percent;
    j["av_offset_ms"] = s.av_offset_ms;
    j["temp_budget_bytes"] = s.temp_budget_bytes;
    j["ring_budget_bytes"] = s.ring_budget_bytes;
    j["minimize_to_tray"] = s.minimize_to_tray;
    j["extra_excluded_exe"] = json::array();
    for (const auto& e : s.extra_excluded_exe) j["extra_excluded_exe"].push_back(to_utf8(e));
    return j;
}

static Settings from_json(const json& j) {
    Settings s;
    s.schema_version = j.value("schema_version", kSettingsSchemaVersion);
    s.clip_folder = from_utf8_path(j.value("clip_folder", std::string{}));
    s.encoder = j.value("encoder", std::string("auto"));
    s.width = j.value("width", 1920);
    s.height = j.value("height", 1080);
    s.native_resolution = j.value("native_resolution", false);
    s.fps = j.value("fps", 60);
    s.quality = j.value("quality", std::string("cbr")) == "cqp" ? QualityMode::Cqp : QualityMode::Cbr;
    s.video_bitrate_mbps = j.value("video_bitrate_mbps", 20);
    s.qp_i = j.value("qp_i", 20);
    s.qp_p = j.value("qp_p", 22);
    s.history_seconds = j.value("history_seconds", 300);
    s.save_seconds = j.value("save_seconds", 60);
    if (j.contains("hotkey") && j["hotkey"].is_object()) {
        s.hotkey.virtual_key = j["hotkey"].value("virtual_key", 0x78u);
        s.hotkey.modifiers = j["hotkey"].value("modifiers", 0u);
    }
    s.system_audio_enabled = j.value("system_audio_enabled", true);
    s.render_endpoint_id = from_utf8(j.value("render_endpoint_id", std::string{}));
    s.mic_enabled = j.value("mic_enabled", false);
    s.mic_endpoint_id = from_utf8(j.value("mic_endpoint_id", std::string{}));
    s.audio_layout = j.value("audio_layout", std::string("mix")) == "separate" ? AudioLayout::Separate : AudioLayout::Mix;
    s.mic_gain_percent = j.value("mic_gain_percent", 100);
    s.system_gain_percent = j.value("system_gain_percent", 100);
    s.av_offset_ms = j.value("av_offset_ms", 0);
    s.temp_budget_bytes = j.value("temp_budget_bytes", 4 * kGiB);
    s.ring_budget_bytes = j.value("ring_budget_bytes", 1 * kGiB);
    s.minimize_to_tray = j.value("minimize_to_tray", true);
    if (j.contains("extra_excluded_exe") && j["extra_excluded_exe"].is_array()) {
        for (const auto& e : j["extra_excluded_exe"]) s.extra_excluded_exe.push_back(from_utf8(e.get<std::string>()));
    }
    return s;
}

Settings load_settings(const std::filesystem::path& file) {
    try {
        std::ifstream in(file, std::ios::binary);
        if (!in) return Settings{};
        json j;
        in >> j;
        Settings s = from_json(j);
        std::string err;
        if (!validate_settings(s, &err)) return Settings{};
        return s;
    } catch (...) {
        return Settings{};
    }
}

bool save_settings_atomic(const Settings& s, const std::filesystem::path& file, std::string* error) {
    std::string err;
    if (!validate_settings(s, &err)) {
        if (error) *error = err;
        return false;
    }
    std::error_code ec;
    if (file.has_parent_path()) std::filesystem::create_directories(file.parent_path(), ec);
    const auto tmp = std::filesystem::path(file.wstring() + L".tmp-" + from_utf8(random_suffix(6)));
    try {
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out) throw std::runtime_error("cannot open temp settings file");
            out << to_json(s).dump(2) << '\n';
            out.flush();
            if (!out) throw std::runtime_error("cannot write temp settings file");
        }
        if (!MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            const DWORD e = GetLastError();
            DeleteFileW(tmp.c_str());
            if (error) *error = "Не удалось атомарно сохранить настройки (код " + std::to_string(e) + ")";
            return false;
        }
        return true;
    } catch (const std::exception& e) {
        DeleteFileW(tmp.c_str());
        if (error) *error = e.what();
        return false;
    }
}

std::filesystem::path default_config_dir() {
    wchar_t* base = nullptr;
    std::filesystem::path dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &base))) {
        dir = std::filesystem::path(base) / L"ReplayBuffer";
        CoTaskMemFree(base);
    } else {
        dir = std::filesystem::current_path() / L"ReplayBufferData";
    }
    return dir;
}

std::filesystem::path default_settings_file() { return default_config_dir() / L"settings.json"; }

static std::filesystem::path known_folder(REFKNOWNFOLDERID id) {
    wchar_t* base = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &base))) {
        std::filesystem::path p(base);
        CoTaskMemFree(base);
        return p;
    }
    return std::filesystem::current_path();
}

std::filesystem::path default_clips_dir() {
    return known_folder(FOLDERID_Videos) / L"ReplayBuffer";
}

} // namespace rb
