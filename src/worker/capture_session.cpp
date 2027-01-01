#include "worker/capture_session.h"

#include "common/bounded_file.h"
#include "common/manifest.h"
#include "common/util.h"
#include "media/audio_encoder.h"
#include "media/d3d11_util.h"
#include "media/ffmpeg_util.h"
#include "media/exporter.h"
#include "media/screen_capture.h"
#include "media/ts_writer.h"
#include "media/video_encoder.h"
#include "media/wasapi_capture.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <mutex>
#include <thread>
#include <vector>
#include <cstdarg>

namespace rb {

namespace {
void clog(const char*, ...) {}
int64_t round_div(int64_t a, int64_t b) { return a >= 0 ? (a + b / 2) / b : -((-a + b / 2) / b); }

int64_t samples_for_delta(int64_t delta100) { return round_div(delta100 * 48000LL, 10000000LL); }

struct MixSource {
    std::unique_ptr<WasapiCapture> capture;
    float gain = 1.0f;
    std::vector<float> pending;
    int64_t pending_start = 0;
    int64_t covered_end = 0;
    bool any = false;
    bool started = false;

    void trim(int64_t pos) {
        if (pending.empty()) return;
        const int64_t frames = static_cast<int64_t>(pending.size() / 2);
        const int64_t end = pending_start + frames;
        if (pos >= end) {
            pending.clear();
            pending_start = pos;
        } else if (pos > pending_start) {
            const int64_t skip = pos - pending_start;
            pending.erase(pending.begin(), pending.begin() + static_cast<std::ptrdiff_t>(skip * 2));
            pending_start = pos;
        }
    }

    void integrate(const AudioBlock& b, int64_t origin100, int64_t encoded_pos) {
        if (b.frames <= 0) return;
        int64_t start = samples_for_delta(b.qpc_start_100ns - origin100);
        int64_t lead = 0;
        if (start < 0) {
            lead = -start;
            start = 0;
        }
        if (start < encoded_pos) {
            lead += encoded_pos - start;
            start = encoded_pos;
        }
        int64_t frames = b.frames - lead;
        if (frames <= 0) return;
        const int ch = b.channels == 1 ? 1 : 2;
        const float* src = b.interleaved.data() + lead * ch;
        trim(encoded_pos);
        const int64_t cur = static_cast<int64_t>(pending.size() / 2);
        if (pending.empty() && start > covered_end && any) {
            pending_start = covered_end;
        } else if (pending.empty()) {
            pending_start = start;
            covered_end = start;
        }
        int64_t end = pending_start + cur;
        if (start < pending_start) {
            const int64_t overlap = pending_start - start;
            if (overlap >= frames) return;
            src += overlap * ch;
            frames -= overlap;
            start = pending_start;
        }
        if (start > end) {
            pending.insert(pending.end(), static_cast<std::size_t>((start - end) * 2), 0.0f);
        } else if (start < end) {
            const int64_t overlap = end - start;
            if (overlap >= frames) return;
            src += overlap * ch;
            frames -= overlap;
            start = end;
        }
        for (int64_t i = 0; i < frames; ++i) {
            float l = src[i * ch] * gain;
            float r = (ch == 2 ? src[i * ch + 1] : src[i * ch]) * gain;
            pending.push_back(l);
            pending.push_back(r);
        }
        covered_end = std::max(covered_end, start + frames);
        any = true;
    }

    float at(int64_t pos, int channel) const {
        if (pos < pending_start) return 0.0f;
        const int64_t off = pos - pending_start;
        if (off * 2 + channel >= static_cast<int64_t>(pending.size())) return 0.0f;
        return pending[static_cast<std::size_t>(off * 2 + channel)];
    }
};

class MixPump {
public:
    std::vector<MixSource> sources;
    int64_t encode_pos = 0;

    void set_origin(int64_t origin100) {
        origin_ = origin100;
        encode_pos = 0;
        for (auto& s : sources) {
            s.pending.clear();
            s.pending_start = 0;
            s.covered_end = 0;
            s.any = false;
        }
    }

    void pump(int64_t target, int wait_ms, AacEncoder* enc, std::vector<EncodedAudioPacket>* out, std::string* error) {
        const int fs = enc->frame_size() > 0 ? enc->frame_size() : 1024;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
        while (true) {
            for (auto& s : sources) {
                AudioBlock b;
                while (s.capture && s.capture->pop_block(&b)) {
                    s.integrate(b, origin_, encode_pos);
                    b = AudioBlock{};
                }
                s.trim(encode_pos);
            }
            if (encode_pos >= target) break;
            bool need_wait = false;
            for (auto& s : sources) {
                if (!(s.any && s.covered_end >= encode_pos + fs)) need_wait = true;
            }
            if (wait_ms > 0 && need_wait && std::chrono::steady_clock::now() < deadline) {
                if (!sources.empty() && sources.front().capture) sources.front().capture->wait_any(2);
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            wait_ms = 0;
            std::vector<float> frame(static_cast<std::size_t>(fs) * 2, 0.0f);
            for (int i = 0; i < fs; ++i) {
                float l = 0.0f, r = 0.0f;
                for (const auto& s : sources) {
                    l += s.at(encode_pos + i, 0);
                    r += s.at(encode_pos + i, 1);
                }
                frame[static_cast<std::size_t>(i) * 2] = std::clamp(l, -1.0f, 1.0f);
                frame[static_cast<std::size_t>(i) * 2 + 1] = std::clamp(r, -1.0f, 1.0f);
            }
            if (!enc->encode(frame.data(), encode_pos, out, error)) return;
            encode_pos += fs;
        }
    }

private:
    int64_t origin_ = 0;
};

std::string ws_to_utf8(const std::wstring& w) { return to_utf8(w); }

} // namespace

struct CaptureSession::Impl {
    struct Segment {
        uint64_t seq = 0;
        std::unique_ptr<BoundedFile> file;
        std::string path;
        int64_t base_pts_90k = 0;
        int64_t last_video_pts_90k = 0;
        int64_t last_audio_pts_90k = -1;
        int64_t first_audio_pts_90k = -1;
        uint64_t video_packets = 0;
        uint64_t audio_packets = 0;
        bool sealed = false;
        int pin_count = 0;
    };
    struct PendingSnapshot {
        uint64_t request_id = 0;
        int64_t qpc = 0;
        int duration_s = 60;
        std::string snapshot_dir;
        std::string prefix;
        int64_t deadline_ms = 0;
    };
    struct DirectTrack {
        std::unique_ptr<WasapiCapture> capture;
        AacEncoder encoder;
        AudioTimeline timeline;
        int pid = 0;
        int channels = 2;
        std::string name;
        bool started = false;
    };
    struct SnapshotResult {
        uint64_t request_id = 0;
        bool ok = false;
        std::string error;
        SnapshotManifest manifest;
        std::vector<uint64_t> seqs;
    };

    nlohmann::json cfg;
    SharedQuota* quota = nullptr;
    MessageSink sink;
    uint64_t session_id = 0;
    uint64_t next_snapshot_seq = 0;

    std::atomic<bool> stop_{false};
    std::mutex wait_mutex_;
    std::condition_variable wait_cv_;

    std::mutex req_mutex_;
    std::deque<PendingSnapshot> requests_;
    std::deque<PendingSnapshot> deferred_;

    std::mutex snap_mutex_;
    std::deque<SnapshotResult> snap_results_;
    std::atomic<int> active_snapshots_{0};
    std::atomic<uint64_t> snapshot_job_counter_{0};

    // Media (capture thread only).
    D3dDeviceInfo dev_;
    std::unique_ptr<ScreenCapture> capture_;
    std::unique_ptr<VideoEncoder> encoder_;
    std::unique_ptr<Nv12Converter> conv_;
    int src_w_ = 0, src_h_ = 0, out_w_ = 0, out_h_ = 0, fps_ = 60;
    int64_t origin_qpc_ = 0;
    int64_t qpc_freq_ = 1;
    FrameTimeline timeline_;
    std::vector<DirectTrack> direct_;
    std::unique_ptr<MixPump> mix_;
    std::unique_ptr<AacEncoder> mix_encoder_;
    std::vector<ManifestTrack> audio_tracks_;
    bool audio_ok_ = false;

    std::deque<std::unique_ptr<Segment>> segments_;
    Segment* current_ = nullptr;
    TsWriter ts_writer_;
    uint64_t next_segment_seq_ = 1;
    std::vector<std::pair<int, EncodedAudioPacket>> pending_audio_;
    uint64_t ring_bytes_ = 0;
    uint64_t ring_budget_ = 1ull * 1024 * 1024 * 1024;
    int history_seconds_ = 300;
    int gop_frames_ = 60;

    int64_t frames_submitted_ = 0;
    int64_t frames_dropped_ = 0;
    bool have_source_frame_ = false;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> last_tex_;
    UINT last_w_ = 0, last_h_ = 0;
    std::chrono::steady_clock::time_point last_stats_;
    std::chrono::steady_clock::time_point start_time_;

    void emit(const char* type, uint64_t request_id, nlohmann::json payload) {
        if (!sink) return;
        nlohmann::json j;
        j["type"] = type;
        j["request_id"] = request_id;
        j["payload"] = std::move(payload);
        sink(j);
    }

    bool setup_media(std::string* error);
    bool setup_audio(std::string* error);
    bool pump_audio(int64_t target_samples, int wait_ms, std::string* error);
    bool write_audio_packet(int pid, int channels, const EncodedAudioPacket& p, std::string* error);
    bool start_segment(int64_t base_pts_90k, std::string* error);
    bool seal_current(std::string* error);
    void evict_old();
    void close_all_ring();
    bool process_video_packets(const std::vector<EncodedPacket>& pk, std::string* error);
    void process_snapshot_requests();
    void process_snapshot_results();
    bool build_snapshot(const PendingSnapshot& req, std::string* error);
    void launch_snapshot_job(const PendingSnapshot& req, const SnapshotManifest& manifest, std::vector<uint64_t> seqs);
    int64_t available_frames() const;
    void emit_stats();
    void stop_all_audio();
};

bool CaptureSession::Impl::setup_audio(std::string* error) {
    (void)error;
    const bool sys_enabled = cfg.value("system_audio_enabled", true);
    const bool mic_enabled = cfg.value("mic_enabled", false);
    const std::string layout = cfg.value("audio_layout", std::string("mix"));
    const std::wstring render_id = from_utf8(cfg.value("render_endpoint_id", std::string{}));
    const std::wstring mic_id = from_utf8(cfg.value("mic_endpoint_id", std::string{}));
    const float sys_gain = static_cast<float>(cfg.value("system_gain_percent", 100)) / 100.0f;
    const float mic_gain = static_cast<float>(cfg.value("mic_gain_percent", 100)) / 100.0f;

    auto sys = std::make_unique<WasapiCapture>();
    std::string e;
    bool sys_ok = sys_enabled && sys->init(true, render_id, 2, &e) && sys->start(&e);
    if (!sys_ok) sys.reset();
    auto mic = std::make_unique<WasapiCapture>();
    bool mic_ok = mic_enabled && mic->init(false, mic_id, 1, &e) && mic->start(&e);
    if (!mic_ok) mic.reset();

    if (sys && mic && layout == "mix") {
        mix_ = std::make_unique<MixPump>();
        MixSource s1;
        s1.capture = std::move(sys);
        s1.gain = sys_gain;
        MixSource s2;
        s2.capture = std::move(mic);
        s2.gain = mic_gain;
        mix_->sources.push_back(std::move(s1));
        mix_->sources.push_back(std::move(s2));
        mix_encoder_ = std::make_unique<AacEncoder>();
        if (!mix_encoder_->open(2, 192000, &e)) {
            mix_.reset();
            mix_encoder_.reset();
            emit("capture_status", 0, {{"message", "Не удалось запустить AAC-кодировщик микса: " + e}});
        } else {
            audio_tracks_.push_back({0x101, "Mix", 2});
            audio_ok_ = true;
        }
    } else {
        int pid = 0x101;
        // Reserve final capacity before pushing: AudioTimeline keeps a raw pointer to the capture
        // object stored inside DirectTrack, so the vector must never reallocate.
        direct_.reserve(2);
        auto add_direct = [&](std::unique_ptr<WasapiCapture> cap, int channels, const char* name, int bitrate) {
            DirectTrack t;
            t.capture = std::move(cap);
            t.channels = channels;
            t.name = name;
            t.pid = pid;
            std::string ee;
            if (!t.encoder.open(channels, bitrate, &ee)) {
                emit("capture_status", 0, {{"message", std::string("AAC ") + name + ": " + ee}});
                return;
            }
            t.started = true;
            direct_.push_back(std::move(t));
            auto& back = direct_.back();
            back.timeline.configure(channels, back.capture.get(), &back.encoder);
            audio_tracks_.push_back({pid, name, channels});
            pid++;
            audio_ok_ = true;
        };
        (void)add_direct;
        if (sys) add_direct(std::move(sys), 2, "System", 192000);
        if (mic) add_direct(std::move(mic), 1, "Microphone", 96000);
    }
    if (!audio_ok_) emit("capture_status", 0, {{"message", "Запись без звука: аудиоустройства недоступны"}});
    return true;
}

bool CaptureSession::Impl::setup_media(std::string* error) {
    fps_ = cfg.value("fps", 60);
    if (fps_ != 30 && fps_ != 60) {
        if (error) *error = "Поддерживаются только 30 и 60 FPS";
        return false;
    }
    std::vector<int64_t> rect = cfg.value("monitor_rect", std::vector<int64_t>{});
    HMONITOR mon = nullptr;
    if (rect.size() == 4) {
        RECT r{static_cast<LONG>(rect[0]), static_cast<LONG>(rect[1]), static_cast<LONG>(rect[2]), static_cast<LONG>(rect[3])};
        mon = MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST);
    }
    if (!mon) mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    if (monitor_is_hdr(mon)) {
        if (error) *error = "Для этого профиля требуется SDR";
        return false;
    }
    if (!create_d3d_device_for_monitor(mon, &dev_, error)) return false;
    capture_ = std::make_unique<ScreenCapture>();
    if (!capture_->init(mon, dev_.device.Get(), dev_.context.Get(), error)) return false;
    if (!capture_->start(error)) return false;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
    UINT fw = 0, fh = 0;
    int64_t fq = 0;
    const auto wait_until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < wait_until) {
        if (capture_->lost()) {
            if (error) *error = "Источник захвата закрылся до первого кадра";
            return false;
        }
        if (capture_->latest(&tex, &fw, &fh, &fq)) {
            last_tex_ = tex;
            last_w_ = fw;
            last_h_ = fh;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!last_tex_) {
        if (error) *error = "Не удалось получить первый кадр экрана";
        return false;
    }
    src_w_ = static_cast<int>(last_w_);
    src_h_ = static_cast<int>(last_h_);
    int req_w = 0, req_h = 0;
    if (cfg.value("native_resolution", false)) {
        req_w = src_w_;
        req_h = src_h_;
    } else {
        req_w = cfg.value("width", 1920);
        req_h = cfg.value("height", 1080);
        // Upscaling is disabled by default: never enlarge beyond the source.
        if (cfg.value("allow_upscale", false) == false) {
            const double sw = static_cast<double>(src_w_) / std::max(1, src_h_);
            const double rw = static_cast<double>(req_w) / std::max(1, req_h);
            if (std::fabs(sw - rw) > 0.01) {
                // Keep aspect ratio of the source within the requested box.
                if (sw >= rw) req_h = static_cast<int>(std::lround(req_w / sw));
                else req_w = static_cast<int>(std::lround(req_h * sw));
            }
            if (req_w > src_w_ || req_h > src_h_) {
                const double scale = std::min(static_cast<double>(src_w_) / req_w, static_cast<double>(src_h_) / req_h);
                req_w = static_cast<int>(std::floor(req_w * scale));
                req_h = static_cast<int>(std::floor(req_h * scale));
            }
        }
    }
    out_w_ = std::max(2, req_w & ~1);
    out_h_ = std::max(2, req_h & ~1);

    VideoEncoderConfig vc;
    vc.encoder = cfg.value("encoder", std::string("auto"));
    vc.width = out_w_;
    vc.height = out_h_;
    vc.fps = fps_;
    vc.bitrate_kbps = cfg.value("bitrate_kbps", 20000);
    vc.cqp = cfg.value("cqp", false);
    vc.qp_i = cfg.value("qp_i", 20);
    vc.qp_p = cfg.value("qp_p", 22);
    vc.gop = fps_;
    gop_frames_ = fps_;
    encoder_ = std::make_unique<VideoEncoder>();
    if (!encoder_->open(dev_.device.Get(), dev_, vc, error)) return false;
    conv_ = std::make_unique<Nv12Converter>();
    if (!conv_->init(dev_.device.Get(), dev_.context.Get(), src_w_, src_h_, out_w_, out_h_, 8, error)) return false;
    setup_audio(nullptr);
    return true;
}

bool CaptureSession::Impl::write_audio_packet(int pid, int channels, const EncodedAudioPacket& p, std::string* error) {
    if (!current_) {
        if (pending_audio_.size() < 600) pending_audio_.push_back({pid, p});
        return true;
    }
    int64_t pts90 = round_div(p.pts_samples * 90000LL, 48000LL);
    int64_t ts = pts90 - current_->base_pts_90k + kTsPtsOffset90k;
    if (ts < 0) ts = 0;
    if (!ts_writer_.write_audio(pid, p.data.data(), p.data.size(), channels, ts, error)) return false;
    current_->audio_packets++;
    current_->last_audio_pts_90k = pts90;
    if (current_->first_audio_pts_90k < 0) current_->first_audio_pts_90k = pts90;
    return true;
}

bool CaptureSession::Impl::pump_audio(int64_t target_samples, int wait_ms, std::string* error) {
    if (!audio_ok_) return true;
    if (mix_) {
        std::vector<EncodedAudioPacket> pk;
        mix_->pump(target_samples, wait_ms, mix_encoder_.get(), &pk, error);
        for (const auto& p : pk) {
            if (!write_audio_packet(0x101, 2, p, error)) return false;
        }
    } else {
        for (auto& t : direct_) {
            std::vector<EncodedAudioPacket> pk;
            t.timeline.pump(target_samples, wait_ms, &pk, error);
            for (const auto& p : pk) {
                if (!write_audio_packet(t.pid, t.channels, p, error)) return false;
            }
        }
    }
    return true;
}

bool CaptureSession::Impl::start_segment(int64_t base_pts_90k, std::string* error) {
    // Make room in the ring budget before creating another file.
    while (ring_bytes_ >= ring_budget_ / 2 && !segments_.empty() && segments_.front()->sealed &&
           segments_.front()->pin_count == 0 && segments_.size() > 1) {
        ring_bytes_ -= segments_.front()->file->reserved();
        segments_.pop_front();
    }
    auto seg = std::make_unique<Segment>();
    seg->seq = next_segment_seq_++;
    seg->base_pts_90k = base_pts_90k;
    seg->last_video_pts_90k = base_pts_90k;
    const std::filesystem::path dir = from_utf8(cfg.value("session_dir", std::string{}));
    const std::filesystem::path path = dir / ("seg_" + std::to_string(seg->seq) + ".ts");
    seg->path = to_utf8(path);
    seg->file = std::make_unique<BoundedFile>();
    const std::uint64_t seg_limit = std::max<std::uint64_t>(64ull * 1024 * 1024, ring_budget_);
    if (!seg->file->open(path, quota, QuotaClass::Ring, seg_limit, true, error)) {
        return false;
    }
    std::vector<int> pids;
    for (const auto& t : audio_tracks_) pids.push_back(t.pid);
    if (!ts_writer_.begin(seg->file.get(), pids, error)) {
        seg->file->close();
        return false;
    }
    Segment* raw = seg.get();
    clog("start_segment seq=%llu base=%lld", static_cast<unsigned long long>(seg->seq), static_cast<long long>(base_pts_90k));
    segments_.push_back(std::move(seg));
    current_ = raw;
    // Audio packets encoded just before the segment's first IDR belong to this segment.
    std::vector<std::pair<int, EncodedAudioPacket>> pending;
    pending.swap(pending_audio_);
    for (const auto& [pid, p] : pending) {
        int channels = 2;
        for (const auto& t : audio_tracks_) if (t.pid == pid) channels = t.channels;
        if (!write_audio_packet(pid, channels, p, error)) return false;
    }
    return true;
}

bool CaptureSession::Impl::seal_current(std::string* error) {
    if (!current_) return true;
    if (!current_->sealed) {
        ts_writer_.reset();
        if (!current_->file->seal(error)) return false;
        current_->sealed = true;
    }
    current_ = nullptr;
    evict_old();
    return true;
}

void CaptureSession::Impl::evict_old() {
    if (segments_.empty()) return;
    // Newest timestamp in the ring.
    int64_t newest = 0;
    if (current_) newest = current_->last_video_pts_90k;
    for (auto& s : segments_) if (s->last_video_pts_90k > newest) newest = s->last_video_pts_90k;
    const int64_t keep_ticks = static_cast<int64_t>(history_seconds_ + 2) * 90000; // history + GOP + audio slack
    while (segments_.size() > 1) {
        auto& old = segments_.front();
        if (!old->sealed || old->pin_count > 0) break;
        const bool by_time = (newest - old->last_video_pts_90k) > keep_ticks;
        const bool by_bytes = ring_bytes_ > ring_budget_;
        if (!by_time && !by_bytes) break;
        clog("evict seq=%llu size=%zu by_time=%d by_bytes=%d ring=%llu newest=%lld old=%lld", static_cast<unsigned long long>(old->seq), segments_.size(), by_time?1:0, by_bytes?1:0, static_cast<unsigned long long>(ring_bytes_), static_cast<long long>(newest), static_cast<long long>(old->last_video_pts_90k));
        ring_bytes_ -= old->file->reserved();
        segments_.pop_front();
    }
}

void CaptureSession::Impl::close_all_ring() {
    current_ = nullptr;
    for (auto& s : segments_) {
        if (s->file) s->file->close(); // delete-on-close removes the ring segment
    }
    segments_.clear();
    ring_bytes_ = 0;
}

bool CaptureSession::Impl::process_video_packets(const std::vector<EncodedPacket>& pk, std::string* error) {
    for (const auto& p : pk) {
        const int64_t pts90 = round_div(p.pts * 90000LL, fps_);
        if (p.idr) clog("idr pts=%lld size=%zu", static_cast<long long>(pts90), p.data.size());
        if (p.idr) {
            if (current_ && current_->video_packets > 0) {
                if (!seal_current(error)) return false;
            }
            if (!current_) {
                if (!start_segment(pts90, error)) return false;
            }
        }
        if (!current_) continue; // wait for the first IDR of the session
        if (pts90 < current_->base_pts_90k) continue;
        const int64_t ts = pts90 - current_->base_pts_90k + kTsPtsOffset90k;
        if (!ts_writer_.write_video(p.data.data(), p.data.size(), ts, p.idr, error)) return false;
        current_->video_packets++;
        current_->last_video_pts_90k = std::max(current_->last_video_pts_90k, pts90);
        ring_bytes_ = 0;
        for (const auto& s : segments_) ring_bytes_ += s->file ? s->file->reserved() : 0;
        if (!current_->sealed && current_->video_packets >= static_cast<uint64_t>(gop_frames_ * 3)) {
            // Hard safety limit for a segment where the backend never produced an IDR at a GOP boundary.
            if (!seal_current(error)) return false;
            if (!process_video_packets({}, error)) return false;
        }
    }
    return true;
}

int64_t CaptureSession::Impl::available_frames() const {
    if (segments_.empty()) return 0;
    const int64_t oldest = static_cast<int64_t>(std::llround(static_cast<double>(segments_.front()->base_pts_90k) * fps_ / 90000.0));
    return std::max<int64_t>(0, frames_submitted_ - oldest);
}

void CaptureSession::Impl::launch_snapshot_job(const PendingSnapshot& req, const SnapshotManifest& manifest,
                                               std::vector<uint64_t> seqs) {
    struct JobSegment {
        uint64_t seq;
        std::string path;
        uint64_t bytes;
        int64_t base;
    };
    std::vector<JobSegment> jobs;
    for (size_t i = 0; i < manifest.segments.size() && i < seqs.size(); ++i) {
        for (const auto& s : segments_) {
            if (s->seq == seqs[i]) {
                jobs.push_back({s->seq, s->path, s->file->size(), s->base_pts_90k});
                break;
            }
        }
    }
    active_snapshots_++;
    const uint64_t job_no = snapshot_job_counter_++;
    const std::filesystem::path dir = from_utf8(req.snapshot_dir);
    std::thread([this, req, manifest, seqs, jobs, dir, job_no]() {
        SnapshotResult res;
        res.request_id = req.request_id;
        res.seqs = seqs;
        SnapshotManifest out = manifest;
        out.segments.clear();
        out.files.clear();
        out.snapshot_reserved = 0;
        std::string err;
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        for (const auto& j : jobs) {
            std::string name = (req.prefix.empty() ? ("snap_" + std::to_string(job_no)) : req.prefix) + "_" +
                               std::to_string(j.seq) + ".ts";
            std::filesystem::path dest = dir / name;
            BoundedFile bf;
            const std::uint64_t cap = j.bytes + 1024ull * 1024ull;
            if (!bf.open(dest, quota, QuotaClass::Snapshot, cap, false, &err)) {
                res.error = "snapshot file: " + err;
                break;
            }
            UniqueHandle src(CreateFileW(from_utf8(j.path).c_str(), GENERIC_READ,
                                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                         FILE_ATTRIBUTE_NORMAL, nullptr));
            if (!src.valid()) {
                res.error = "cannot open ring segment for snapshot (error " + std::to_string(GetLastError()) + ")";
                bf.close();
                DeleteFileW(dest.c_str());
                break;
            }
            std::vector<std::uint8_t> buf(64 * 1024);
            std::uint64_t left = j.bytes;
            while (left > 0) {
                DWORD want = static_cast<DWORD>(std::min<std::uint64_t>(left, buf.size()));
                DWORD got = 0;
                if (!ReadFile(src.get(), buf.data(), want, &got, nullptr) || got == 0) {
                    res.error = "snapshot read failed";
                    break;
                }
                if (!bf.write(buf.data(), got, &err)) {
                    res.error = "snapshot write: " + err;
                    break;
                }
                left -= got;
            }
            if (!res.error.empty()) {
                bf.close();
                DeleteFileW(dest.c_str());
                break;
            }
            if (!bf.seal(&err) || !bf.flush(&err)) {
                res.error = "snapshot finalize: " + err;
                bf.close();
                DeleteFileW(dest.c_str());
                break;
            }
            const std::uint64_t reserved = bf.reserved();
            bf.close_keeping_quota();
            out.files.push_back({to_utf8(dest), reserved});
            out.snapshot_reserved += static_cast<int64_t>(reserved);
            out.segments.push_back({to_utf8(dest), j.base});
        }
        if (!res.error.empty()) {
            for (const auto& f : out.files) {
                DeleteFileW(from_utf8(f.first).c_str());
                if (quota) quota->release(f.second, QuotaClass::Snapshot);
            }
            out.files.clear();
            out.segments.clear();
            res.ok = false;
        } else {
            res.ok = true;
            res.manifest = std::move(out);
        }
    clog("snapshot job done req=%llu ok=%d err=%s segs=%zu bytes=%lld", static_cast<unsigned long long>(res.request_id), res.ok?1:0, res.error.c_str(), out.files.size(), static_cast<long long>(out.snapshot_reserved));
        {
            std::lock_guard<std::mutex> lk(snap_mutex_);
            snap_results_.push_back(std::move(res));
        }
        active_snapshots_--;
    }).detach();
}

bool CaptureSession::Impl::build_snapshot(const PendingSnapshot& req, std::string* error) {
    (void)error;
    if (segments_.empty()) return false;
    const int64_t end_frame = std::max<int64_t>(1, timeline_.frame_index_at(req.qpc));
    const int64_t end_pts = round_div(end_frame * 90000LL, fps_);
    // Actual oldest frame currently retained.
    const int64_t oldest_frame = static_cast<int64_t>(
        std::llround(static_cast<double>(segments_.front()->base_pts_90k) * fps_ / 90000.0));
    int64_t start_frame = end_frame - static_cast<int64_t>(req.duration_s) * fps_;
    if (start_frame < 0) start_frame = 0;
    if (start_frame < oldest_frame) start_frame = oldest_frame;
    if (start_frame >= end_frame) {
        SnapshotResult res;
        res.request_id = req.request_id;
        res.ok = false;
        res.error = "Недостаточно данных для выбранной длительности";
        res.seqs = {};
        {
            std::lock_guard<std::mutex> lk(snap_mutex_);
            snap_results_.push_back(std::move(res));
        }
        return true;
    }
    const int64_t start_pts = round_div(start_frame * 90000LL, fps_);

    // Select segments: start at the segment containing the first selected frame (decode preroll is
    // the segment's own IDR), include everything up to the segment containing the last frame.
    std::vector<Segment*> chosen;
    bool started = false;
    for (auto& sp : segments_) {
        Segment* s = sp.get();
        if (!started) {
            if (s == current_) {
                if (s->last_video_pts_90k >= start_pts) started = true;
            } else if (s->last_video_pts_90k >= start_pts) {
                started = true;
            }
        }
        if (started) {
            if (s->base_pts_90k >= end_pts) break;
            chosen.push_back(s);
        }
    }
    if (chosen.empty()) return false;

    SnapshotManifest m;
    m.request_id = req.request_id;
    m.session_id = session_id;
    m.fps = fps_;
    m.width = out_w_;
    m.height = out_h_;
    m.start_pts_90k = start_pts;
    m.end_pts_90k = end_pts;
    m.requested_ms = req.duration_s * 1000.0;
    m.available_ms = static_cast<double>(end_frame - oldest_frame) * 1000.0 / fps_;
    m.tracks = audio_tracks_;
    std::vector<uint64_t> seqs;
    for (Segment* s : chosen) {
        m.segments.push_back({s->path, s->base_pts_90k});
        seqs.push_back(s->seq);
    }
    // Pin only selected segments until their snapshot copies are complete.
    for (Segment* s : chosen) s->pin_count++;
    launch_snapshot_job(req, m, seqs);
    return true;
}

void CaptureSession::Impl::process_snapshot_results() {
    std::deque<SnapshotResult> done;
    {
        std::lock_guard<std::mutex> lk(snap_mutex_);
        done.swap(snap_results_);
    }
    for (auto& res : done) {
        for (uint64_t seq : res.seqs) {
            for (auto& s : segments_) {
                if (s->seq == seq && s->pin_count > 0) s->pin_count--;
            }
        }
        if (res.ok) emit("snapshot_done", res.request_id, manifest_to_json(res.manifest));
        else emit("snapshot_error", res.request_id, {{"error", res.error}});
    }
}

void CaptureSession::Impl::process_snapshot_requests() {
    std::deque<PendingSnapshot> incoming;
    {
        std::lock_guard<std::mutex> lk(req_mutex_);
        incoming.swap(requests_);
    }
    for (auto& p : incoming) deferred_.push_back(std::move(p));
    if (deferred_.empty()) return;
    std::deque<PendingSnapshot> keep;
    while (!deferred_.empty()) {
        PendingSnapshot req = deferred_.front();
        deferred_.pop_front();
        if (segments_.empty() || frames_submitted_ <= 0) {
            clog("snap keep: no segments/ frames=%lld qpc=%lld origin=%lld", static_cast<long long>(frames_submitted_), static_cast<long long>(req.qpc), static_cast<long long>(origin_qpc_));
            if (req.qpc <= origin_qpc_ && frames_submitted_ == 0) {
                // still starting; keep until first frame
            }
            keep.push_back(std::move(req));
            continue;
        }
        const int64_t end_frame = std::max<int64_t>(1, timeline_.frame_index_at(req.qpc));
        clog("snap req=%llu qpc=%lld origin=%lld freq=%lld end_frame=%lld submitted=%lld oldest_pts=%lld", static_cast<unsigned long long>(req.request_id), static_cast<long long>(req.qpc), static_cast<long long>(origin_qpc_), static_cast<long long>(timeline_.freq), static_cast<long long>(end_frame), static_cast<long long>(frames_submitted_), static_cast<long long>(segments_.front()->base_pts_90k));
        if (frames_submitted_ < end_frame) {
            keep.push_back(std::move(req));
            continue;
        }
        // Make sure audio through the end boundary is encoded before the segment prefix is frozen.
        if (audio_ok_) {
            const int64_t end_samples = samples_for_delta(timeline_.timestamp_100ns(end_frame));
            std::string e;
            pump_audio(end_samples, 25, &e);
        }
        std::string e;
        try {
            build_snapshot(req, &e);
        } catch (const std::exception& ex) {
            emit("snapshot_error", req.request_id, {{"error", ex.what()}});
        }
    }
    for (auto& p : keep) deferred_.push_back(std::move(p));
}

void CaptureSession::Impl::emit_stats() {
    const auto now = std::chrono::steady_clock::now();
    if (now - last_stats_ < std::chrono::milliseconds(500)) return;
    last_stats_ = now;
    const double elapsed_ms = std::chrono::duration<double, std::milli>(now - start_time_).count();
    const int64_t avail = available_frames();
    nlohmann::json p;
    p["elapsed_ms"] = frames_submitted_ * 1000.0 / fps_;
    p["available_ms"] = avail * 1000.0 / fps_;
    p["frames"] = frames_submitted_;
    p["dropped"] = frames_dropped_;
    p["ring_bytes"] = ring_bytes_;
    p["wall_ms"] = elapsed_ms;
    for (const auto& t : audio_tracks_) p["tracks"].push_back(nlohmann::json{{"pid", t.pid}, {"name", t.name}, {"channels", t.channels}});
    emit("capture_stats", 0, std::move(p));
}

void CaptureSession::Impl::stop_all_audio() {
    direct_.clear();
    mix_.reset();
    mix_encoder_.reset();
}

CaptureSession::CaptureSession() : impl_(std::make_unique<Impl>()) {}
CaptureSession::~CaptureSession() { impl_->stop_ = true; }

bool CaptureSession::start(const nlohmann::json& config, SharedQuota* quota, MessageSink sink, std::string* error) {
    Impl& d = *impl_;
    d.cfg = config;
    d.quota = quota;
    d.sink = std::move(sink);
    d.session_id = config.value("session_id", std::uint64_t{0});
    d.ring_budget_ = config.value("ring_budget_bytes", static_cast<std::uint64_t>(1ull * 1024 * 1024 * 1024));
    d.history_seconds_ = std::clamp(config.value("history_seconds", 300), 30, 300);
    try {
        if (!d.setup_media(error)) return false;
    } catch (const std::exception& e) {
        if (error) *error = e.what();
        return false;
    }
    d.timeline_.fps = d.fps_;
    return true;
}

void CaptureSession::request_snapshot(const nlohmann::json& payload) {
    Impl::PendingSnapshot p;
    p.request_id = payload.value("request_id", std::uint64_t{0});
    p.qpc = payload.value("qpc_100ns", std::int64_t{0});
    p.duration_s = std::clamp(payload.value("duration_seconds", 60), 1, 300);
    p.snapshot_dir = payload.value("snapshot_dir", std::string{});
    p.prefix = payload.value("snapshot_files_prefix", std::string{});
    std::lock_guard<std::mutex> lk(impl_->req_mutex_);
    impl_->requests_.push_back(std::move(p));
}

void CaptureSession::request_stop() {
    impl_->stop_ = true;
    impl_->wait_cv_.notify_all();
}

void CaptureSession::run() {
    Impl& d = *impl_;
    auto fail = [&](const std::string& msg) {
        d.emit("capture_error", 0, {{"error", msg}});
    };
    d.qpc_freq_ = qpc_frequency();
    d.start_time_ = std::chrono::steady_clock::now();
    d.last_stats_ = d.start_time_;

    // Wait for the first valid source frame and anchor the timeline on it.
    while (!d.stop_.load()) {
        if (d.capture_->lost()) {
            fail("Потерян источник захвата");
            d.close_all_ring();
            d.emit("capture_stopped", 0, {{"reason", "error"}});
            return;
        }
        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
        UINT w = 0, h = 0;
        int64_t q = 0;
        if (d.capture_->latest(&tex, &w, &h, &q)) {
            d.last_tex_ = tex;
            d.last_w_ = w;
            d.last_h_ = h;
            d.have_source_frame_ = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (d.stop_.load()) {
        d.close_all_ring();
        d.emit("capture_stopped", 0, {{"reason", "stopped"}});
        return;
    }
    d.origin_qpc_ = qpc_now();
    d.timeline_ = FrameTimeline{d.origin_qpc_, d.qpc_freq_, d.fps_};
    const int64_t origin100 = qpc_to_100ns(d.origin_qpc_, d.qpc_freq_);
    for (auto& t : d.direct_) t.timeline.set_origin(origin100);
    if (d.mix_) d.mix_->set_origin(origin100);

    nlohmann::json started;
    started["encoder"] = d.encoder_->name();
    started["backend"] = d.capture_->backend_name();
    started["width"] = d.out_w_;
    started["height"] = d.out_h_;
    started["fps"] = d.fps_;
    started["audio_tracks"] = nlohmann::json::array();
    for (const auto& t : d.audio_tracks_) started["audio_tracks"].push_back(nlohmann::json{{"pid", t.pid}, {"name", t.name}, {"channels", t.channels}});
    started["has_audio"] = d.audio_ok_;
    d.emit("capture_started", 0, started);
    d.emit_stats();

    std::string last_error;
    bool failed = false;
    for (int64_t i = 0;; ++i) {
        const int64_t target_qpc = d.timeline_.frame_qpc(i);
        // Event-driven wait for the CFR slot; 1 ms sleeps keep stop latency low without a busy loop.
        while (true) {
            if (d.stop_.load()) break;
            const int64_t now = qpc_now();
            if (now >= target_qpc) break;
            const int64_t remain_ms = (target_qpc - now) * 1000 / d.qpc_freq_;
            std::this_thread::sleep_for(std::chrono::milliseconds(std::clamp<int64_t>(remain_ms, 0, 2)));
        }
        d.process_snapshot_results();
        if (i > 0) {
            // Audio through the start boundary of frame i is now available in device packets.
            const int64_t boundary_samples = samples_for_delta(d.timeline_.timestamp_100ns(i));
            if (!d.pump_audio(boundary_samples, 8, &last_error)) {
                failed = true;
                break;
            }
        }
        d.process_snapshot_requests();
        d.process_snapshot_results();
        d.emit_stats();
        if (d.stop_.load()) break;
        if (d.capture_->lost()) {
            last_error = "Потерян источник захвата";
            failed = true;
            break;
        }
        // Fetch the newest source texture; a stationary screen simply repeats the last one (CFR).
        {
            Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
            UINT w = 0, h = 0;
            int64_t q = 0;
            if (d.capture_->latest(&tex, &w, &h, &q)) {
                d.last_tex_ = tex;
                d.last_w_ = w;
                d.last_h_ = h;
            }
        }
        if (!d.last_tex_) {
            d.frames_dropped_++;
            continue;
        }
        AvFramePtr frame = d.encoder_->acquire_frame(&last_error);
        if (!frame) {
            failed = true;
            break;
        }
        const UINT slice = static_cast<UINT>(i % static_cast<int64_t>(d.conv_->surfaces()));
        if (!d.conv_->convert(d.last_tex_.Get(), slice, &last_error)) {
            failed = true;
            break;
        }
        auto* enc_tex = reinterpret_cast<ID3D11Texture2D*>(frame->data[0]);
        auto enc_slice = static_cast<UINT>(reinterpret_cast<std::uintptr_t>(frame->data[1]));
        D3D11_TEXTURE2D_DESC ed{};
        enc_tex->GetDesc(&ed);
        if (ed.ArraySize > 1) {
            d.dev_.context->CopySubresourceRegion(enc_tex, D3D11CalcSubresource(0, enc_slice, ed.MipLevels), 0, 0, 0,
                                                  d.conv_->texture(slice), 0, nullptr);
        } else {
            d.dev_.context->CopyResource(enc_tex, d.conv_->texture(slice));
        }
        std::vector<EncodedPacket> pk;
        if (!d.encoder_->submit_frame(std::move(frame), i, i == 0, &pk, &last_error)) {
            failed = true;
            break;
        }
        if (i < 5 || i % 120 == 0) clog("frame %lld pk=%zu err=%s", static_cast<long long>(i), pk.size(), last_error.c_str());
        if (!d.process_video_packets(pk, &last_error)) {
            failed = true;
            break;
        }
        d.frames_submitted_ = i + 1;
    }

    // Late snapshot requests need a final answer before the session goes away.
    {
        std::lock_guard<std::mutex> lk(d.req_mutex_);
        d.requests_.clear();
    }
    for (auto& p : d.deferred_) {
        d.emit("snapshot_error", p.request_id, {{"error", failed ? last_error : "Запись остановлена"}});
    }
    d.deferred_.clear();
    // Snapshot copy threads may still be reading pinned ring files: wait for them.
    while (d.active_snapshots_.load() > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        d.process_snapshot_results();
    }
    d.process_snapshot_results();
    if (!failed && d.current_ && d.current_->video_packets > 0) {
        std::string e;
        d.seal_current(&e);
    }
    d.close_all_ring();
    d.stop_all_audio();
    d.capture_->stop();
    if (failed) fail(last_error);
    d.emit("capture_stopped", 0, {{"reason", failed ? "error" : "stopped"}, {"error", failed ? last_error : ""}});
}

} // namespace rb
