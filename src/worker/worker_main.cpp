#include "common/ipc.h"
#include "common/manifest.h"
#include "common/quota.h"
#include "common/util.h"
#include "media/exporter.h"
#include "media/ffmpeg_util.h"
#include "worker/capture_session.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

std::wstring arg_value(int argc, wchar_t** argv, const wchar_t* name) {
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::wstring(argv[i]) == name) return argv[i + 1];
    }
    return {};
}

rb::IpcMessage make_msg(const std::string& type, uint64_t request_id, uint64_t session_id, nlohmann::json payload) {
    rb::IpcMessage m;
    m.type = type;
    m.request_id = request_id;
    m.session_id = session_id;
    m.payload = std::move(payload);
    return m;
}

int run_capture(rb::PipeEnd& pipe, rb::SharedQuota& quota) {
    std::mutex out_mutex;
    std::deque<nlohmann::json> outbox;
    std::atomic<bool> stopped_seen{false};
    std::atomic<bool> stop_requested{false};
    rb::CaptureSession session;
    std::thread capture_thread;
    std::atomic<bool> session_done{false};

    auto sink = [&](const nlohmann::json& ev) {
        std::lock_guard<std::mutex> lk(out_mutex);
        if (ev.value("type", "") == "capture_stopped") stopped_seen = true;
        outbox.push_back(ev);
    };

    auto flush_out = [&]() {
        for (;;) {
            nlohmann::json ev;
            {
                std::lock_guard<std::mutex> lk(out_mutex);
                if (outbox.empty()) break;
                ev = std::move(outbox.front());
                outbox.pop_front();
            }
            const std::string type = ev.value("type", "");
            const uint64_t rid = ev.value("request_id", std::uint64_t{0});
            std::string e;
            if (!pipe.send(make_msg(type, rid, 0, ev.value("payload", nlohmann::json::object())), 1000, &e)) {
                stop_requested = true;
                if (!session_done.load()) {
                    session.request_stop();
                    if (capture_thread.joinable()) capture_thread.join();
                    session_done = true;
                }
                return false;
            }
        }
        return true;
    };

    auto stop_session = [&]() {
        if (session_done.load()) return;
        session.request_stop();
        if (capture_thread.joinable()) capture_thread.join();
        session_done = true;
    };

    for (;;) {
        rb::IpcMessage msg;
        std::string e;
        bool disconnected = false;
        // Poll for incoming commands; worker has no periodic work while capture is not running.
        if (pipe.receive(msg, 20, &e)) {
            if (msg.type == "start") {
                if (!capture_thread.joinable() && !session_done.load()) {
                    std::string err;
                    rb::SharedQuota* q = &quota;
                    if (!session.start(msg.payload, q, sink, &err)) {
                        pipe.send(make_msg("capture_error", 0, 0, {{"error", err}}), 1000, nullptr);
                        pipe.send(make_msg("capture_stopped", 0, 0, {{"reason", "error"}, {"error", err}}), 1000, nullptr);
                        return 0;
                    }
                    capture_thread = std::thread([&]() {
                        session.run();
                        session_done = true;
                    });
                }
            } else if (msg.type == "snapshot") {
                nlohmann::json p = msg.payload;
                p["request_id"] = msg.request_id;
                if (session_done.load()) {
                    pipe.send(make_msg("snapshot_error", msg.request_id, 0, {{"error", "Захват уже остановлен"}}), 1000, nullptr);
                } else {
                    session.request_snapshot(p);
                }
            } else if (msg.type == "stop") {
                stop_session();
            }
        } else if (!e.empty() && e != "IPC timeout") {
            disconnected = true;
            stop_session();
        }
        if (disconnected) {
            flush_out();
            break;
        }
        if (!flush_out()) break;
        if (session_done.load()) {
            if (capture_thread.joinable()) capture_thread.join();
            flush_out();
            if (stopped_seen.load()) break;
        }
        if (!pipe.valid()) {
            stop_session();
            break;
        }
    }
    return 0;
}

bool validate_mp4(const std::string& path, std::string* error) {
    AVFormatContext* raw = nullptr;
    int r = avformat_open_input(&raw, path.c_str(), nullptr, nullptr);
    if (r < 0) {
        if (error) *error = "Проверка MP4: " + rb::av_error_string(r);
        return false;
    }
    rb::AvFormatPtr fmt(raw);
    r = avformat_find_stream_info(fmt.get(), nullptr);
    if (r < 0) {
        if (error) *error = "Проверка MP4: " + rb::av_error_string(r);
        return false;
    }
    int vidx = av_find_best_stream(fmt.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (vidx < 0) {
        if (error) *error = "В готовом файле нет видеопотока";
        return false;
    }
    if (fmt->duration <= 0) {
        if (error) *error = "Пустая длительность готового файла";
        return false;
    }
    // Demux the whole file to ensure packet indexes and timestamps are readable.
    rb::AvPacketPtr pkt = rb::make_packet();
    int packets = 0;
    while (av_read_frame(fmt.get(), pkt.get()) >= 0) {
        packets++;
        av_packet_unref(pkt.get());
    }
    if (packets == 0) {
        if (error) *error = "В готовом файле нет пакетов";
        return false;
    }
    return true;
}

int run_export(rb::PipeEnd& pipe, rb::SharedQuota& quota) {
    rb::IpcMessage msg;
    std::string e;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    bool got = false;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pipe.receive(msg, 50, &e)) {
            if (msg.type == "export") {
                got = true;
                break;
            }
        } else if (!e.empty() && e != "IPC timeout") {
            return 1;
        }
    }
    if (!got) return 1;
    const auto& p = msg.payload;
    std::string partial = p.value("partial_path", std::string{});
    std::string final_path = p.value("final_path", std::string{});
    const uint64_t max_bytes = p.value("max_bytes", static_cast<uint64_t>(512ull * 1024 * 1024));
    rb::ExportInput input;
    rb::ExportRange range;
    std::string err;
    try {
        input.fps = p.value("fps", 60);
        input.width = p.value("width", 0);
        input.height = p.value("height", 0);
        input.cqp = p.value("cqp", false);
        input.bitrate_kbps = p.value("bitrate_kbps", 20000);
        input.qp_i = p.value("qp_i", 20);
        input.qp_p = p.value("qp_p", 22);
        input.encoder = p.value("encoder", std::string("auto"));
        for (const auto& s : p.value("segments", nlohmann::json::array())) {
            input.segments.push_back({s.value("path", std::string{}), s.value("base_pts_90k", std::int64_t{0})});
        }
        for (const auto& t : p.value("tracks", nlohmann::json::array())) {
            input.tracks.push_back({t.value("pid", 0), t.value("name", std::string{}), t.value("channels", 2)});
        }
        range.start_pts_90k = p.value("start_pts_90k", std::int64_t{0});
        range.end_pts_90k = p.value("end_pts_90k", std::int64_t{0});
    } catch (const std::exception& ex) {
        pipe.send(make_msg("export_done", msg.request_id, 0, {{"ok", false}, {"error", ex.what()}}), 2000, nullptr);
        return 0;
    }
    rb::ExportOutput out;
    bool ok = rb::export_exact_mp4(input, range, rb::from_utf8_path(partial), &quota, rb::QuotaClass::Export, max_bytes,
                                   &out, &err);
    if (ok) ok = validate_mp4(partial, &err);
    if (ok) {
        if (!MoveFileExW(rb::from_utf8_path(partial).c_str(), rb::from_utf8_path(final_path).c_str(),
                         MOVEFILE_WRITE_THROUGH)) {
            err = "Не удалось опубликовать MP4 (код " + std::to_string(GetLastError()) + ")";
            ok = false;
        }
    }
    if (!ok && !GetEnvironmentVariableW(L"REPLAY_KEEP_PARTIAL", nullptr, 0)) {
        DeleteFileW(rb::from_utf8_path(partial).c_str());
    }
    nlohmann::json res;
    res["ok"] = ok;
    res["error"] = err;
    res["path"] = final_path;
    res["bytes"] = out.output_bytes;
    res["video_frames"] = out.video_frames;
    res["duration_ms"] = out.duration_ms;
    pipe.send(make_msg("export_done", msg.request_id, 0, res), 3000, nullptr);
    return 0;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    bool capture = false, is_export = false;
    for (int i = 1; i < argc; ++i) {
        if (std::wstring(argv[i]) == L"--capture") capture = true;
        if (std::wstring(argv[i]) == L"--export") is_export = true;
    }
    const std::wstring pipe_name = arg_value(argc, argv, L"--pipe");
    if (pipe_name.empty() || (!capture && !is_export)) {
        std::fwprintf(stderr, L"usage: ReplayWorker.exe --capture|--export --pipe <name>\n");
        return 2;
    }
    rb::PipeEnd pipe;
    std::string e;
    if (!pipe.connect_client(pipe_name, 5000, &e)) {
        std::fwprintf(stderr, L"pipe connect failed: %hs\n", e.c_str());
        return 3;
    }
    rb::SharedQuota quota;
    if (!quota.open(false, 0, &e)) {
        std::fwprintf(stderr, L"quota open failed: %hs\n", e.c_str());
        return 4;
    }
    int rc = capture ? run_capture(pipe, quota) : run_export(pipe, quota);
    pipe.close();
    return rc;
}
