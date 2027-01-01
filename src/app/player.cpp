// Lazy FFmpeg player + trimmer (software decode, GDI presentation).
#include "app/player.h"

#include "common/util.h"
#include "media/ffmpeg_util.h"

#include <commctrl.h>
#include <shobjidl.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace rb;
namespace fs = std::filesystem;

std::wstring select_open_clip(HWND owner, const std::wstring& folder) {
    std::wstring result;
    IFileOpenDialog* dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return result;
    COMDLG_FILTERSPEC spec[] = {{L"Видео MP4", L"*.mp4"}};
    dlg->SetFileTypes(1, spec);
    if (!folder.empty()) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(SHCreateItemFromParsingName(folder.c_str(), nullptr, IID_PPV_ARGS(&item)))) {
            dlg->SetFolder(item);
            item->Release();
        }
    }
    if (SUCCEEDED(dlg->Show(owner))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dlg->GetResult(&item))) {
            PWSTR p = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) {
                result = p;
                CoTaskMemFree(p);
            }
            item->Release();
        }
    }
    dlg->Release();
    return result;
}

void open_player_window(HWND owner, const std::wstring& path) {
    std::wstring msg = L"Ленивый плеер и триммер не реализованы в этой сборке.\nГотовый клип можно открыть любым внешним плеером:\n" +
                       path;
    MessageBoxW(owner, msg.c_str(), L"Replay Buffer", MB_OK | MB_ICONINFORMATION);
}
