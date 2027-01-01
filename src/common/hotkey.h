#pragma once

#include "common/settings.h"

#include <windows.h>

#include <string>

namespace rb {

class HotkeyManager {
public:
    HotkeyManager() = default;
    ~HotkeyManager() { unregister(); }

    // Registers the initial hotkey. On failure no registration remains active.
    bool register_initial(HWND hwnd, const HotkeyConfig& cfg, std::string* error = nullptr);

    // Registers the candidate under a second id first. Only after that succeeds is
    // the old registration released, so a failure never destroys a working hotkey.
    bool change(HWND hwnd, const HotkeyConfig& cfg, std::string* error = nullptr);

    void unregister();
    [[nodiscard]] bool active() const noexcept { return active_id_ != 0; }
    [[nodiscard]] HotkeyConfig current() const noexcept { return current_; }
    [[nodiscard]] bool handles(WPARAM id) const noexcept;
    [[nodiscard]] static UINT message_id() noexcept { return WM_APP + 0x51; }

private:
    bool register_with_id(HWND hwnd, int id, const HotkeyConfig& cfg, std::string* error);

    HWND hwnd_ = nullptr;
    int active_id_ = 0;
    HotkeyConfig current_{};
};

// Formats a Win32 registration failure for the UI.
std::string describe_hotkey_error(DWORD code);

} // namespace rb
