#include "common/hotkey.h"

namespace rb {

std::string describe_hotkey_error(DWORD code) {
    switch (code) {
        case 1409: // ERROR_HOTKEY_ALREADY_REGISTERED
            return "Это сочетание уже зарегистрировано другим приложением или Windows. Выберите другое назначение.";
        case ERROR_INVALID_PARAMETER:
            return "Windows не поддерживает это сочетание. Выберите другую основную клавишу или модификаторы.";
        case ERROR_ACCESS_DENIED:
            return "Нет доступа к регистрации этой клавиши. Возможно, она зарезервирована системой.";
        default:
            return "Не удалось зарегистрировать горячую клавишу (код " + std::to_string(code) + ").";
    }
}

bool HotkeyManager::register_with_id(HWND hwnd, int id, const HotkeyConfig& cfg, std::string* error) {
    std::string reason;
    if (!valid_hotkey(cfg, &reason)) {
        if (error) *error = reason;
        return false;
    }
    if (!RegisterHotKey(hwnd, id, cfg.modifiers | MOD_NOREPEAT, cfg.virtual_key)) {
        if (error) *error = describe_hotkey_error(GetLastError());
        return false;
    }
    return true;
}

bool HotkeyManager::register_initial(HWND hwnd, const HotkeyConfig& cfg, std::string* error) {
    unregister();
    hwnd_ = hwnd;
    if (!register_with_id(hwnd, 1, cfg, error)) return false;
    active_id_ = 1;
    current_ = cfg;
    return true;
}

bool HotkeyManager::change(HWND hwnd, const HotkeyConfig& cfg, std::string* error) {
    if (!hwnd) {
        if (error) *error = "Окно-владелец не создано";
        return false;
    }
    if (active_id_ != 0 && current_ == cfg) return true;
    const int candidate_id = active_id_ == 1 ? 2 : 1;
    if (!register_with_id(hwnd, candidate_id, cfg, error)) return false;

    // Candidate works. Release only the old registration, never the new one.
    if (active_id_ != 0) UnregisterHotKey(hwnd_, active_id_);
    hwnd_ = hwnd;
    active_id_ = candidate_id;
    current_ = cfg;
    return true;
}

void HotkeyManager::unregister() {
    if (active_id_ != 0 && hwnd_) UnregisterHotKey(hwnd_, active_id_);
    active_id_ = 0;
}

bool HotkeyManager::handles(WPARAM id) const noexcept {
    return active_id_ != 0 && id == static_cast<WPARAM>(active_id_);
}

} // namespace rb
