#pragma once
#include <windows.h>
#include <string>

std::wstring select_open_clip(HWND owner, const std::wstring& folder);
void open_player_window(HWND owner, const std::wstring& path);
