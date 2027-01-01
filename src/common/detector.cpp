#include "common/detector.h"

#include "common/util.h"

#include <dwmapi.h>
#include <psapi.h>
#include <wtsapi32.h>

#include <algorithm>
#include <array>
#include <cwctype>
#include <unordered_set>

namespace rb {

namespace {

// One detector per GUI process. The out-of-context WinEvent callback runs on
// the installing thread's message loop, so it only filters and posts.
ForegroundDetector* g_detector = nullptr;

struct ProcessWaitCtx {
    ForegroundDetector* self;
    std::uint64_t gen;
};

constexpr UINT_PTR kDebounceTimer = 0x51A1;
constexpr UINT kDebounceMs = 300;

std::wstring lower(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return s;
}

bool is_shell_class(const std::wstring& cls) {
    static const std::unordered_set<std::wstring> names = {
        L"progman", L"workerw", L"shell_traywnd", L"shell_secondarytraywnd", L"foregroundstaging",
        L"multitaskingviewframe", L"xamlexplorerhostislandwindow", L"tasklistthumbbarwindow",
        L"windows.ui.core.corewindow", L"lockapp.exe", L"applicationmanager_immersivewindow"};
    return names.contains(lower(cls));
}

std::wstring class_name_of(HWND hwnd) {
    wchar_t buf[256]{};
    const int n = GetClassNameW(hwnd, buf, 255);
    return n > 0 ? std::wstring(buf, static_cast<size_t>(n)) : std::wstring{};
}

std::wstring window_text_of(HWND hwnd) {
    wchar_t buf[512]{};
    const int n = GetWindowTextW(hwnd, buf, 511);
    return n > 0 ? std::wstring(buf, static_cast<size_t>(n)) : std::wstring{};
}

std::int64_t rect_area(const RECT& r) {
    const auto w = static_cast<std::int64_t>(r.right) - r.left;
    const auto h = static_cast<std::int64_t>(r.bottom) - r.top;
    return w > 0 && h > 0 ? w * h : 0;
}

bool close_to_monitor(const RECT& r, const RECT& m, int tolerance = 2) {
    return std::abs(r.left - m.left) <= tolerance && std::abs(r.top - m.top) <= tolerance &&
           std::abs(r.right - m.right) <= tolerance && std::abs(r.bottom - m.bottom) <= tolerance;
}

} // namespace

std::vector<std::wstring> ForegroundDetector::default_excluded_exe() {
    return {
        L"explorer.exe", L"dwm.exe", L"SearchHost.exe", L"StartMenuExperienceHost.exe",
        L"ShellExperienceHost.exe", L"LockApp.exe", L"Taskmgr.exe", L"ApplicationFrameHost.exe",
        L"SearchApp.exe", L"TextInputHost.exe", L"SystemSettings.exe", L"SecurityHealthSystray.exe",
        L"msedge.exe", L"chrome.exe", L"firefox.exe", L"opera.exe", L"brave.exe", L"vivaldi.exe", L"zen.exe",
        L"iexplore.exe", L"webviewhost.exe", L"wmplayer.exe", L"Music.UI.exe", L"Video.UI.exe", L"vlc.exe",
        L"mpv.exe", L"mpc-hc64.exe", L"mpc-be64.exe", L"PotPlayerMini64.exe", L"PotPlayerMini.exe",
        L"MediaPlayer.exe", L"Microsoft.Media.Player.exe", L"Replay.exe", L"ReplayWorker.exe"};
}

bool ForegroundDetector::install(HWND notify_window, UINT notify_message) {
    uninstall();
    notify_window_ = notify_window;
    notify_message_ = notify_message;
    g_detector = this;

    const DWORD flags = WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS;
    auto add = [&](DWORD lo, DWORD hi) {
        HWINEVENTHOOK h = SetWinEventHook(lo, hi, nullptr, &ForegroundDetector::win_event_proc, 0, 0, flags);
        if (h) hooks_.push_back(h);
    };
    add(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND);
    add(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND);
    add(EVENT_OBJECT_SHOW, EVENT_OBJECT_HIDE);
    add(EVENT_OBJECT_DESTROY, EVENT_OBJECT_DESTROY);
    add(EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE);
    add(EVENT_OBJECT_STATECHANGE, EVENT_OBJECT_STATECHANGE);
    if (hooks_.empty()) return false;

    // Catch a game that was already open before our hooks were installed.
    if (GetForegroundWindow()) schedule_evaluation();
    return true;
}

void ForegroundDetector::uninstall() {
    for (HWINEVENTHOOK h : hooks_) UnhookWinEvent(h);
    hooks_.clear();
    clear_process_wait();
    if (g_detector == this) g_detector = nullptr;
    if (notify_window_ && timer_armed_) KillTimer(notify_window_, kDebounceTimer);
    timer_armed_ = false;
    notify_window_ = nullptr;
}

void ForegroundDetector::set_extra_excluded(std::vector<std::wstring> names) {
    extra_excluded_ = std::move(names);
}

void CALLBACK ForegroundDetector::win_event_proc(HWINEVENTHOOK, DWORD event, HWND, LONG id_object, LONG id_child,
                                                  DWORD, DWORD) {
    ForegroundDetector* self = g_detector;
    if (!self || !self->notify_window_) return;
    // Object events for child controls, scrollbars, tooltips and cursor are irrelevant.
    if (event != EVENT_SYSTEM_FOREGROUND && event != EVENT_SYSTEM_MINIMIZESTART &&
        event != EVENT_SYSTEM_MINIMIZEEND) {
        if (id_object != OBJID_WINDOW || id_child != CHILDID_SELF) return;
    }
    PostMessageW(self->notify_window_, self->notify_message_, 0, 0);
}

void ForegroundDetector::on_event() {
    if (!notify_window_) return;
    if (process_exit_pending_.exchange(false)) clear_process_wait();
    schedule_evaluation();
}

void ForegroundDetector::schedule_evaluation() {
    if (!notify_window_) return;
    // One-shot debounce: repeated events extend the timer instead of queueing checks.
    KillTimer(notify_window_, kDebounceTimer);
    if (SetTimer(notify_window_, kDebounceTimer, kDebounceMs, nullptr) != 0) timer_armed_ = true;
}

Candidate ForegroundDetector::evaluate() {
    last_ = evaluate_impl();
    return last_;
}

Candidate ForegroundDetector::evaluate_impl() {
    Candidate c;
    HWND fg = GetForegroundWindow();
    if (!fg) {
        c.reason = "Нет foreground-окна";
        return c;
    }
    HWND root = GetAncestor(fg, GA_ROOT);
    if (!root) root = fg;
    c.hwnd = root;

    if (!IsWindow(root) || !IsWindowVisible(root) || IsIconic(root)) {
        c.reason = "Окно не видно или свёрнуто";
        return c;
    }
    const BOOL cloaked = [&] {
        DWORD v = 0;
        return SUCCEEDED(DwmGetWindowAttribute(root, DWMWA_CLOAKED, &v, sizeof(v))) && v != 0;
    }();
    if (cloaked) {
        c.reason = "Окно cloaked (другой рабочий стол/сеанс)";
        return c;
    }
    if (root == own_hwnd_) {
        c.reason = "Собственное окно";
        return c;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(root, &pid);
    if (pid == 0 || pid == own_pid_) {
        c.reason = "Собственный процесс";
        return c;
    }
    c.pid = pid;

    DWORD session = 0;
    DWORD my_session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &my_session);
    if (!ProcessIdToSessionId(pid, &session) || session != my_session) {
        c.reason = "Процесс вне текущего интерактивного сеанса";
        return c;
    }

    UniqueHandle ph(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!ph.valid()) {
        c.reason = "Не удалось открыть process handle (не требуется elevation)";
        return c;
    }
    wchar_t image[MAX_PATH * 4]{};
    DWORD image_len = static_cast<DWORD>(std::size(image));
    if (!QueryFullProcessImageNameW(ph.get(), 0, image, &image_len)) {
        c.reason = "Путь процесса недоступен; консервативно не определён";
        return c;
    }
    c.exe_path = std::wstring(image, image_len);
    c.exe_name = std::filesystem::path(c.exe_path).filename().wstring();
    FILETIME ct{}, et{}, kt{}, ut{};
    GetProcessTimes(ph.get(), &ct, &et, &kt, &ut);
    c.creation_time = ct;

    const std::wstring exe_lower = lower(c.exe_name);
    static const std::vector<std::wstring> defaults = default_excluded_exe();
    for (const auto& e : defaults) {
        if (lower(e) == exe_lower) {
            c.reason = "Процесс в локальном списке исключений: " + to_utf8(c.exe_name);
            return c;
        }
    }
    for (const auto& e : extra_excluded_) {
        if (lower(e) == exe_lower) {
            c.reason = "Процесс в пользовательском списке исключений: " + to_utf8(c.exe_name);
            return c;
        }
    }
    const std::wstring cls = class_name_of(root);
    if (is_shell_class(cls)) {
        c.reason = "Системное shell-окно: " + to_utf8(cls);
        return c;
    }

    // Geometry is evaluated in physical pixels. The manifest sets PerMonitorV2.
    c.monitor = MonitorFromWindow(root, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!c.monitor || !GetMonitorInfoW(c.monitor, &mi)) {
        c.reason = "Не удалось получить параметры монитора";
        return c;
    }
    c.monitor_rect = mi.rcMonitor;

    RECT client{};
    if (!GetClientRect(root, &client)) {
        c.reason = "GetClientRect failed";
        return c;
    }
    POINT tl{client.left, client.top};
    POINT br{client.right, client.bottom};
    ClientToScreen(root, &tl);
    ClientToScreen(root, &br);
    RECT client_screen{tl.x, tl.y, br.x, br.y};
    c.client_rect = client_screen;

    RECT frame = client_screen;
    RECT dwm{};
    if (SUCCEEDED(DwmGetWindowAttribute(root, DWMWA_EXTENDED_FRAME_BOUNDS, &dwm, sizeof(dwm)))) {
        frame = dwm;
    }
    c.frame_rect = frame;

    const LONG mw = c.monitor_rect.right - c.monitor_rect.left;
    const LONG mh = c.monitor_rect.bottom - c.monitor_rect.top;
    const LONG cw = client_screen.right - client_screen.left;
    const LONG ch = client_screen.bottom - client_screen.top;
    if (cw > mw + 4 || ch > mh + 4 || cw <= 0 || ch <= 0) {
        c.reason = "Окно пересекает несколько мониторов или имеет некорректную геометрию";
        return c;
    }
    const bool client_full = close_to_monitor(client_screen, c.monitor_rect);
    const bool frame_full = close_to_monitor(frame, c.monitor_rect);
    if (!client_full) {
        c.reason = "Client area не совпадает с границами монитора (допуск 2 px)";
        return c;
    }
    (void)frame_full;

    const LONG_PTR style = GetWindowLongPtrW(root, GWL_STYLE);
    const LONG_PTR exstyle = GetWindowLongPtrW(root, GWL_EXSTYLE);
    if (exstyle & WS_EX_TOOLWINDOW) {
        c.reason = "WS_EX_TOOLWINDOW";
        return c;
    }
    if ((style & WS_CAPTION) && (style & WS_THICKFRAME)) {
        c.reason = "Обычное окно с рамкой (включая maximized)";
        return c;
    }
    // A popup without caption/frame increases confidence, but is not mandatory.

    c.valid = true;
    c.reason = "Кандидат fullscreen/borderless";
    return c;
}

void ForegroundDetector::track_candidate_process(const Candidate& c, std::uint64_t generation) {
    if (tracked_generation_ == generation && tracked_process_ != nullptr) return;
    clear_process_wait();
    if (!c.valid) return;
    HANDLE proc = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, c.pid);
    if (!proc) return;
    FILETIME ct{}, et{}, kt{}, ut{};
    if (!GetProcessTimes(proc, &ct, &et, &kt, &ut) || CompareFileTime(&ct, &c.creation_time) != 0) {
        // PID was reused between evaluation and open; refuse to track it.
        CloseHandle(proc);
        return;
    }
    tracked_process_ = proc;
    tracked_generation_ = generation;
    auto* ctx = new ProcessWaitCtx{this, generation};
    if (!RegisterWaitForSingleObject(&wait_handle_, proc, &ForegroundDetector::process_wait_proc, ctx, INFINITE,
                                     WT_EXECUTEONLYONCE)) {
        delete ctx;
        wait_handle_ = nullptr;
        CloseHandle(proc);
        tracked_process_ = nullptr;
        tracked_generation_ = 0;
    }
}

void ForegroundDetector::clear_process_wait() {
    if (wait_handle_) {
        // Called from the owner thread, never from the wait callback itself.
        UnregisterWaitEx(wait_handle_, nullptr);
        wait_handle_ = nullptr;
    }
    if (tracked_process_) {
        CloseHandle(tracked_process_);
        tracked_process_ = nullptr;
    }
    tracked_generation_ = 0;
}

void CALLBACK ForegroundDetector::process_wait_proc(void* context, BOOLEAN) {
    auto* ctx = static_cast<ProcessWaitCtx*>(context);
    if (ctx && ctx->self) {
        ctx->self->process_exit_pending_.store(true);
        // PostMessage is safe from a thread-pool callback. All cleanup is done by the owner.
        if (ctx->self->notify_window_) PostMessageW(ctx->self->notify_window_, ctx->self->notify_message_, 0, 0);
    }
    delete ctx;
}

} // namespace rb
