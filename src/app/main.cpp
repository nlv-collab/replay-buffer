// Replay.exe — supervisor and Win32 settings UI.
#include "app/player.h"
#include "common/detector.h"
#include "common/hotkey.h"
#include "common/ipc.h"
#include "common/manifest.h"
#include "common/process.h"
#include "common/quota.h"
#include "common/settings.h"
#include "common/util.h"
#include "media/wasapi_capture.h"

#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <shobjidl.h>
#include <shellapi.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <chrono>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace rb;
namespace fs = std::filesystem;

namespace {

constexpr UINT kMsgDetector = WM_APP + 1;
constexpr UINT kMsgCaptureEvent = WM_APP + 2;
constexpr UINT kMsgExportEvent = WM_APP + 3;
constexpr UINT kMsgTray = WM_APP + 4;
constexpr UINT_PTR kHotkeyDebounceTimer = 0x51A1;
constexpr UINT_PTR kIdStopTimeout = 101;
constexpr UINT_PTR kIdStartTimeout = 102;
constexpr UINT_PTR kIdExportTimeout = 103;

enum : int {
    IDC_CLIP_EDIT = 1000, IDC_BROWSE, IDC_RES_COMBO, IDC_FPS_COMBO, IDC_QUAL_COMBO, IDC_BITRATE_EDIT,
    IDC_QI_EDIT, IDC_QP_EDIT, IDC_HISTORY_COMBO, IDC_SAVE_COMBO, IDC_HOTKEY_STATIC, IDC_HOTKEY_CHANGE,
    IDC_HOTKEY_DEFAULT, IDC_SYS_CHECK, IDC_SYS_COMBO, IDC_MIC_CHECK, IDC_MIC_COMBO, IDC_LAYOUT_COMBO,
    IDC_APPLY_BTN, IDC_TRAY_BTN, IDC_FOLDER_BTN, IDC_STATUS_STATIC, IDC_REQ_STATIC, IDC_SAVE_NOW_BTN,
    IDC_EXPORT_NOW_BTN, IDC_PLAYER_BTN,
    IDM_TRAY_OPEN = 3000, IDM_TRAY_SAVE, IDM_TRAY_EXIT,
};

struct WorkerConn {
    JobObject job;
    WorkerProcess proc;
    PipeEnd pipe;
    std::thread reader;
    std::atomic<bool> reader_stop{false};
    bool is_export = false;
    HWND hwnd = nullptr;
    uint64_t export_request_id = 0;
};

struct PendingRequest {
    uint64_t id = 0;
    std::wstring final_path;
    std::wstring partial_path;
    std::wstring session_dir;
    int duration_s = 60;
    enum State { Snapshotting, Queued, Exporting } state = Snapshotting;
    bool has_manifest = false;
    SnapshotManifest manifest;
};

enum class CapState { Idle, Starting, Recording, Stopping };

struct App {
    HINSTANCE hinst = nullptr;
    HWND hwnd = nullptr;
    HWND status = nullptr;
    HWND req_static = nullptr;
    HWND hotkey_label = nullptr;
    HFONT font = nullptr;
    NOTIFYICONDATAW nid{};
    bool tray_added = false;

    fs::path settings_file;
    fs::path config_dir;
    Settings settings;
    SharedQuota quota;
    bool quota_ok = false;

    HotkeyManager hotkey;
    bool hotkey_ok = false;
    bool hotkey_capture = false;
    std::wstring hotkey_msg;

    ForegroundDetector detector;
    bool detector_installed = false;
    Candidate candidate;
    bool restart_after_stop = false;
    std::error_code dir_ec;

    CapState cap_state = CapState::Idle;
    std::unique_ptr<WorkerConn> cap;
    uint64_t session_id = 0;
    nlohmann::json session_cfg;
    std::wstring session_dir;
    std::wstring cap_error;
    std::wstring cap_info;
    std::wstring status_override;
    int64_t available_ms = 0;
    uint64_t total_frames = 0;

    std::unique_ptr<WorkerConn> exp;
    std::vector<PendingRequest> pending;
    uint64_t next_request_id = 0;
    std::wstring last_clip;
    std::wstring last_message;

    std::vector<AudioEndpointInfo> sys_devices;
    std::vector<AudioEndpointInfo> mic_devices;

};

App* g = nullptr;
FILE* g_log = nullptr;
void logf(const char*, ...) {}

std::wstring widen(const std::string& s) { return from_utf8(s); }
std::string narrow(const std::wstring& s) { return to_utf8(s); }

std::wstring exe_dir() {
    wchar_t buf[MAX_PATH * 4]{};
    GetModuleFileNameW(nullptr, buf, MAX_PATH * 4);
    return fs::path(buf).parent_path().wstring();
}

std::wstring worker_exe() { return (fs::path(exe_dir()) / L"ReplayWorker.exe").wstring(); }

// ---------- tray helpers ----------
void tray_update_tooltip(App* a, const std::wstring& tip) {
    if (!a->tray_added) return;
    a->nid.uFlags = NIF_TIP;
    wcsncpy_s(a->nid.szTip, tip.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &a->nid);
}

void tray_balloon(App* a, const std::wstring& title, const std::wstring& text) {
    if (!a->tray_added) return;
    NOTIFYICONDATAW n = a->nid;
    n.uFlags = NIF_INFO;
    n.dwInfoFlags = NIIF_INFO | NIIF_NOSOUND;
    wcsncpy_s(n.szInfoTitle, title.c_str(), _TRUNCATE);
    wcsncpy_s(n.szInfo, text.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &n);
}

// ---------- status ----------
std::wstring cap_state_text(App* a) {
    switch (a->cap_state) {
        case CapState::Idle: return L"Ожидание";
        case CapState::Starting: return L"Запуск записи…";
        case CapState::Recording: return L"Запись";
        case CapState::Stopping: return L"Остановка";
    }
    return L"";
}

void refresh_status(App* a) {
    std::wstring s;
    if (!a->status_override.empty()) {
        s = a->status_override + L"\n";
    } else if (a->cap_state == CapState::Recording) {
        wchar_t buf[256];
        swprintf(buf, 256, L"Запись: доступно %.1f с из %d с, кадров %llu", a->available_ms / 1000.0,
                 a->settings.history_seconds, static_cast<unsigned long long>(a->total_frames));
        s = buf;
    } else if (a->cap_state == CapState::Idle) {
        s = L"Ожидание подходящего полноэкранного приложения.";
    } else {
        s = cap_state_text(a);
    }
    if (!a->hotkey_ok) {
        s += L"\nГорячая клавиша недоступна — нажмите «Изменить» и назначьте другую.";
    }
    s += L"\n" + a->hotkey_msg;
    if (a->status && IsWindow(a->status)) SetWindowTextW(a->status, s.c_str());

    std::wstring r;
    for (auto& p : a->pending) {
        const wchar_t* st = p.state == PendingRequest::Snapshotting ? L"фиксация фрагмента…"
                             : p.state == PendingRequest::Queued ? L"зафиксирован, ожидает окончания игры"
                             : L"экспорт…";
        r += fs::path(p.final_path).filename().wstring() + L" — " + st + L"\n";
    }
    if (a->req_static) {
        if (r.empty()) r = L"Незавершённых заявок нет.";
        SetWindowTextW(a->req_static, r.c_str());
    }
    std::wstring tip = L"Replay Buffer — " + cap_state_text(a);
    if (a->cap_state == CapState::Recording) {
        wchar_t buf[64];
        swprintf(buf, 64, L" %.0f с", a->available_ms / 1000.0);
        tip += buf;
    }
    tray_update_tooltip(a, tip);
}

void set_status(App* a, const std::wstring& s, bool override = false) {
    if (override) a->status_override = s;
    refresh_status(a);
}

// ---------- snapshot temp files ----------
void release_request_files(PendingRequest& p, App* a) {
    if (p.has_manifest) {
        for (auto& f : p.manifest.files) {
            const fs::path path = from_utf8_path(f.first);
            DeleteFileW(path.c_str());
            if (a->quota_ok && f.second > 0) a->quota.release(f.second, QuotaClass::Snapshot);
        }
        p.has_manifest = false;
    }
    if (!p.session_dir.empty()) {
        std::error_code ec;
        fs::remove_all(fs::path(p.session_dir) / L"snap", ec);
        fs::remove(fs::path(p.session_dir), ec);
    }
}

void cleanup_session_dirs(App* a) {
    // Startup / exit cleanup of our own private session directories only.
    std::error_code ec;
    const fs::path root = a->config_dir / L"Sessions";
    if (!fs::is_directory(root, ec)) return;
    for (auto& ent : fs::directory_iterator(root, ec)) {
        if (ec) break;
        std::error_code e2;
        if (!fs::is_directory(ent.path(), e2) || ent.is_symlink(e2)) continue;
        if (ent.path().filename().wstring().rfind(L"s", 0) != 0) continue;
        for (auto& sub : fs::directory_iterator(ent.path(), e2)) {
            if (e2) break;
            if (sub.is_regular_file(e2) && !sub.is_symlink(e2)) DeleteFileW(sub.path().c_str());
        }
        for (auto& sub : fs::directory_iterator(ent.path(), e2)) {
            if (e2) break;
            if (sub.is_directory(e2) && !sub.is_symlink(e2) && sub.path().filename() == L"snap") {
                for (auto& f : fs::directory_iterator(sub.path(), e2)) {
                    if (f.is_regular_file(e2) && !f.is_symlink(e2)) DeleteFileW(f.path().c_str());
                }
                RemoveDirectoryW(sub.path().c_str());
            }
        }
        RemoveDirectoryW(ent.path().c_str());
    }
    fs::remove(root, ec);
}

// ---------- worker connections ----------
void start_reader(WorkerConn* c) {
    c->reader = std::thread([c]() {
        for (;;) {
            if (c->reader_stop.load()) break;
            IpcMessage msg;
            std::string e;
            if (c->pipe.receive(msg, 100, &e)) {
                auto* copy = new IpcMessage(std::move(msg));
                if (!PostMessageW(c->hwnd, c->is_export ? kMsgExportEvent : kMsgCaptureEvent, 0,
                                  reinterpret_cast<LPARAM>(copy))) {
                    delete copy;
                    break;
                }
            } else if (!e.empty() && e != "IPC timeout") {
                break;
            }
        }
    });
}

void cleanup_conn(App* a, std::unique_ptr<WorkerConn>& ptr, bool graceful) {
    if (!ptr) return;
    WorkerConn* c = ptr.get();
    if (c->is_export) a->exp.release();
    else a->cap.release();
    ptr.reset(c);
    if (graceful) {
        if (!wait_for_process(c->proc.process.get(), 1500)) {
            c->job.terminate();
            wait_for_process(c->proc.process.get(), 1500);
        }
    } else {
        c->job.terminate();
        wait_for_process(c->proc.process.get(), 2000);
    }
    c->reader_stop = true;
    if (c->reader.joinable()) c->reader.join();
    c->pipe.close();
    c->job.close();
    c->proc = WorkerProcess{};
    delete c;
}

WorkerConn* spawn_worker(App* a, bool is_export, const wchar_t* mode, std::string* error) {
    auto c = std::make_unique<WorkerConn>();
    c->is_export = is_export;
    c->hwnd = a->hwnd;
    const std::wstring nonce = from_utf8(random_suffix(10));
    const std::wstring pipe_name = make_pipe_name(GetCurrentProcessId(), narrow(nonce));
    if (!c->pipe.create_server(pipe_name, error)) return nullptr;
    if (!c->job.create(error)) return nullptr;
    const std::wstring cmd = L"\"" + worker_exe() + L"\" " + mode + L" --pipe \"" + pipe_name + L"\"";
    if (!spawn_worker_in_job(worker_exe(), cmd, c->job, {}, c->proc, error)) return nullptr;
    if (!c->pipe.accept(3000, error)) {
        c->job.terminate();
        wait_for_process(c->proc.process.get(), 1000);
        c->pipe.close();
        c->job.close();
        return nullptr;
    }
    if (is_export) a->exp = std::move(c);
    else a->cap = std::move(c);
    WorkerConn* raw = is_export ? a->exp.get() : a->cap.get();
    start_reader(raw);
    return raw;
}

// ---------- capture ----------
void stop_capture(App* a, bool restart) {
    if (a->cap_state == CapState::Idle || a->cap_state == CapState::Stopping) {
        if (restart) a->restart_after_stop = true;
        return;
    }
    a->restart_after_stop = restart;
    a->cap_state = CapState::Stopping;
    a->status_override.clear();
    if (a->cap) {
        IpcMessage m;
        m.type = "stop";
        m.session_id = a->session_id;
        a->cap->pipe.send(m, 500, nullptr);
    }
    SetTimer(a->hwnd, kIdStopTimeout, 3000, nullptr);
    refresh_status(a);
}

bool settings_ready(App* a, std::string* error) {
    if (a->settings.clip_folder.empty()) {
        if (error) *error = "Папка клипов не выбрана";
        return false;
    }
    return validate_settings(a->settings, error);
}

void start_capture(App* a, const Candidate& cand) {
    if (a->cap_state != CapState::Idle) return;
    std::string err;
    if (!settings_ready(a, &err)) {
        a->cap_error = widen(err);
        a->status_override = L"Запись не запущена: " + widen(err);
        refresh_status(a);
        return;
    }
    if (!a->quota_ok) {
        a->status_override = L"Общий учёт временных файлов недоступен";
        refresh_status(a);
        return;
    }
    const uint64_t sid = ++a->session_id;
    const std::wstring sname = L"s" + std::to_wstring(sid) + L"_" + from_utf8(random_suffix(6));
    const fs::path sdir = a->config_dir / L"Sessions" / sname;
    std::error_code ec;
    fs::create_directories(sdir / L"snap", ec);
    if (ec) {
        a->status_override = L"Не удалось создать каталог сессии";
        refresh_status(a);
        return;
    }
    a->session_dir = sdir.wstring();
    nlohmann::json cfg;
    cfg["session_id"] = sid;
    cfg["monitor_rect"] = {cand.monitor_rect.left, cand.monitor_rect.top, cand.monitor_rect.right, cand.monitor_rect.bottom};
    cfg["session_dir"] = to_utf8(sdir);
    cfg["encoder"] = a->settings.encoder;
    cfg["width"] = a->settings.width;
    cfg["height"] = a->settings.height;
    cfg["native_resolution"] = a->settings.native_resolution;
    cfg["allow_upscale"] = false;
    cfg["fps"] = a->settings.fps;
    cfg["cqp"] = a->settings.quality == QualityMode::Cqp;
    cfg["bitrate_kbps"] = a->settings.video_bitrate_mbps * 1000;
    cfg["qp_i"] = a->settings.qp_i;
    cfg["qp_p"] = a->settings.qp_p;
    cfg["history_seconds"] = a->settings.history_seconds;
    cfg["ring_budget_bytes"] = a->settings.ring_budget_bytes;
    cfg["system_audio_enabled"] = a->settings.system_audio_enabled;
    cfg["render_endpoint_id"] = to_utf8(a->settings.render_endpoint_id);
    cfg["mic_enabled"] = a->settings.mic_enabled;
    cfg["mic_endpoint_id"] = to_utf8(a->settings.mic_endpoint_id);
    cfg["audio_layout"] = a->settings.audio_layout == AudioLayout::Separate ? "separate" : "mix";
    cfg["system_gain_percent"] = a->settings.system_gain_percent;
    cfg["mic_gain_percent"] = a->settings.mic_gain_percent;
    a->session_cfg = cfg;
    a->available_ms = 0;
    a->total_frames = 0;
    a->cap_error.clear();
    a->cap_info.clear();
    a->status_override.clear();

    if (!spawn_worker(a, false, L"--capture", &err)) {
        a->cap_state = CapState::Idle;
        a->status_override = L"Не удалось запустить ReplayWorker: " + widen(err);
        refresh_status(a);
        return;
    }
    IpcMessage m;
    m.type = "start";
    m.session_id = sid;
    m.payload = cfg;
    if (!a->cap->pipe.send(m, 2000, &err)) {
        cleanup_conn(a, a->cap, false);
        a->cap_state = CapState::Idle;
        a->status_override = L"IPC: " + widen(err);
        refresh_status(a);
        return;
    }
    a->cap_state = CapState::Starting;
    SetTimer(a->hwnd, kIdStartTimeout, 15000, nullptr);
    refresh_status(a);
}

// ---------- export ----------
void finish_export(App* a, std::unique_ptr<PendingRequest> req, bool ok, const std::wstring& msg);

void start_export(App* a, PendingRequest& req) {
    std::string err;
    if (!spawn_worker(a, true, L"--export", &err)) {
        cleanup_conn(a, a->exp, false);
        auto* r = new PendingRequest(req);
        finish_export(a, std::unique_ptr<PendingRequest>(r), false, L"Не удалось запустить экспорт: " + widen(err));
        return;
    }
    a->exp->export_request_id = req.id;
    req.state = PendingRequest::Exporting;
    const auto& m = req.manifest;
    nlohmann::json p;
    p["partial_path"] = to_utf8(req.partial_path);
    p["final_path"] = to_utf8(req.final_path);
    p["max_bytes"] = a->quota.limit();
    p["fps"] = m.fps;
    p["width"] = m.width;
    p["height"] = m.height;
    p["cqp"] = a->session_cfg.value("cqp", false);
    p["bitrate_kbps"] = a->session_cfg.value("bitrate_kbps", 20000);
    p["qp_i"] = a->session_cfg.value("qp_i", 20);
    p["qp_p"] = a->session_cfg.value("qp_p", 22);
    p["encoder"] = a->session_cfg.value("encoder", std::string("auto"));
    nlohmann::json segs = nlohmann::json::array();
    for (auto& s : m.segments) segs.push_back({{"path", s.path}, {"base_pts_90k", s.base_pts_90k}});
    p["segments"] = segs;
    nlohmann::json tr = nlohmann::json::array();
    for (auto& t : m.tracks) tr.push_back({{"pid", t.pid}, {"name", t.name}, {"channels", t.channels}});
    p["tracks"] = tr;
    p["start_pts_90k"] = m.start_pts_90k;
    p["end_pts_90k"] = m.end_pts_90k;
    IpcMessage cmd;
    cmd.type = "export";
    cmd.request_id = req.id;
    cmd.session_id = req.manifest.session_id;
    cmd.payload = p;
    if (!a->exp->pipe.send(cmd, 3000, &err)) {
        cleanup_conn(a, a->exp, false);
        auto* r = new PendingRequest(req);
        finish_export(a, std::unique_ptr<PendingRequest>(r), false, L"IPC экспорта: " + widen(err));
        return;
    }
    SetTimer(a->hwnd, kIdExportTimeout, 15 * 60 * 1000, nullptr);
    a->status_override = L"Экспорт MP4…";
    refresh_status(a);
}

void maybe_start_export(App* a, bool force_now) {
    if (a->exp) return;
    if (!force_now && (a->cap_state == CapState::Recording || a->cap_state == CapState::Starting)) return;
    for (auto& p : a->pending) {
        if (p.state == PendingRequest::Queued && p.has_manifest) {
            start_export(a, p);
            return;
        }
    }
    if (a->cap_state == CapState::Idle) {
        a->status_override.clear();
        refresh_status(a);
    }
}

void finish_export(App* a, std::unique_ptr<PendingRequest> req, bool ok, const std::wstring& msg) {
    // Export worker finishes on its own; clean it up gracefully.
    cleanup_conn(a, a->exp, true);
    KillTimer(a->hwnd, kIdExportTimeout);
    release_request_files(*req, a);
    a->pending.erase(std::remove_if(a->pending.begin(), a->pending.end(),
                                    [&](const PendingRequest& p) { return p.id == req->id; }),
                     a->pending.end());
    if (ok) {
        a->last_clip = req->final_path;
        a->status_override = L"Сохранено: " + fs::path(req->final_path).filename().wstring();
        tray_balloon(a, L"Replay Buffer", L"Сохранено: " + fs::path(req->final_path).filename().wstring());
    } else {
        a->status_override = L"Ошибка экспорта: " + msg;
        tray_balloon(a, L"Replay Buffer — ошибка экспорта", msg);
    }
    refresh_status(a);
    maybe_start_export(a, false);
}

// ---------- snapshot requests ----------
void request_save(App* a) {
    if (a->cap_state != CapState::Recording) {
        a->last_message = L"Буфер не активен";
        tray_balloon(a, L"Replay Buffer", L"Буфер не активен");
        if (a->cap_state == CapState::Idle) a->status_override = L"Буфер не активен";
        refresh_status(a);
        return;
    }
    if (a->pending.size() >= 2) {
        tray_balloon(a, L"Replay Buffer", L"Очередь сохранения заполнена");
        refresh_status(a);
        return;
    }
    std::string err;
    if (!settings_ready(a, &err)) {
        tray_balloon(a, L"Replay Buffer", widen(err));
        return;
    }
    PendingRequest req;
    req.id = ++a->next_request_id;
    req.duration_s = a->settings.save_seconds;
    req.session_dir = a->session_dir;
    const std::string stamp = now_local_filename_stamp();
    for (int attempt = 0; attempt < 8; ++attempt) {
        const std::wstring name = L"Replay_" + widen(stamp) + L"_" + from_utf8(random_suffix(6)) + L".mp4";
        const fs::path fp = a->settings.clip_folder / name;
        if (!fs::exists(fp)) {
            req.final_path = fp.wstring();
            break;
        }
    }
    if (req.final_path.empty()) {
        tray_balloon(a, L"Replay Buffer", L"Не удалось выбрать уникальное имя файла");
        return;
    }
    req.partial_path = req.final_path + L".partial";
    req.state = PendingRequest::Snapshotting;
    IpcMessage cmd;
    cmd.type = "snapshot";
    cmd.request_id = req.id;
    cmd.session_id = a->session_id;
    cmd.payload = {
        {"duration_seconds", req.duration_s},
        {"qpc_100ns", qpc_to_100ns(qpc_now(), qpc_frequency())},
        {"snapshot_dir", to_utf8(fs::path(req.session_dir) / L"snap")},
        {"snapshot_files_prefix", "req_" + std::to_string(req.id)},
    };
    if (!a->cap || !a->cap->pipe.send(cmd, 1000, &err)) {
        tray_balloon(a, L"Replay Buffer", L"Захват уже завершается");
        return;
    }
    a->pending.push_back(std::move(req));
    a->last_message = L"Фрагмент зафиксирован, идёт snapshot…";
    refresh_status(a);
}

// ---------- capture events ----------
void on_capture_event(App* a, IpcMessage* mp) {
    std::unique_ptr<IpcMessage> m(mp);
    const std::string& t = m->type;
    auto& p = m->payload;
    if (t == "capture_started") {
        if (a->cap_state == CapState::Starting) a->cap_state = CapState::Recording;
        KillTimer(a->hwnd, kIdStartTimeout);
        wchar_t buf[256];
        swprintf(buf, 256, L"Запись запущена: %hs %hdx%hd %hdfps (%hs)", p.value("encoder", "").c_str(),
                 static_cast<int>(p.value("width", 0)), static_cast<int>(p.value("height", 0)),
                 static_cast<int>(p.value("fps", 0)), p.value("backend", "").c_str());
        a->cap_info = buf;
        a->status_override = a->cap_info;
        refresh_status(a);
    } else if (t == "capture_stats") {
        a->available_ms = p.value("available_ms", static_cast<int64_t>(0));
        a->total_frames = p.value("frames", static_cast<uint64_t>(0));
        if (!a->status_override.empty() && a->cap_state == CapState::Recording) a->status_override.clear();
        refresh_status(a);
    } else if (t == "capture_status") {
        a->last_message = widen(p.value("message", ""));
        if (a->status_override.empty()) refresh_status(a);
    } else if (t == "snapshot_done") {
        SnapshotManifest man;
        std::string err;
        if (!manifest_from_json(p, man, &err)) {
            tray_balloon(a, L"Replay Buffer", L"Некорректный манифест snapshot: " + widen(err));
            return;
        }
        for (auto& r : a->pending) {
            if (r.id == man.request_id) {
                r.manifest = man;
                r.has_manifest = true;
                r.state = PendingRequest::Queued;
                wchar_t buf[256];
                swprintf(buf, 256, L"Фрагмент зафиксирован (%.1f с), экспорт ожидает окончания игры",
                         man.available_ms / 1000.0);
                tray_balloon(a, L"Replay Buffer", buf);
                break;
            }
        }
        refresh_status(a);
        maybe_start_export(a, false);
    } else if (t == "snapshot_error") {
        const uint64_t rid = m->request_id;
        const std::wstring e = widen(p.value("error", ""));
        bool found = false;
        for (auto& r : a->pending) {
            if (r.id == rid) {
                found = true;
                release_request_files(r, a);
                break;
            }
        }
        a->pending.erase(std::remove_if(a->pending.begin(), a->pending.end(),
                                        [&](const PendingRequest& r) { return r.id == rid; }),
                         a->pending.end());
        if (!found) return;
        a->status_override = L"Сохранение не выполнено: " + e;
        tray_balloon(a, L"Replay Buffer", a->status_override);
        refresh_status(a);
    } else if (t == "capture_error") {
        a->cap_error = widen(p.value("error", ""));
        a->status_override = L"Ошибка захвата: " + a->cap_error;
    } else if (t == "capture_stopped") {
        KillTimer(a->hwnd, kIdStopTimeout);
        KillTimer(a->hwnd, kIdStartTimeout);
        cleanup_conn(a, a->cap, true);
        a->cap_state = CapState::Idle;
        if (!a->cap_error.empty()) {
            a->status_override = L"Ошибка захвата: " + a->cap_error;
            tray_balloon(a, L"Replay Buffer — захват остановлен", a->cap_error);
        } else if (!a->restart_after_stop) {
            a->status_override.clear();
        }
        // Late pending snapshot requests (still Snapshotting) cannot complete now.
        for (auto it = a->pending.begin(); it != a->pending.end();) {
            if (it->state == PendingRequest::Snapshotting) {
                a->status_override = L"Сохранение не выполнено: запись остановлена до фиксации фрагмента";
                release_request_files(*it, a);
                it = a->pending.erase(it);
            } else {
                ++it;
            }
        }
        const bool restart = a->restart_after_stop;
        a->restart_after_stop = false;
        refresh_status(a);
        maybe_start_export(a, false);
        if (restart) a->detector.on_event();
    }
}

// ---------- settings read/write ----------
std::wstring combo_text(HWND hwnd, int id) {
    wchar_t buf[512]{};
    GetWindowTextW(GetDlgItem(hwnd, id), buf, 512);
    return buf;
}

int combo_sel(HWND hwnd, int id) { return static_cast<int>(SendDlgItemMessageW(hwnd, id, CB_GETCURSEL, 0, 0)); }

void fill_combo(HWND combo, const std::vector<std::wstring>& items, int select) {
    SendMessageW(combo, CB_RESETCONTENT, 0, 0);
    for (auto& s : items) SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(s.c_str()));
    if (select >= 0 && select < static_cast<int>(items.size())) SendMessageW(combo, CB_SETCURSEL, select, 0);
}

void load_audio_devices(App* a) {
    a->sys_devices = enum_audio_endpoints(false);
    a->mic_devices = enum_audio_endpoints(true);
    std::vector<std::wstring> sys = {L"Default (система)"};
    for (auto& d : a->sys_devices) sys.push_back(d.name + (d.is_default ? L" (по умолчанию)" : L""));
    fill_combo(GetDlgItem(a->hwnd, IDC_SYS_COMBO), sys, 0);
    for (size_t i = 0; i < a->sys_devices.size(); ++i) {
        if (!a->settings.render_endpoint_id.empty() && a->sys_devices[i].id == a->settings.render_endpoint_id)
            SendDlgItemMessageW(a->hwnd, IDC_SYS_COMBO, CB_SETCURSEL, i + 1, 0);
    }
    std::vector<std::wstring> mic = {L"Выберите микрофон…"};
    for (auto& d : a->mic_devices) mic.push_back(d.name + (d.is_default ? L" (по умолчанию)" : L""));
    fill_combo(GetDlgItem(a->hwnd, IDC_MIC_COMBO), mic, 0);
    for (size_t i = 0; i < a->mic_devices.size(); ++i) {
        if (!a->settings.mic_endpoint_id.empty() && a->mic_devices[i].id == a->settings.mic_endpoint_id)
            SendDlgItemMessageW(a->hwnd, IDC_MIC_COMBO, CB_SETCURSEL, i + 1, 0);
    }
}

std::vector<int> history_presets(const Settings& s) {
    std::vector<int> v = {30, 60, 120, 180, 300};
    if (std::find(v.begin(), v.end(), s.history_seconds) == v.end()) v.push_back(s.history_seconds);
    std::sort(v.begin(), v.end());
    return v;
}

void fill_save_combo(App* a, int history, int select_value) {
    std::vector<int> v = {30, 60, 120, 180, 300};
    std::vector<std::wstring> items;
    int sel = -1;
    for (int x : v) {
        if (x > history) continue;
        items.push_back(std::to_wstring(x) + L" с");
        if (x == select_value) sel = static_cast<int>(items.size()) - 1;
    }
    if (sel < 0 && !items.empty()) sel = static_cast<int>(items.size()) - 1;
    fill_combo(GetDlgItem(a->hwnd, IDC_SAVE_COMBO), items, sel);
}

void load_settings_to_ui(App* a) {
    HWND h = a->hwnd;
    SetDlgItemTextW(h, IDC_CLIP_EDIT, a->settings.clip_folder.c_str());
    const Settings& s = a->settings;
    std::vector<std::wstring> res = {L"1280×720", L"1920×1080", L"2560×1440", L"Исходное разрешение"};
    int rsel = 1;
    if (s.native_resolution) rsel = 3;
    else if (s.width == 1280 && s.height == 720) rsel = 0;
    else if (s.width == 2560 && s.height == 1440) rsel = 2;
    fill_combo(GetDlgItem(h, IDC_RES_COMBO), res, rsel);
    fill_combo(GetDlgItem(h, IDC_FPS_COMBO), {L"60", L"30"}, s.fps == 30 ? 1 : 0);
    fill_combo(GetDlgItem(h, IDC_QUAL_COMBO), {L"CBR", L"CQP"}, s.quality == QualityMode::Cqp ? 1 : 0);
    SetDlgItemInt(h, IDC_BITRATE_EDIT, s.video_bitrate_mbps, FALSE);
    SetDlgItemInt(h, IDC_QI_EDIT, s.qp_i, FALSE);
    SetDlgItemInt(h, IDC_QP_EDIT, s.qp_p, FALSE);
    std::vector<std::wstring> hist;
    int hsel = 0;
    auto hp = history_presets(s);
    for (size_t i = 0; i < hp.size(); ++i) {
        hist.push_back(std::to_wstring(hp[i]) + L" с");
        if (hp[i] == s.history_seconds) hsel = static_cast<int>(i);
    }
    fill_combo(GetDlgItem(h, IDC_HISTORY_COMBO), hist, hsel);
    fill_save_combo(a, s.history_seconds, s.save_seconds);
    fill_combo(GetDlgItem(h, IDC_LAYOUT_COMBO), {L"Микс", L"Раздельные дорожки"}, s.audio_layout == AudioLayout::Separate ? 1 : 0);
    Button_SetCheck(GetDlgItem(h, IDC_SYS_CHECK), s.system_audio_enabled ? BST_CHECKED : BST_UNCHECKED);
    Button_SetCheck(GetDlgItem(h, IDC_MIC_CHECK), s.mic_enabled ? BST_CHECKED : BST_UNCHECKED);
    load_audio_devices(a);
    std::wstring hk = widen(hotkey_to_text(s.hotkey));
    if (a->hotkey_capture) hk = L"Нажмите клавишу или сочетание (Esc — отмена)…";
    else if (!a->hotkey_ok) hk += L" (недоступна)";
    SetDlgItemTextW(h, IDC_HOTKEY_STATIC, hk.c_str());
}

void apply_hotkey_label(App* a) {
    std::wstring hk = widen(hotkey_to_text(a->hotkey_ok ? a->hotkey.current() : a->settings.hotkey));
    if (a->hotkey_capture) hk = L"Нажмите клавишу или сочетание (Esc — отмена)…";
    else if (!a->hotkey_ok) hk += L" (недоступна)";
    SetDlgItemTextW(a->hwnd, IDC_HOTKEY_STATIC, hk.c_str());
}

std::wstring select_folder(HWND owner, const fs::path& initial) {
    std::wstring result;
    IFileDialog* dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return {};
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    if (!initial.empty()) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(SHCreateItemFromParsingName(initial.c_str(), nullptr, IID_PPV_ARGS(&item)))) {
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

bool write_probe(const fs::path& dir, std::wstring* err) {
    const fs::path p = dir / (L".replay_write_probe_" + from_utf8(random_suffix(8)) + L".tmp");
    HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        if (err) *err = L"Нет прав на запись в папку клипов";
        return false;
    }
    DWORD wr = 0;
    const char data[] = "replay-probe";
    bool ok = WriteFile(h, data, sizeof(data), &wr, nullptr) != 0;
    if (ok) {
        const fs::path renamed = dir / (L".replay_write_probe_" + from_utf8(random_suffix(8)) + L".ren");
        CloseHandle(h);
        h = INVALID_HANDLE_VALUE;
        if (MoveFileExW(p.c_str(), renamed.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            DeleteFileW(renamed.c_str());
        } else {
            ok = false;
            DeleteFileW(p.c_str());
        }
    }
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    if (!ok && err) *err = L"Папка клипов не прошла проверку запись/переименование/удаление";
    return ok;
}

bool profile_changed(const Settings& a, const Settings& b) {
    return a.encoder != b.encoder || a.width != b.width || a.height != b.height ||
           a.native_resolution != b.native_resolution || a.fps != b.fps || a.quality != b.quality ||
           a.video_bitrate_mbps != b.video_bitrate_mbps || a.qp_i != b.qp_i || a.qp_p != b.qp_p ||
           a.history_seconds != b.history_seconds || a.system_audio_enabled != b.system_audio_enabled ||
           a.render_endpoint_id != b.render_endpoint_id || a.mic_enabled != b.mic_enabled ||
           a.mic_endpoint_id != b.mic_endpoint_id || a.audio_layout != b.audio_layout ||
           a.system_gain_percent != b.system_gain_percent || a.mic_gain_percent != b.mic_gain_percent ||
           a.ring_budget_bytes != b.ring_budget_bytes;
}

void apply_settings(App* a) {
    HWND h = a->hwnd;
    Settings s = a->settings;
    s.clip_folder = fs::path(combo_text(h, IDC_CLIP_EDIT));
    switch (combo_sel(h, IDC_RES_COMBO)) {
        case 0: s.width = 1280; s.height = 720; s.native_resolution = false; break;
        case 2: s.width = 2560; s.height = 1440; s.native_resolution = false; break;
        case 3: s.native_resolution = true; break;
        default: s.width = 1920; s.height = 1080; s.native_resolution = false; break;
    }
    s.fps = combo_sel(h, IDC_FPS_COMBO) == 1 ? 30 : 60;
    s.quality = combo_sel(h, IDC_QUAL_COMBO) == 1 ? QualityMode::Cqp : QualityMode::Cbr;
    BOOL ok = FALSE;
    int v = static_cast<int>(GetDlgItemInt(h, IDC_BITRATE_EDIT, &ok, FALSE));
    if (ok) s.video_bitrate_mbps = v;
    v = static_cast<int>(GetDlgItemInt(h, IDC_QI_EDIT, &ok, FALSE));
    if (ok) s.qp_i = v;
    v = static_cast<int>(GetDlgItemInt(h, IDC_QP_EDIT, &ok, FALSE));
    if (ok) s.qp_p = v;
    auto hp = history_presets(a->settings);
    int hi = combo_sel(h, IDC_HISTORY_COMBO);
    if (hi >= 0 && hi < static_cast<int>(hp.size())) s.history_seconds = hp[hi];
    const int save_sel = combo_sel(h, IDC_SAVE_COMBO);
    std::vector<int> sv = {30, 60, 120, 180, 300};
    std::vector<int> allowed;
    for (int x : sv) if (x <= s.history_seconds) allowed.push_back(x);
    if (save_sel >= 0 && save_sel < static_cast<int>(allowed.size())) s.save_seconds = allowed[save_sel];
    else if (!allowed.empty()) s.save_seconds = allowed.back();
    s.audio_layout = combo_sel(h, IDC_LAYOUT_COMBO) == 1 ? AudioLayout::Separate : AudioLayout::Mix;
    s.system_audio_enabled = Button_GetCheck(GetDlgItem(h, IDC_SYS_CHECK)) == BST_CHECKED;
    s.mic_enabled = Button_GetCheck(GetDlgItem(h, IDC_MIC_CHECK)) == BST_CHECKED;
    // Selected audio endpoints (index 0 = default / none).
    {
        int si = combo_sel(h, IDC_SYS_COMBO);
        if (si > 0 && si <= static_cast<int>(a->sys_devices.size())) s.render_endpoint_id = a->sys_devices[si - 1].id;
        else if (si == 0) s.render_endpoint_id.clear();
        int mi = combo_sel(h, IDC_MIC_COMBO);
        if (mi > 0 && mi <= static_cast<int>(a->mic_devices.size())) s.mic_endpoint_id = a->mic_devices[mi - 1].id;
        else if (mi == 0) s.mic_endpoint_id.clear();
    }

    std::wstring werr;
    if (s.clip_folder.empty()) {
        MessageBoxW(h, L"Выберите папку для клипов.", L"Replay Buffer", MB_OK | MB_ICONWARNING);
        return;
    }
    std::error_code ec;
    if (!fs::is_directory(s.clip_folder, ec) && !fs::create_directories(s.clip_folder, ec)) {
        MessageBoxW(h, L"Не удалось открыть или создать папку клипов.", L"Replay Buffer", MB_OK | MB_ICONWARNING);
        return;
    }
    if (!write_probe(s.clip_folder, &werr)) {
        MessageBoxW(h, werr.c_str(), L"Replay Buffer", MB_OK | MB_ICONWARNING);
        return;
    }
    if (s.mic_enabled && s.mic_endpoint_id.empty() && a->mic_devices.empty()) {
        MessageBoxW(h, L"Микрофон не найден. Отключите микрофон или подключите устройство.", L"Replay Buffer",
                    MB_OK | MB_ICONWARNING);
        return;
    }
    if (s.mic_enabled && s.mic_endpoint_id.empty() && combo_sel(h, IDC_MIC_COMBO) == 0) {
        // Explicit choice required: do not silently record from an arbitrary device.
        int r = MessageBoxW(h, L"Микрофон включён, но конкретное устройство не выбрано. Записывать без микрофона?",
                            L"Replay Buffer", MB_YESNO | MB_ICONQUESTION);
        if (r == IDYES) s.mic_enabled = false;
        else return;
    }
    if (s.mic_enabled && s.audio_layout == AudioLayout::Separate && !s.system_audio_enabled) {
        // valid: single microphone track
    }
    // Clamp save duration to history before validation.
    if (s.save_seconds > s.history_seconds) s.save_seconds = s.history_seconds;
    std::string err;
    if (!validate_settings(s, &err)) {
        MessageBoxW(h, (L"Проверьте настройки: " + widen(err)).c_str(), L"Replay Buffer", MB_OK | MB_ICONWARNING);
        return;
    }
    const Settings old = a->settings;
    s.hotkey = a->hotkey_ok ? a->hotkey.current() : old.hotkey;
    a->settings = s;
    if (!save_settings_atomic(s, a->settings_file, &err)) {
        MessageBoxW(h, (L"Не удалось сохранить настройки: " + widen(err)).c_str(), L"Replay Buffer", MB_OK | MB_ICONERROR);
        return;
    }
    if (a->quota_ok) a->quota.set_limit(s.temp_budget_bytes);
    std::vector<std::wstring> extra = s.extra_excluded_exe;
    a->detector.set_extra_excluded(extra);
    const bool prof = profile_changed(old, s);
    a->status_override = L"Настройки сохранены.";
    if (prof && a->cap_state == CapState::Recording) {
        stop_capture(a, true);
        a->status_override = L"Настройки сохранены. Запись перезапускается с новым профилем…";
    } else if (prof && a->cap_state == CapState::Idle) {
        a->detector.on_event();
    }
    load_settings_to_ui(a);
    refresh_status(a);
}

// ---------- hotkey capture ----------
void begin_hotkey_capture(App* a) {
    a->hotkey_capture = true;
    a->hotkey_msg = L"Ввод нового назначения: нажмите клавишу или сочетание. Esc — отмена.";
    apply_hotkey_label(a);
    SetFocus(a->hwnd);
    refresh_status(a);
}

void end_hotkey_capture(App* a) { a->hotkey_capture = false; apply_hotkey_label(a); }

void handle_hotkey_key(App* a, WPARAM vk) {
    if (vk == VK_ESCAPE) {
        end_hotkey_capture(a);
        a->hotkey_msg = L"Переназначение отменено.";
        refresh_status(a);
        return;
    }
    if (vk == VK_CONTROL || vk == VK_MENU || vk == VK_SHIFT || vk == VK_LWIN || vk == VK_RWIN) return;
    HotkeyConfig cfg;
    cfg.virtual_key = static_cast<uint32_t>(vk);
    cfg.modifiers = 0;
    if (GetKeyState(VK_CONTROL) & 0x8000) cfg.modifiers |= MOD_CONTROL;
    if (GetKeyState(VK_MENU) & 0x8000) cfg.modifiers |= MOD_ALT;
    if (GetKeyState(VK_SHIFT) & 0x8000) cfg.modifiers |= MOD_SHIFT;
    std::string err;
    if (!valid_hotkey(cfg, &err)) {
        a->hotkey_msg = L"Недопустимое назначение: " + widen(err);
        refresh_status(a);
        return;
    }
    if (!a->hotkey.change(a->hwnd, cfg, &err)) {
        // Previous working registration stays active.
        a->hotkey_msg = L"Не удалось назначить " + widen(hotkey_to_text(cfg)) + L": " + widen(err) + L" Прежняя клавиша осталась активной.";
        refresh_status(a);
        refresh_status(a);
        return;
    }
    a->hotkey_ok = true;
    a->settings.hotkey = cfg;
    std::string serr;
    if (!save_settings_atomic(a->settings, a->settings_file, &serr)) {
        a->hotkey_msg = L"Клавиша изменена, но настройки не сохранены: " + widen(serr);
    } else {
        a->hotkey_msg = L"Горячая клавиша: " + widen(hotkey_to_text(cfg));
    }
    end_hotkey_capture(a);
    refresh_status(a);
}

void reset_hotkey_default(App* a) {
    HotkeyConfig cfg; // F9
    std::string err;
    if (!a->hotkey.change(a->hwnd, cfg, &err)) {
        a->hotkey_msg = L"Не удалось вернуть F9: " + widen(err) + L" Текущее назначение не изменено.";
        refresh_status(a);
        return;
    }
    a->hotkey_ok = true;
    a->settings.hotkey = cfg;
    std::string serr;
    save_settings_atomic(a->settings, a->settings_file, &serr);
    a->hotkey_msg = L"Горячая клавиша: F9";
    if (a->hotkey_capture) end_hotkey_capture(a);
    refresh_status(a);
}

// ---------- main window ----------
HWND make_ctl(App* a, const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id) {
    HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, x, y, w, h, a->hwnd,
                             reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), a->hinst, nullptr);
    if (c && a->font) SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(a->font), TRUE);
    return c;
}

void build_ui(App* a) {
    HWND h = a->hwnd;
    a->font = CreateFontW(-15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                          CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    const wchar_t* S = L"STATIC";
    const wchar_t* E = L"EDIT";
    const wchar_t* B = L"BUTTON";
    make_ctl(a, S, L"Папка клипов:", 0, 16, 22, 200, 20, -1);
    make_ctl(a, E, L"", WS_BORDER | ES_AUTOHSCROLL, 220, 18, 280, 24, IDC_CLIP_EDIT);
    make_ctl(a, B, L"Обзор…", BS_PUSHBUTTON, 510, 17, 100, 26, IDC_BROWSE);

    make_ctl(a, S, L"Разрешение:", 0, 16, 56, 200, 20, -1);
    make_ctl(a, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 220, 52, 240, 200, IDC_RES_COMBO);
    make_ctl(a, S, L"FPS:", 0, 16, 86, 200, 20, -1);
    make_ctl(a, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 220, 82, 90, 120, IDC_FPS_COMBO);
    make_ctl(a, S, L"Качество видео:", 0, 16, 116, 200, 20, -1);
    make_ctl(a, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 220, 112, 90, 120, IDC_QUAL_COMBO);
    make_ctl(a, S, L"Битрейт, Мбит/с:", 0, 16, 146, 200, 20, -1);
    make_ctl(a, E, L"", WS_BORDER | ES_NUMBER, 220, 142, 70, 24, IDC_BITRATE_EDIT);
    make_ctl(a, S, L"QP I / P:", 0, 310, 146, 80, 20, -1);
    make_ctl(a, E, L"", WS_BORDER | ES_NUMBER, 395, 142, 50, 24, IDC_QI_EDIT);
    make_ctl(a, E, L"", WS_BORDER | ES_NUMBER, 455, 142, 50, 24, IDC_QP_EDIT);

    make_ctl(a, S, L"История, с (30–300):", 0, 16, 176, 200, 20, -1);
    make_ctl(a, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 220, 172, 100, 200, IDC_HISTORY_COMBO);
    make_ctl(a, S, L"Сохранять последние, с:", 0, 340, 176, 170, 20, -1);
    make_ctl(a, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 510, 172, 100, 200, IDC_SAVE_COMBO);

    make_ctl(a, S, L"Горячая клавиша:", 0, 16, 218, 200, 20, -1);
    a->hotkey_label = make_ctl(a, S, L"F9", SS_CENTERIMAGE, 220, 214, 150, 26, IDC_HOTKEY_STATIC);
    make_ctl(a, B, L"Изменить", BS_PUSHBUTTON, 380, 213, 105, 27, IDC_HOTKEY_CHANGE);
    make_ctl(a, B, L"По умолчанию", BS_PUSHBUTTON, 495, 213, 115, 27, IDC_HOTKEY_DEFAULT);

    make_ctl(a, B, L"Системный звук (WASAPI loopback)", BS_AUTOCHECKBOX, 16, 256, 310, 22, IDC_SYS_CHECK);
    make_ctl(a, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 330, 253, 280, 240, IDC_SYS_COMBO);
    make_ctl(a, B, L"Микрофон (выкл. по умолчанию)", BS_AUTOCHECKBOX, 16, 286, 310, 22, IDC_MIC_CHECK);
    make_ctl(a, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 330, 283, 280, 240, IDC_MIC_COMBO);
    make_ctl(a, S, L"Дорожки:", 0, 16, 320, 200, 20, -1);
    make_ctl(a, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 220, 316, 220, 120, IDC_LAYOUT_COMBO);

    make_ctl(a, B, L"Сохранить настройки", BS_PUSHBUTTON, 220, 352, 180, 28, IDC_APPLY_BTN);
    make_ctl(a, B, L"Свернуть в трей", BS_PUSHBUTTON, 408, 352, 140, 28, IDC_TRAY_BTN);
    make_ctl(a, B, L"Папка клипов", BS_PUSHBUTTON, 16, 352, 120, 28, IDC_FOLDER_BTN);

    a->status = make_ctl(a, S, L"", WS_BORDER | SS_LEFT | SS_NOPREFIX, 16, 392, 594, 96, IDC_STATUS_STATIC);
    a->req_static = make_ctl(a, S, L"", WS_BORDER | SS_LEFT | SS_NOPREFIX, 16, 494, 594, 62, IDC_REQ_STATIC);

    make_ctl(a, B, L"Сохранить сейчас", BS_PUSHBUTTON, 16, 566, 170, 34, IDC_SAVE_NOW_BTN);
    make_ctl(a, B, L"Экспортировать сейчас", BS_PUSHBUTTON, 194, 566, 170, 34, IDC_EXPORT_NOW_BTN);
    make_ctl(a, B, L"Открыть последний клип", BS_PUSHBUTTON, 372, 566, 238, 34, IDC_PLAYER_BTN);
}

void do_exit(App* a) {
    if (a->pending.size() > 0) {
        std::wstring text = L"Незавершённых заявок сохранения: " + std::to_wstring(a->pending.size()) +
                            L".\nПри выходе они будут отменены, а временные данные удалены. Продолжить выход?";
        if (MessageBoxW(a->hwnd, text.c_str(), L"Replay Buffer", MB_OKCANCEL | MB_ICONWARNING) != IDOK) return;
    }
    if (a->cap_state != CapState::Idle) {
        a->cap_state = CapState::Stopping;
        if (a->cap) {
            IpcMessage m;
            m.type = "stop";
            a->cap->pipe.send(m, 500, nullptr);
        }
        KillTimer(a->hwnd, kIdStopTimeout);
        if (a->cap) {
            if (!wait_for_process(a->cap->proc.process.get(), 2000)) a->cap->job.terminate();
        }
    }
    DestroyWindow(a->hwnd);
}

void cleanup_all(App* a) {
    KillTimer(a->hwnd, kIdStopTimeout);
    KillTimer(a->hwnd, kIdStartTimeout);
    KillTimer(a->hwnd, kIdExportTimeout);
    cleanup_conn(a, a->cap, false);
    cleanup_conn(a, a->exp, false);
    for (auto& p : a->pending) release_request_files(p, a);
    a->pending.clear();
    cleanup_session_dirs(a);
}

void handle_tray_command(App* a, int cmd) {
    if (cmd == IDM_TRAY_OPEN) {
        ShowWindow(a->hwnd, SW_SHOW);
        ShowWindow(a->hwnd, SW_RESTORE);
        SetForegroundWindow(a->hwnd);
    } else if (cmd == IDM_TRAY_SAVE) {
        if (a->hotkey_capture) return;
        request_save(a);
    } else if (cmd == IDM_TRAY_EXIT) {
        // If the window is hidden, run exit confirmation and cleanup directly.
        if (IsWindowVisible(a->hwnd)) {
            do_exit(a);
        } else {
            ShowWindow(a->hwnd, SW_SHOW);
            do_exit(a);
        }
    }
}

LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    App* a = g;
    if (!a) return DefWindowProcW(hwnd, msg, wp, lp);
    switch (msg) {
        case WM_CREATE:
            a->hwnd = hwnd;
            return 0;
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            const int code = HIWORD(wp);
            if (id == IDC_BROWSE && code == BN_CLICKED) {
                std::wstring f = select_folder(hwnd, a->settings.clip_folder.empty() ? default_clips_dir() : a->settings.clip_folder);
                if (!f.empty()) {
                    SetDlgItemTextW(hwnd, IDC_CLIP_EDIT, f.c_str());
                    a->settings.clip_folder = fs::path(f);
                }
            } else if (id == IDC_HISTORY_COMBO && code == CBN_SELCHANGE) {
                auto hp = history_presets(a->settings);
                int i = combo_sel(hwnd, IDC_HISTORY_COMBO);
                int hist = (i >= 0 && i < static_cast<int>(hp.size())) ? hp[i] : a->settings.history_seconds;
                int cur = a->settings.save_seconds;
                const int si = combo_sel(hwnd, IDC_SAVE_COMBO);
                // best effort: keep current selection as duration value if possible
                (void)si;
                fill_save_combo(a, hist, cur);
            } else if (id == IDC_HOTKEY_CHANGE && code == BN_CLICKED) {
                begin_hotkey_capture(a);
            } else if (id == IDC_HOTKEY_DEFAULT && code == BN_CLICKED) {
                reset_hotkey_default(a);
            } else if (id == IDC_APPLY_BTN && code == BN_CLICKED) {
                apply_settings(a);
            } else if (id == IDC_TRAY_BTN && code == BN_CLICKED) {
                ShowWindow(hwnd, SW_HIDE);
            } else if (id == IDC_FOLDER_BTN && code == BN_CLICKED) {
                if (a->settings.clip_folder.empty()) {
                    MessageBoxW(hwnd, L"Папка клипов ещё не выбрана.", L"Replay Buffer", MB_OK | MB_ICONINFORMATION);
                } else {
                    ShellExecuteW(hwnd, L"open", a->settings.clip_folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                }
            } else if (id == IDC_SAVE_NOW_BTN && code == BN_CLICKED) {
                if (!a->hotkey_capture) request_save(a);
            } else if (id == IDC_EXPORT_NOW_BTN && code == BN_CLICKED) {
                if (a->pending.size() >= 2) {
                    tray_balloon(a, L"Replay Buffer", L"Очередь сохранения заполнена");
                } else {
                    a->status_override = L"Экспорт запущен во время игры (ограниченный приоритет).";
                    refresh_status(a);
                    maybe_start_export(a, true);
                }
            } else if (id == IDC_PLAYER_BTN && code == BN_CLICKED) {
                std::wstring path = a->last_clip;
                if (path.empty()) path = select_open_clip(hwnd, a->settings.clip_folder.wstring());
                if (!path.empty()) open_player_window(hwnd, path);
            } else if (id == IDM_TRAY_OPEN || id == IDM_TRAY_SAVE || id == IDM_TRAY_EXIT) {
                handle_tray_command(a, id);
            }
            return 0;
        }
        case WM_HOTKEY:
            if (a->hotkey.handles(wp)) {
                if (a->hotkey_capture) {
                    // Pressing the currently active hotkey selects it again.
                    end_hotkey_capture(a);
                    a->hotkey_msg = L"Назначение не изменено: " + widen(hotkey_to_text(a->hotkey.current()));
                    refresh_status(a);
                } else {
                    request_save(a);
                }
            }
            return 0;
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN: {
            if (a->hotkey_capture) {
                handle_hotkey_key(a, wp);
                return 0;
            }
            // Alt+F4 etc.: deliver the key to the default window procedure.
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
        case kMsgDetector:
            logf("msg detector");
            a->detector.on_event();
            return 0;
        case WM_TIMER:
            if (wp == kHotkeyDebounceTimer) {
                logf("timer debounce");
                KillTimer(hwnd, kHotkeyDebounceTimer);
                logf("calling on_event");
                a->detector.on_event();
                logf("calling evaluate");
                a->detector.evaluate();
                logf("evaluated");
                Candidate c = a->detector.last_candidate();
                a->candidate = c;
                logf("candidate valid=%d reason=%s exe=%hs", c.valid ? 1 : 0, c.reason.c_str(), c.exe_name.c_str());
                if (c.valid) {
                    if (a->cap_state == CapState::Idle) {
                        logf("track candidate");
                        a->detector.track_candidate_process(c, a->session_id + 1);
                        logf("start capture");
                        start_capture(a, c);
                        logf("start_capture returned state=%d", static_cast<int>(a->cap_state));
                    }
                } else {
                    if (a->cap_state == CapState::Recording || a->cap_state == CapState::Starting) {
                        stop_capture(a, false);
                    }
                }
            } else if (wp == kIdStopTimeout) {
                KillTimer(hwnd, kIdStopTimeout);
                if (a->cap) {
                    a->cap->job.terminate();
                    cleanup_conn(a, a->cap, false);
                }
                a->cap_state = CapState::Idle;
                if (a->status_override.find(L"Ошибка") == std::wstring::npos) {
                    a->status_override = a->cap_error.empty() ? L"" : L"Ошибка захвата: " + a->cap_error;
                }
                refresh_status(a);
                maybe_start_export(a, false);
                if (a->restart_after_stop) {
                    a->restart_after_stop = false;
                    a->detector.on_event();
                }
            } else if (wp == kIdStartTimeout) {
                KillTimer(hwnd, kIdStartTimeout);
                if (a->cap_state == CapState::Starting && a->cap) {
                    a->status_override = L"Захват не запустился за отведённое время";
                    stop_capture(a, false);
                }
            } else if (wp == kIdExportTimeout) {
                KillTimer(hwnd, kIdExportTimeout);
                if (a->exp) {
                    a->exp->job.terminate();
                    cleanup_conn(a, a->exp, false);
                    // finish current exporting request as failed
                    for (auto& p : a->pending) {
                        if (p.state == PendingRequest::Exporting) {
                            auto copy = std::make_unique<PendingRequest>(p);
                            finish_export(a, std::move(copy), false, L"Экспорт не завершился за отведённое время");
                            break;
                        }
                    }
                }
            }
            return 0;
        case kMsgCaptureEvent: {
            std::unique_ptr<IpcMessage> m(reinterpret_cast<IpcMessage*>(lp));
            on_capture_event(a, m.release());
            return 0;
        }
        case kMsgExportEvent: {
            std::unique_ptr<IpcMessage> m(reinterpret_cast<IpcMessage*>(lp));
            if (m->type == "export_done") {
                const uint64_t rid = m->request_id;
                if (a->exp && a->exp->export_request_id != rid) return 0;
                std::unique_ptr<PendingRequest> req;
                for (auto& p : a->pending) {
                    if (p.id == rid) {
                        req = std::make_unique<PendingRequest>(p);
                        break;
                    }
                }
                if (!req) {
                    cleanup_conn(a, a->exp, true);
                    return 0;
                }
                const bool ok = m->payload.value("ok", false);
                std::wstring err = widen(m->payload.value("error", ""));
                finish_export(a, std::move(req), ok, err);
            }
            return 0;
        }
        case kMsgTray:
            if (lp == WM_LBUTTONUP || lp == WM_LBUTTONDBLCLK) {
                ShowWindow(hwnd, SW_SHOW);
                ShowWindow(hwnd, SW_RESTORE);
                SetForegroundWindow(hwnd);
            } else if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) {
                HMENU menu = CreatePopupMenu();
                AppendMenuW(menu, MF_STRING, IDM_TRAY_OPEN, L"Открыть Replay Buffer");
                AppendMenuW(menu, MF_STRING, IDM_TRAY_SAVE, L"Сохранить сейчас");
                AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(menu, MF_STRING, IDM_TRAY_EXIT, L"Выход");
                POINT pt;
                GetCursorPos(&pt);
                SetForegroundWindow(hwnd);
                TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, hwnd, nullptr);
                DestroyMenu(menu);
            }
            return 0;
        case WM_ACTIVATEAPP:
            if (wp) {
                // Our own window became active: never keep capturing behind the UI.
                if (a->cap_state == CapState::Recording || a->cap_state == CapState::Starting) stop_capture(a, false);
            }
            return 0;
        case WM_CLOSE:
            do_exit(a);
            return 0;
        case WM_DESTROY:
            cleanup_all(a);
            a->detector.uninstall();
            a->hotkey.unregister();
            if (a->tray_added) {
                Shell_NotifyIconW(NIM_DELETE, &a->nid);
                a->tray_added = false;
            }
            if (a->font) DeleteObject(a->font);
            if (a->quota_ok) a->quota.close();
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void create_tray(App* a) {
    a->nid = {};
    a->nid.cbSize = sizeof(a->nid);
    a->nid.hWnd = a->hwnd;
    a->nid.uID = 1;
    a->nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    a->nid.uCallbackMessage = kMsgTray;
    a->nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wcsncpy_s(a->nid.szTip, L"Replay Buffer", _TRUNCATE);
    a->tray_added = Shell_NotifyIconW(NIM_ADD, &a->nid) != FALSE;
}

} // namespace

int WINAPI wWinMain(HINSTANCE hinst, HINSTANCE, PWSTR, int show) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES | ICC_BAR_CLASSES};
    InitCommonControlsEx(&icc);

    static App app;
    g = &app;
    g_log = nullptr;
    app.hinst = hinst;
    SingleInstance instance(L"Local\\ReplayBuffer.Supervisor.v1");
    if (!instance.acquired()) {
        MessageBoxW(nullptr, L"Replay Buffer уже запущен.", L"Replay Buffer", MB_OK | MB_ICONINFORMATION);
        return 0;
    }
    app.settings_file = default_settings_file();
    app.config_dir = app.settings_file.parent_path();
    std::error_code ec;
    fs::create_directories(app.config_dir, ec);
    try {
        app.settings = load_settings(app.settings_file);
    } catch (const std::exception&) {
        app.settings = Settings{};
    }
    std::string err;
    app.quota_ok = app.quota.open(true, app.settings.temp_budget_bytes, &err);
    cleanup_session_dirs(&app);

    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = hinst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"ReplayBufferSettingsWindow";
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    RegisterClassExW(&wc);
    app.hwnd = CreateWindowExW(0, wc.lpszClassName, L"Replay Buffer — настройки", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
                               140, 80, 642, 680, nullptr, nullptr, hinst, nullptr);
    if (!app.hwnd) return 1;
    SendMessageW(app.hwnd, WM_CREATE, 0, 0);
    build_ui(&app);
    load_settings_to_ui(&app);
    create_tray(&app);

    app.detector.set_own_pid(GetCurrentProcessId());
    app.detector.set_own_hwnd(app.hwnd);
    app.detector.set_extra_excluded(app.settings.extra_excluded_exe);
    app.detector_installed = app.detector.install(app.hwnd, kMsgDetector);

    std::string hkerr;
    app.hotkey_ok = app.hotkey.register_initial(app.hwnd, app.settings.hotkey, &hkerr);
    if (app.hotkey_ok) app.hotkey_msg = L"Горячая клавиша: " + widen(hotkey_to_text(app.settings.hotkey));
    else app.hotkey_msg = L"Горячая клавиша недоступна: " + widen(hkerr) + L" Нажмите «Изменить» и назначьте другую.";

    bool needs_setup = false;
    if (!settings_ready(&app, &err)) {
        needs_setup = true;
        app.status_override = L"Настройте приложение: " + widen(err) + L" Автоматическая запись не включена.";
    }
    app.detector.on_event();
    refresh_status(&app);

    ShowWindow(app.hwnd, needs_setup ? (show ? show : SW_SHOWNORMAL) : SW_SHOW);
    UpdateWindow(app.hwnd);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    CoUninitialize();
    return 0;
}
