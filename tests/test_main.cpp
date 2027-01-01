#include "common/bounded_file.h"
#include "common/detector.h"
#include "common/hotkey.h"
#include "common/ipc.h"
#include "common/process.h"
#include "common/quota.h"
#include "common/settings.h"
#include "common/util.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>

using namespace rb;

static int g_failures = 0;
#define CHECK(cond)                                                                                   \
    do {                                                                                              \
        if (!(cond)) {                                                                                \
            std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": " #cond "\n";                  \
            ++g_failures;                                                                             \
        }                                                                                             \
    } while (false)

static void test_clock() {
    FrameTimeline t{1000, 1000, 60}; // 1 tick = 1 ms
    constexpr int64_t kSec = 1000;
    CHECK(t.frame_index_at(1000) == 0);
    CHECK(t.frame_index_at(1016) == 0);
    CHECK(t.frame_index_at(1017) == 1);
    CHECK(t.frame_index_at(1000 + kSec) == 60);
    CHECK(t.frame_qpc(60) == 2000);
    CHECK(t.timestamp_100ns(60) == 10'000'000);
    // QPC overflow safety: large values still use 128-bit math.
    FrameTimeline big{0, 10'000'000, 60};
    CHECK(big.frame_index_at(10'000'000LL * 3600 * 24) == 60LL * 3600 * 24);

    // 33-bit MPEG-TS wrap near 26.5 h.
    int64_t last = (int64_t{1} << 33) - 1000;
    int64_t next = unwrap_mpegts_pts(500, last);
    CHECK(next == (int64_t{1} << 33) + 500);
    CHECK(unwrap_mpegts_pts(500, -1) == 500);
    CHECK(unwrap_mpegts_pts(90000 * 10, 0) == 90000 * 10);
}

static void test_settings() {
    Settings s;
    CHECK(s.mic_enabled == false);
    CHECK(s.render_endpoint_id.empty());
    CHECK(s.temp_budget_bytes == 4 * kGiB);
    CHECK(s.clip_folder.empty());
    CHECK(validate_settings(s));

    HotkeyConfig h{};
    CHECK(h.virtual_key == VK_F9);
    CHECK(valid_hotkey(h));
    CHECK(hotkey_to_text(h) == "F9");
    CHECK(hotkey_to_text({0x41, MOD_CONTROL | MOD_SHIFT}) == "Ctrl+Shift+A");
    CHECK(!valid_hotkey({VK_CONTROL, MOD_CONTROL}));
    CHECK(!valid_hotkey({0x41, MOD_WIN}));

    s.history_seconds = 301;
    CHECK(!validate_settings(s));
    s.history_seconds = 300;
    s.save_seconds = 301;
    CHECK(!validate_settings(s));
    s.save_seconds = 300;
    s.mic_enabled = true;
    s.mic_endpoint_id = L"{0.0.1.00000000}.{test}";
    CHECK(validate_settings(s));
    s.temp_budget_bytes = 100;
    CHECK(!validate_settings(s));
    s.temp_budget_bytes = 4 * kGiB;
    s.ring_budget_bytes = 2 * kGiB;
    s.temp_budget_bytes = kGiB;
    CHECK(!validate_settings(s));

    auto dir = std::filesystem::temp_directory_path() / (L"replay-settings-" + from_utf8(random_suffix()));
    std::filesystem::create_directories(dir);
    const auto file = dir / L"settings.json";
    Settings a;
    a.hotkey = {0x41, MOD_ALT | MOD_SHIFT};
    a.clip_folder = dir;
    a.mic_enabled = true;
    a.mic_endpoint_id = L"{0.0.1.00000000}.{mic}";
    a.audio_layout = AudioLayout::Separate;
    a.quality = QualityMode::Cqp;
    std::string err;
    CHECK(save_settings_atomic(a, file, &err));
    Settings b = load_settings(file);
    CHECK(b.hotkey == a.hotkey);
    CHECK(b.mic_enabled);
    CHECK(b.mic_endpoint_id == a.mic_endpoint_id);
    CHECK(b.audio_layout == AudioLayout::Separate);
    CHECK(b.quality == QualityMode::Cqp);
    CHECK(b.clip_folder == a.clip_folder);
    // schema_version mismatch must not load silently.
    {
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        out << R"({"schema_version":99,"history_seconds":300,"save_seconds":60})";
    }
    Settings bad = load_settings(file);
    CHECK(bad.history_seconds == 300);
    CHECK(bad.clip_folder.empty());
    std::filesystem::remove_all(dir);
}

static void test_quota_and_bounded() {
    SharedQuota q;
    std::string err;
    CHECK(q.open(true, 1 * 1024 * 1024, &err));
    CHECK(q.valid());
    CHECK(q.try_reserve(1000, QuotaClass::Ring));
    CHECK(q.snapshot().used == 1000);
    CHECK(!q.try_reserve(2 * 1024 * 1024, QuotaClass::Ring));
    CHECK(q.snapshot().used == 1000);
    q.release(1000, QuotaClass::Ring);
    CHECK(q.snapshot().used == 0);

    auto dir = std::filesystem::temp_directory_path() / (L"replay-quota-" + from_utf8(random_suffix()));
    std::filesystem::create_directories(dir);
    const auto path = dir / L"segment.ts";
    {
        BoundedFile f;
        CHECK(f.open(path, &q, QuotaClass::Ring, 256 * 1024, true, &err));
        std::vector<std::uint8_t> data(200'000, 0xAB);
        CHECK(f.write(data.data(), data.size(), &err));
        CHECK(f.size() == data.size());
        const auto used = q.snapshot().used;
        CHECK(used > 0 && used <= 1 * 1024 * 1024);
        CHECK(q.snapshot().ring == used);
        std::vector<std::uint8_t> big(300 * 1024, 0xCD);
        CHECK(!f.write(big.data(), big.size(), &err)); // max_bytes rejection
        CHECK(f.size() == data.size());
        CHECK(q.snapshot().used == used);
        CHECK(f.seek(-10, FILE_CURRENT));
        std::uint8_t patch[3] = {1, 2, 3};
        CHECK(f.write(patch, 3));
        CHECK(f.size() == data.size());
        CHECK(q.snapshot().used == used);
    }
    CHECK(q.snapshot().used == 0);
    CHECK(!std::filesystem::exists(path)); // delete-on-close
    std::filesystem::remove_all(dir);

    // Shared mapping is visible to a second opener.
    SharedQuota q2;
    CHECK(q2.open(false, 0, &err));
    CHECK(q2.limit() == 1 * 1024 * 1024);
    CHECK(q2.try_reserve(500, QuotaClass::Export));
    CHECK(q.snapshot().exports == 500);
    q2.release(500, QuotaClass::Export);
    CHECK(q.snapshot().used == 0);
    q2.close();
    q.close();
}

static void test_process() {
    JobObject job;
    std::string err;
    CHECK(job.create(&err));
    wchar_t cmd[] = L"cmd.exe /c ping -n 30 127.0.0.1 >nul";
    WorkerProcess proc;
    const bool spawned = spawn_worker_in_job(L"", cmd, job, {}, proc, &err);
    if (!spawned) std::cerr << "spawn error: " << err << "\n";
    CHECK(spawned);
    CHECK(proc.pid != 0);
    CHECK(job.active_processes());
    CHECK(!wait_for_process(proc.process.get(), 20));
    CHECK(job.terminate(7));
    CHECK(wait_for_process(proc.process.get(), 3000));
    DWORD code = 0;
    CHECK(process_exited(proc.process.get(), &code));
    CHECK(code == 7);

    SingleInstance a(L"Local\\ReplayBuffer.Test.SingleInstance");
    SingleInstance b(L"Local\\ReplayBuffer.Test.SingleInstance");
    CHECK(a.acquired());
    CHECK(!b.acquired());
}

static void test_ipc() {
    const std::wstring name = make_pipe_name(GetCurrentProcessId(), random_suffix());
    PipeEnd server, client;
    std::string err;
    CHECK(server.create_server(name, &err));
    std::thread client_thread([&] {
        std::string e;
        if (!client.connect_client(name, 3000, &e)) return;
        IpcMessage m;
        if (!client.receive(m, 3000, &e)) return;
        m.payload["reply"] = true;
        client.send(m, 3000, &e);
    });
    CHECK(server.accept(3000, &err));
    IpcMessage req;
    req.type = "ping";
    req.request_id = 42;
    req.session_id = 7;
    CHECK(server.send(req, 3000, &err));
    IpcMessage rep;
    CHECK(server.receive(rep, 3000, &err));
    CHECK(rep.type == "ping");
    CHECK(rep.request_id == 42);
    CHECK(rep.session_id == 7);
    CHECK(rep.payload.value("reply", false));
    client_thread.join();
    client.close();
    server.close();
}

static void test_detector_exclusions() {
    const auto defaults = ForegroundDetector::default_excluded_exe();
    auto has = [&](const wchar_t* n) {
        for (const auto& d : defaults)
            if (_wcsicmp(d.c_str(), n) == 0) return true;
        return false;
    };
    CHECK(has(L"explorer.exe"));
    CHECK(has(L"chrome.exe"));
    CHECK(has(L"msedge.exe"));
    CHECK(has(L"vlc.exe"));
    CHECK(!has(L"game.exe"));
}

int main() {
    try {
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    } catch (...) {
    }
    test_clock();
    test_settings();
    test_quota_and_bounded();
    test_process();
    test_ipc();
    test_detector_exclusions();
    if (g_failures == 0) {
        std::cout << "ALL TESTS PASSED\n";
        return 0;
    }
    std::cerr << g_failures << " test(s) failed\n";
    return 1;
}
