#pragma once

#include <windows.h>

#include <atomic>
#include <functional>
#include <string>
#include <vector>

namespace rb {

struct Candidate {
    bool valid = false;
    HWND hwnd = nullptr;
    DWORD pid = 0;
    FILETIME creation_time{};
    HMONITOR monitor = nullptr;
    RECT monitor_rect{};
    RECT frame_rect{};
    RECT client_rect{};
    std::wstring exe_path;
    std::wstring exe_name;
    std::string reason;
};

// Event-driven fullscreen/borderless candidate detector.
// No polling: WinEvent callbacks only post a notification message; the owner
// debounces notifications with a one-shot 300 ms timer and calls evaluate().
class ForegroundDetector {
public:
    using Notify = std::function<void()>;

    ForegroundDetector() = default;
    ~ForegroundDetector() { uninstall(); }
    ForegroundDetector(const ForegroundDetector&) = delete;
    ForegroundDetector& operator=(const ForegroundDetector&) = delete;

    bool install(HWND notify_window, UINT notify_message);
    void uninstall();

    void set_extra_excluded(std::vector<std::wstring> names);
    void set_own_pid(DWORD pid) { own_pid_ = pid; }
    void set_own_hwnd(HWND hwnd) { own_hwnd_ = hwnd; }

    // Called by the owner from its message loop for the posted notification.
    void on_event();
    // Called by the owner when its 300 ms debounce timer fires.
    Candidate evaluate();
    Candidate last_candidate() const { return last_; }

    // Starts a thread-pool wait on the candidate process handle. The handle
    // identity is stronger than a PID check and closes the PID-reuse window.
    void track_candidate_process(const Candidate& c, std::uint64_t generation);
    void clear_process_wait();

    static std::vector<std::wstring> default_excluded_exe();

private:
    static void CALLBACK win_event_proc(HWINEVENTHOOK hook, DWORD event, HWND hwnd, LONG id_object, LONG id_child,
                                        DWORD event_thread, DWORD event_time);
    static void CALLBACK process_wait_proc(void* context, BOOLEAN timed_out);

    void schedule_evaluation();
    Candidate evaluate_impl();

    HWND notify_window_ = nullptr;
    UINT notify_message_ = 0;
    std::vector<HWINEVENTHOOK> hooks_;
    std::vector<std::wstring> extra_excluded_;
    DWORD own_pid_ = GetCurrentProcessId();
    HWND own_hwnd_ = nullptr;

    bool timer_armed_ = false;
    Candidate last_{};
    std::uint64_t tracked_generation_ = 0;
    HANDLE tracked_process_ = nullptr;
    HANDLE wait_handle_ = nullptr;
    std::atomic<bool> process_exit_pending_{false};
};

} // namespace rb
