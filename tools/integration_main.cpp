// Headless end-to-end integration harness: supervisor-free run of
// capture worker -> snapshot -> stop -> export worker -> MP4.
#include "common/ipc.h"
#include "common/manifest.h"
#include "common/process.h"
#include "common/quota.h"
#include "common/util.h"

#include <nlohmann/json.hpp>
#include <windows.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>

using namespace rb;
namespace fs = std::filesystem;

namespace {
fs::path exe_dir() {
    wchar_t buf[MAX_PATH * 4]{};
    GetModuleFileNameW(nullptr, buf, MAX_PATH * 4);
    return fs::path(buf).parent_path();
}

struct Conn {
    JobObject job;
    WorkerProcess proc;
    PipeEnd pipe;
};

bool spawn(Conn& c, const wchar_t* mode, std::string* err) {
    std::wstring name = make_pipe_name(GetCurrentProcessId(), random_suffix(8));
    if (!c.pipe.create_server(name, err)) return false;
    if (!c.job.create(err)) return false;
    const std::wstring exe = (exe_dir() / L"ReplayWorker.exe").wstring();
    const std::wstring cmd = L"\"" + exe + L"\" " + mode + L" --pipe \"" + name + L"\"";
    if (!spawn_worker_in_job(exe, cmd, c.job, {}, c.proc, err)) return false;
    if (!c.pipe.accept(4000, err)) return false;
    return true;
}

void close_conn(Conn& c) {
    if (!wait_for_process(c.proc.process.get(), 3000)) c.job.terminate();
    c.pipe.close();
    c.job.close();
    c.proc = WorkerProcess{};
}

IpcMessage msg(const std::string& type, uint64_t rid, uint64_t sid, nlohmann::json p) {
    IpcMessage m;
    m.type = type;
    m.request_id = rid;
    m.session_id = sid;
    m.payload = std::move(p);
    return m;
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    const fs::path root = exe_dir() / L"it_session";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root / L"snap", ec);
    fs::remove(exe_dir() / L"it_out.mp4", ec);
    const uint64_t limit = 2ull * 1024 * 1024 * 1024;
    SharedQuota quota;
    std::string err;
    if (!quota.open(true, limit, &err)) {
        std::printf("quota: %s\n", err.c_str());
        return 1;
    }
    int W = 1920, H = 1080, FPS = 60;
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    HMONITOR mon = MonitorFromWindow(GetDesktopWindow(), MONITOR_DEFAULTTOPRIMARY);
    GetMonitorInfoW(mon, &mi);
    W = mi.rcMonitor.right - mi.rcMonitor.left;
    H = mi.rcMonitor.bottom - mi.rcMonitor.top;
    std::printf("monitor %dx%d\n", W, H);

    Conn cap;
    if (!spawn(cap, L"--capture", &err)) {
        std::printf("spawn capture failed: %s\n", err.c_str());
        return 1;
    }
    nlohmann::json cfg = {
        {"session_id", 1},
        {"monitor_rect", {mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right, mi.rcMonitor.bottom}},
        {"session_dir", to_utf8(root)},
        {"encoder", "auto"},
        {"width", W}, {"height", H}, {"native_resolution", true}, {"allow_upscale", false},
        {"fps", FPS}, {"cqp", false}, {"bitrate_kbps", 20000}, {"qp_i", 20}, {"qp_p", 22},
        {"history_seconds", 30}, {"ring_budget_bytes", static_cast<uint64_t>(512ull * 1024 * 1024)},
        {"system_audio_enabled", true}, {"render_endpoint_id", ""}, {"mic_enabled", false},
        {"mic_endpoint_id", ""}, {"audio_layout", "mix"}, {"system_gain_percent", 100}, {"mic_gain_percent", 100},
    };
    if (!cap.pipe.send(msg("start", 0, 1, cfg), 3000, &err)) {
        std::printf("send start: %s\n", err.c_str());
        return 1;
    }
    bool started = false, snapshot_sent = false, done = false;
    SnapshotManifest man;
    std::string snap_err;
    auto t0 = std::chrono::steady_clock::now();
    int last_stats = 0;
    while (std::chrono::steady_clock::now() - t0 < std::chrono::seconds(40)) {
        IpcMessage m;
        std::string e;
        if (cap.pipe.receive(m, 200, &e)) {
            const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            if (m.type == "capture_stats") {
                int sec = static_cast<int>(m.payload.value("available_ms", 0.0) / 1000.0);
                if (sec != last_stats) {
                    last_stats = sec;
                    std::printf("t=%.1f stats available=%.1fs frames=%llu ring=%llu\n", t, sec,
                                static_cast<unsigned long long>(m.payload.value("frames", 0ull)),
                                static_cast<unsigned long long>(m.payload.value("ring_bytes", 0ull)));
                }
            } else {
                std::printf("t=%.1f event %s %s\n", t, m.type.c_str(), m.payload.dump(200).c_str());
            }
            if (m.type == "capture_started") started = true;
            if (m.type == "capture_error") std::printf("capture error: %s\n", m.payload.value("error", "").c_str());
            if (m.type == "snapshot_done") {
                std::string perr;
                if (!manifest_from_json(m.payload, man, &perr)) {
                    std::printf("manifest parse: %s\n", perr.c_str());
                }
                done = true;
            }
            if (m.type == "snapshot_error") {
                snap_err = m.payload.value("error", "");
                done = true;
            }
            if (m.type == "capture_stopped") break;
        }
        if (started && !snapshot_sent && std::chrono::steady_clock::now() - t0 > std::chrono::seconds(8)) {
            nlohmann::json p = {
                {"duration_seconds", 4},
                {"qpc_100ns", qpc_to_100ns(qpc_now(), qpc_frequency())},
                {"snapshot_dir", to_utf8(root / L"snap")},
                {"snapshot_files_prefix", "req_1"},
            };
            if (!cap.pipe.send(msg("snapshot", 1, 1, p), 1000, &err)) {
                std::printf("send snapshot: %s\n", err.c_str());
                break;
            }
            snapshot_sent = true;
            std::printf("snapshot requested\n");
        }
        if (done) break;
    }
    // stop capture
    if (cap.pipe.valid()) cap.pipe.send(msg("stop", 0, 1, nlohmann::json::object()), 1000, nullptr);
    auto t1 = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - t1 < std::chrono::seconds(12)) {
        IpcMessage m;
        std::string e;
        if (cap.pipe.receive(m, 200, &e)) {
            std::printf("stop-phase event %s\n", m.type.c_str());
            if (m.type == "capture_stopped") break;
        } else if (!e.empty() && e != "IPC timeout") {
            break;
        }
        if (process_exited(cap.proc.process.get())) break;
    }
    close_conn(cap);

    int rc = 0;
    if (done && !snap_err.empty()) {
        std::printf("SNAPSHOT FAILED: %s\n", snap_err.c_str());
        rc = 2;
    } else if (done) {
        std::printf("manifest: start=%lld end=%lld available_ms=%.0f segments=%zu tracks=%zu files=%zu reserved=%lld\n",
                    static_cast<long long>(man.start_pts_90k), static_cast<long long>(man.end_pts_90k), man.available_ms,
                    man.segments.size(), man.tracks.size(), man.files.size(),
                    static_cast<long long>(man.snapshot_reserved));
        Conn exp;
        if (!spawn(exp, L"--export", &err)) {
            std::printf("spawn export failed: %s\n", err.c_str());
            rc = 3;
        } else {
            nlohmann::json p = {
                {"partial_path", to_utf8(exe_dir() / L"it_out.mp4.partial")},
                {"final_path", to_utf8(exe_dir() / L"it_out.mp4")},
                {"max_bytes", limit},
                {"fps", man.fps}, {"width", man.width}, {"height", man.height},
                {"cqp", false}, {"bitrate_kbps", 20000}, {"qp_i", 20}, {"qp_p", 22}, {"encoder", "auto"},
                {"start_pts_90k", man.start_pts_90k}, {"end_pts_90k", man.end_pts_90k},
            };
            nlohmann::json segs = nlohmann::json::array();
            for (auto& s : man.segments) segs.push_back({{"path", s.path}, {"base_pts_90k", s.base_pts_90k}});
            p["segments"] = segs;
            nlohmann::json tr = nlohmann::json::array();
            for (auto& t : man.tracks) tr.push_back({{"pid", t.pid}, {"name", t.name}, {"channels", t.channels}});
            p["tracks"] = tr;
            if (!exp.pipe.send(msg("export", 1, 1, p), 3000, &err)) {
                std::printf("send export: %s\n", err.c_str());
                rc = 3;
            } else {
                auto te = std::chrono::steady_clock::now();
                bool got = false;
                while (std::chrono::steady_clock::now() - te < std::chrono::seconds(180)) {
                    IpcMessage m;
                    std::string e;
                    if (exp.pipe.receive(m, 300, &e)) {
                        std::printf("export event %s %s\n", m.type.c_str(), m.payload.dump(300).c_str());
                        if (m.type == "export_done") {
                            got = true;
                            if (!m.payload.value("ok", false)) rc = 4;
                            break;
                        }
                    } else if (!e.empty() && e != "IPC timeout") {
                        break;
                    }
                }
                if (!got) {
                    std::printf("no export_done\n");
                    rc = 4;
                }
            }
            close_conn(exp);
        }
    } else {
        std::printf("no snapshot_done\n");
        rc = 2;
    }
    if (!GetEnvironmentVariableW(L"REPLAY_KEEP_PARTIAL", nullptr, 0)) {
    for (auto& f : man.files) {
        DeleteFileW(from_utf8_path(f.first).c_str());
        quota.release(f.second, QuotaClass::Snapshot);
    }
    fs::remove_all(root, ec);
    }
    const auto q = quota.snapshot();
    std::printf("quota used=%llu peak=%llu\n", static_cast<unsigned long long>(q.used),
                static_cast<unsigned long long>(q.peak));
    quota.close();
    std::printf(rc == 0 ? "INTEGRATION OK\n" : "INTEGRATION FAILED %d\n", rc);
    return rc;
}
