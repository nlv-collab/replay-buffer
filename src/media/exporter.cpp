#include "media/exporter.h"

#include "common/bounded_file.h"
#include "common/util.h"
#include "media/audio_encoder.h"
#include "media/ffmpeg_util.h"
#include "media/ts_writer.h"
#include "media/video_encoder.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstring>
#include <memory>

namespace rb {

namespace {

struct IoCtx {
    BoundedFile* file = nullptr;
    std::string error;
};

void elog(const char*, ...) {}

int io_write(void* opaque, const std::uint8_t* buf, int size) {
    auto* io = static_cast<IoCtx*>(opaque);
    if (!io || !io->file) return AVERROR(EIO);
    std::string e;
    if (!io->file->write(buf, static_cast<std::size_t>(size), &e)) {
        io->error = e;
        return AVERROR(EIO);
    }
    return size;
}

std::int64_t io_seek(void* opaque, std::int64_t offset, int whence) {
    auto* io = static_cast<IoCtx*>(opaque);
    if (!io || !io->file) return AVERROR(EIO);
    if (whence == AVSEEK_SIZE) return static_cast<std::int64_t>(io->file->size());
    whence &= ~AVSEEK_FORCE;
    DWORD origin = FILE_BEGIN;
    if (whence == SEEK_CUR) origin = FILE_CURRENT;
    else if (whence == SEEK_END) origin = FILE_END;
    std::string e;
    const auto base = origin == FILE_BEGIN ? 0 : origin == FILE_CURRENT ? io->file->position()
                                                                        : static_cast<std::int64_t>(io->file->size());
    if (base + offset < 0) return AVERROR(EINVAL);
    if (!io->file->seek(offset, origin, &e)) return AVERROR(EIO);
    return io->file->position();
}

bool open_ts(const std::string& path, AvFormatPtr* fmt, std::string* error) {
    AVFormatContext* raw = nullptr;
    int r = avformat_open_input(&raw, path.c_str(), nullptr, nullptr);
    if (r < 0) {
        if (error) *error = "cannot open snapshot segment " + path + ": " + av_error_string(r);
        return false;
    }
    fmt->reset(raw);
    r = avformat_find_stream_info(fmt->get(), nullptr);
    if (r < 0) {
        if (error) *error = "cannot read snapshot segment " + path + ": " + av_error_string(r);
        return false;
    }
    return true;
}

bool open_decoder(const AVCodecParameters* par, AVCodecContext** out, std::string* error) {
    const AVCodec* codec = avcodec_find_decoder(par->codec_id);
    if (!codec) {
        if (error) *error = "decoder is not available for " + std::string(avcodec_get_name(par->codec_id));
        return false;
    }
    AVCodecContext* ctx = avcodec_alloc_context3(codec);
    if (!ctx) {
        if (error) *error = "avcodec_alloc_context3 failed";
        return false;
    }
    int r = avcodec_parameters_to_context(ctx, par);
    // The packet time base must be set before opening: the decoder copies it into frame->time_base.
    ctx->pkt_timebase = AVRational{1, 90000};
    if (r >= 0) r = avcodec_open2(ctx, codec, nullptr);
    if (r < 0) {
        avcodec_free_context(&ctx);
        if (error) *error = "decoder open failed: " + av_error_string(r);
        return false;
    }
    *out = ctx;
    return true;
}

struct Muxer {
    AvFormatPtr fmt;
    AVIOContext* pb = nullptr;
    IoCtx io;
    bool header_written = false;
};

bool write_pkt(AVFormatContext* mux, AVStream* st, const std::uint8_t* data, std::size_t size, std::int64_t pts,
               std::int64_t duration, bool key, std::string* error) {
    AvPacketPtr pkt = make_packet();
    if (!pkt) {
        if (error) *error = "av_packet_alloc failed";
        return false;
    }
    if (av_new_packet(pkt.get(), static_cast<int>(size)) < 0) {
        if (error) *error = "av_new_packet failed";
        return false;
    }
    std::memcpy(pkt->data, data, size);
    pkt->stream_index = st->index;
    pkt->pts = pts;
    pkt->dts = pts;
    pkt->duration = duration;
    pkt->flags = key ? AV_PKT_FLAG_KEY : 0;
    int r = av_write_frame(mux, pkt.get());
    if (r < 0) {
        if (error) *error = "MP4 write failed: " + av_error_string(r);
        return false;
    }
    return true;
}

// Collects decoded PCM of one audio track into exact sample frames [range_start, range_end) and
// feeds a continuous AAC encoder. Missing samples become silence.
class TrackSink {
public:
    TrackSink(ExportTrack track, int64_t range_start_s, int64_t range_end_s, AacEncoder* enc, AVFormatContext* mux,
              AVStream* stream)
        : track_(std::move(track)), start_(range_start_s), end_(range_end_s), enc_(enc), mux_(mux), stream_(stream),
          ch_(track_.channels == 1 ? 1 : 2) {}

    void add(int64_t start_abs, const float* data, int frames) {
        if (failed_) return;
        int64_t rel = start_abs - start_;
        int64_t rel_end = rel + frames;
        if (rel_end <= next_rel_ || rel >= end_ - start_) return;
        int64_t clip0 = std::max<int64_t>(rel, 0);
        if (clip0 < next_rel_) {
            // Samples that belong to an already emitted interval are dropped.
            int64_t skip = next_rel_ - rel;
            if (skip >= frames) return;
            data += skip * ch_;
            frames -= static_cast<int>(skip);
            rel = next_rel_;
        }
        const int64_t total = end_ - start_;
        if (rel >= total) return;
        if (rel + frames > total) frames = static_cast<int>(total - rel);
        if (frames <= 0) return;
        int64_t pend_frames = static_cast<int64_t>(pending_.size() / ch_);
        int64_t pend_end = next_rel_ + pend_frames;
        if (rel > pend_end) {
            pending_.insert(pending_.end(), static_cast<std::size_t>((rel - pend_end) * ch_), 0.0f);
        } else if (rel < pend_end) {
            int64_t overlap = pend_end - rel;
            if (overlap >= frames) return;
            data += overlap * ch_;
            frames -= static_cast<int>(overlap);
            rel += overlap;
        }
        pending_.insert(pending_.end(), data, data + static_cast<std::size_t>(frames) * ch_);
        encode_ready();
    }

    bool finish() {
        if (failed_) return false;
        const int fs = enc_->frame_size() > 0 ? enc_->frame_size() : 1024;
        int64_t pend_frames = static_cast<int64_t>(pending_.size() / ch_);
        if (pend_frames % fs != 0) {
            int64_t pad = fs - (pend_frames % fs);
            pending_.insert(pending_.end(), static_cast<std::size_t>(pad * ch_), 0.0f);
        }
        encode_ready();
        std::vector<EncodedAudioPacket> pk;
        std::string e;
        if (!enc_->flush(&pk, &e)) {
            failed_ = true;
            error_ = e;
            return false;
        }
        emit(pk);
        return !failed_;
    }

    int64_t samples_emitted() const { return emitted_; }
    const std::string& error() const { return error_; }

private:
    void encode_ready() {
        const int fs = enc_->frame_size() > 0 ? enc_->frame_size() : 1024;
        while (!failed_) {
            int64_t pend_frames = static_cast<int64_t>(pending_.size() / ch_);
            if (pend_frames < fs) break;
            std::vector<EncodedAudioPacket> pk;
            std::string e;
            if (!enc_->encode(pending_.data(), start_ + next_rel_, &pk, &e)) {
                failed_ = true;
                error_ = e;
                return;
            }
            pending_.erase(pending_.begin(), pending_.begin() + static_cast<std::ptrdiff_t>(fs * ch_));
            next_rel_ += fs;
            emit(pk);
        }
    }

    void emit(const std::vector<EncodedAudioPacket>& pk) {
        for (const auto& p : pk) {
            if (failed_) return;
            // The native AAC encoder signals priming with negative PTS; those packets are not
            // presentation samples of the requested interval.
            int64_t rel = p.pts_samples - start_;
            if (rel < 0) continue;
            std::string e;
            if (!write_pkt(mux_, stream_, p.data.data(), p.data.size(), rel, enc_->frame_size(), emitted_ == 0, &e)) {
                failed_ = true;
                error_ = e;
                return;
            }
            emitted_ += enc_->frame_size();
        }
    }

    ExportTrack track_;
    int64_t start_ = 0, end_ = 0;
    AacEncoder* enc_ = nullptr;
    AVFormatContext* mux_ = nullptr;
    AVStream* stream_ = nullptr;
    int ch_ = 2;
    std::vector<float> pending_;
    int64_t next_rel_ = 0;
    int64_t emitted_ = 0;
    bool failed_ = false;
    std::string error_;
};

int sink_channels(const ExportTrack& t) { return t.channels == 1 ? 1 : 2; }

bool encode_video_pass(const ExportInput& input, const ExportRange& range, Muxer& mux, AVStream* vstream,
                       VideoEncoder& enc, int fps, int out_w, int out_h, ExportOutput* out, std::string* error) {
    const AVCodec* dec_codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    if (!dec_codec) {
        if (error) *error = "H.264 decoder is not available";
        return false;
    }
    SwsContext* sws = sws_getContext(out_w, out_h, AV_PIX_FMT_YUV420P, out_w, out_h, AV_PIX_FMT_NV12, SWS_BILINEAR,
                                     nullptr, nullptr, nullptr);
    if (!sws) {
        if (error) *error = "sws_getContext failed";
        return false;
    }
    std::unique_ptr<SwsContext, void (*)(SwsContext*)> sws_guard(sws, [](SwsContext* s) { sws_freeContext(s); });

    AvFramePtr nv12 = make_frame();
    if (!nv12) {
        if (error) *error = "av_frame_alloc failed";
        return false;
    }
    nv12->format = AV_PIX_FMT_NV12;
    nv12->width = out_w;
    nv12->height = out_h;
    if (av_frame_get_buffer(nv12.get(), 32) < 0) {
        if (error) *error = "av_frame_get_buffer(NV12) failed";
        return false;
    }

    std::int64_t next_out_pts = 0;
    auto consume = [&](AVFrame* f, int64_t seg_base, std::string* e) -> bool {
        if (f->pts == 180000 || f->pts == 181500 || f->pts == 183000) {
            elog("consume ts=%lld base=%lld -> abs90=%lld range=%lld..%lld", (long long)f->best_effort_timestamp,
                 (long long)seg_base,
                 (long long)(seg_base + av_rescale_q(f->best_effort_timestamp, f->time_base, AVRational{1, 90000}) - kTsPtsOffset90k),
                 (long long)range.start_pts_90k, (long long)range.end_pts_90k);
        }
        if (f->width != out_w || f->height != out_h) return true;
        int64_t ts = f->best_effort_timestamp != AV_NOPTS_VALUE ? f->best_effort_timestamp : f->pts;
        if (ts == AV_NOPTS_VALUE) return true;
        const AVRational ftb = f->time_base.num > 0 ? f->time_base : AVRational{1, 90000};
        const int64_t abs90 = seg_base + av_rescale_q(ts, ftb, AVRational{1, 90000}) -
                              kTsPtsOffset90k;
        if (abs90 < range.start_pts_90k || abs90 >= range.end_pts_90k) return true;
        if (av_frame_make_writable(nv12.get()) < 0) return true;
        sws_scale(sws, f->data, f->linesize, 0, out_h, nv12->data, nv12->linesize);
        AvFramePtr hw = enc.acquire_frame(e);
        if (!hw) return false;
        int r = av_hwframe_transfer_data(hw.get(), nv12.get(), 0);
        if (r < 0) {
            if (e) *e = "GPU upload failed: " + av_error_string(r);
            return false;
        }
        std::vector<EncodedPacket> pk;
        const bool force = next_out_pts == 0 || (next_out_pts % fps == 0);
        if (!enc.submit_frame(std::move(hw), next_out_pts, force, &pk, e)) return false;
        ++next_out_pts;
        for (const auto& p : pk) {
            AVStream* st = vstream;
            if (!write_pkt(mux.fmt.get(), st, p.data.data(), p.data.size(), p.pts, 1, p.key, e)) return false;
        }
        return true;
    };

    for (const auto& seg : input.segments) {
        AvFormatPtr fmt;
        if (!open_ts(seg.path, &fmt, error)) return false;
        int vidx = av_find_best_stream(fmt.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        { int total = 0; for (unsigned ii = 0; ii < fmt->nb_streams; ++ii) ++total;
          elog("seg %s base=%lld vidx=%d streams=%d dur=%lld", seg.path.c_str(), (long long)seg.base_pts_90k, vidx, total, (long long)fmt->duration); }
        if (vidx < 0) {
            if (error) *error = "snapshot segment has no video stream: " + seg.path;
            return false;
        }
        AVCodecContext* dec = nullptr;
        if (!open_decoder(fmt->streams[vidx]->codecpar, &dec, error)) return false;
        AvCodecCtxPtr dec_guard(dec);
        AvPacketPtr pkt = make_packet();
        AvFramePtr frame = make_frame();
        bool eof_sent = false;
        auto drain = [&]() -> bool {
            while (true) {
                int r = avcodec_receive_frame(dec, frame.get());
                if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return true;
                if (r < 0) {
                    if (error) *error = "video decode failed: " + av_error_string(r);
                    return false;
                }
                std::string e;
                if (!consume(frame.get(), seg.base_pts_90k, &e)) {
                    if (error) *error = e;
                    return false;
                }
                av_frame_unref(frame.get());
            }
        };
        while (true) {
            int r = av_read_frame(fmt.get(), pkt.get());
            if (r < 0) {
                avcodec_send_packet(dec, nullptr);
                eof_sent = true;
                if (!drain()) return false;
                break;
            }
            if (pkt->stream_index == vidx) {
                r = avcodec_send_packet(dec, pkt.get());
                if (r < 0 && r != AVERROR(EAGAIN)) {
                    av_packet_unref(pkt.get());
                    if (error) *error = "video send_packet failed: " + av_error_string(r);
                    return false;
                }
                if (r >= 0 && !drain()) {
                    av_packet_unref(pkt.get());
                    return false;
                }
            }
            av_packet_unref(pkt.get());
        }
        (void)eof_sent;
    }
    {
        std::vector<EncodedPacket> pk;
        std::string e;
        if (!enc.flush(&pk, &e)) {
            if (error) *error = e;
            return false;
        }
        for (const auto& p : pk) {
            if (!write_pkt(mux.fmt.get(), vstream, p.data.data(), p.data.size(), p.pts, 1, p.key, error)) return false;
        }
    }
    if (out) out->video_frames = next_out_pts;
    return true;
}

bool encode_audio_pass(const ExportTrack& track, const ExportInput& input, const ExportRange& range, Muxer& mux,
                       AVStream* astream, AacEncoder* enc, ExportOutput* out, std::string* error) {
    const int64_t start_s = static_cast<int64_t>(std::llround(static_cast<double>(range.start_pts_90k) * 48000.0 / 90000.0));
    const int64_t end_s = static_cast<int64_t>(std::llround(static_cast<double>(range.end_pts_90k) * 48000.0 / 90000.0));
    if (end_s <= start_s) return true;
    TrackSink sink(track, start_s, end_s, enc, mux.fmt.get(), astream);

    for (const auto& seg : input.segments) {
        AvFormatPtr fmt;
        if (!open_ts(seg.path, &fmt, error)) return false;
        int aidx = -1;
        for (unsigned i = 0; i < fmt->nb_streams; ++i) {
            if (fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && fmt->streams[i]->id == track.pid) {
                aidx = static_cast<int>(i);
                break;
            }
        }
        if (aidx < 0) continue; // segment was written with a different track layout
        AVCodecContext* dec = nullptr;
        if (!open_decoder(fmt->streams[aidx]->codecpar, &dec, error)) return false;
        AvCodecCtxPtr dec_guard(dec);
        SwrContext* swr_raw = nullptr;
        AVChannelLayout in_layout{};
        if (dec->ch_layout.nb_channels > 0) {
            av_channel_layout_copy(&in_layout, &dec->ch_layout);
        } else {
            // Raw ADTS streams carry rate/channels in-band; the decoder context may not know them
            // until the first frame. Our TS audio is always 48 kHz AAC with the track's channel count.
            av_channel_layout_default(&in_layout, sink_channels(track));
        }
        AVChannelLayout out_layout{};
        av_channel_layout_default(&out_layout, sink_channels(track));
        const int in_rate = dec->sample_rate > 0 ? dec->sample_rate : 48000;
        const AVSampleFormat in_fmt = dec->sample_fmt != AV_SAMPLE_FMT_NONE ? dec->sample_fmt : AV_SAMPLE_FMT_FLTP;
        int sr = swr_alloc_set_opts2(&swr_raw, &out_layout, AV_SAMPLE_FMT_FLTP, 48000, &in_layout, in_fmt,
                                     in_rate, 0, nullptr);
        if (sr < 0 || !swr_raw) {
            if (error) {
                char b[256];
                std::snprintf(b, sizeof(b), "swr_alloc_set_opts2 failed %d (in fmt=%d rate=%d ch=%d order=%d out ch=%d)", sr,
                              static_cast<int>(dec->sample_fmt), dec->sample_rate, dec->ch_layout.nb_channels,
                              static_cast<int>(in_layout.order), sink_channels(track));
                *error = b;
            }
            return false;
        }
        SwrPtr swr(swr_raw);
        if (swr_init(swr.get()) < 0) {
            if (error) *error = "swr_init failed";
            return false;
        }
        AvPacketPtr pkt = make_packet();
        AvFramePtr frame = make_frame();
        AvFramePtr out_frame = make_frame();
        const int ch = sink_channels(track);
        int64_t timeline_pos = -1; // absolute 48 kHz sample index of the next produced frame
        auto drain = [&]() -> bool {
            while (true) {
                int r = avcodec_receive_frame(dec, frame.get());
                if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return true;
                if (r < 0) {
                    if (error) *error = "audio decode failed: " + av_error_string(r);
                    return false;
                }
                if (timeline_pos < 0) {
                    int64_t ts = frame->best_effort_timestamp != AV_NOPTS_VALUE ? frame->best_effort_timestamp : frame->pts;
                    if (ts == AV_NOPTS_VALUE) ts = 0;
                    const AVRational atb = frame->time_base.num > 0 ? frame->time_base : AVRational{1, 90000};
                    const int64_t abs90 = seg.base_pts_90k + static_cast<int64_t>(av_rescale_q(ts, atb, AVRational{1, 90000})) -
                                          kTsPtsOffset90k;
                    timeline_pos = static_cast<int64_t>(std::llround(static_cast<double>(abs90) * 48000.0 / 90000.0));
                }
                const int max_out = swr_get_out_samples(swr.get(), frame->nb_samples) + 64;
                av_frame_unref(out_frame.get());
                out_frame->format = AV_SAMPLE_FMT_FLTP;
                out_frame->sample_rate = 48000;
                av_channel_layout_copy(&out_frame->ch_layout, &out_layout);
                out_frame->nb_samples = max_out;
                if (av_frame_get_buffer(out_frame.get(), 0) < 0) return true;
                const std::uint8_t** in_data = const_cast<const std::uint8_t**>(frame->extended_data);
                int got = swr_convert(swr.get(), out_frame->extended_data, max_out, in_data, frame->nb_samples);
                if (got > 0) {
                    // Deinterleave FLTP into interleaved float for the sink.
                    std::vector<float> inter(static_cast<std::size_t>(got) * ch);
                    for (int chn = 0; chn < ch; ++chn) {
                        const auto* src = reinterpret_cast<const float*>(out_frame->extended_data[chn]);
                        for (int i = 0; i < got; ++i) inter[static_cast<std::size_t>(i) * ch + chn] = src[i];
                    }
                    sink.add(timeline_pos, inter.data(), got);
                    timeline_pos += got;
                }
                av_frame_unref(frame.get());
            }
        };
        while (true) {
            int r = av_read_frame(fmt.get(), pkt.get());
            if (r < 0) {
                avcodec_send_packet(dec, nullptr);
                drain();
                break;
            }
            if (pkt->stream_index == aidx) {
                r = avcodec_send_packet(dec, pkt.get());
                if (r >= 0) drain();
            }
            av_packet_unref(pkt.get());
        }
        // Flush resampler tail before moving to the next segment.
        av_frame_unref(out_frame.get());
        out_frame->format = AV_SAMPLE_FMT_FLTP;
        out_frame->sample_rate = 48000;
        av_channel_layout_copy(&out_frame->ch_layout, &out_layout);
        out_frame->nb_samples = swr_get_out_samples(swr.get(), 0) + 16;
        if (out_frame->nb_samples > 0 && av_frame_get_buffer(out_frame.get(), 0) >= 0) {
            int got = swr_convert(swr.get(), out_frame->extended_data, out_frame->nb_samples, nullptr, 0);
            if (got > 0 && timeline_pos >= 0) {
                std::vector<float> inter(static_cast<std::size_t>(got) * ch);
                for (int chn = 0; chn < ch; ++chn) {
                    const auto* src = reinterpret_cast<const float*>(out_frame->extended_data[chn]);
                    for (int i = 0; i < got; ++i) inter[static_cast<std::size_t>(i) * ch + chn] = src[i];
                }
                sink.add(timeline_pos, inter.data(), got);
                timeline_pos += got;
            }
        }
    }
    if (!sink.finish()) {
        if (error) *error = sink.error();
        return false;
    }
    if (out) out->audio_samples += sink.samples_emitted();
    return true;
}

} // namespace

bool export_exact_mp4(const ExportInput& input, const ExportRange& range, const std::filesystem::path& partial,
                      SharedQuota* quota, QuotaClass cls, std::uint64_t max_bytes, ExportOutput* out,
                      std::string* error) {
    auto fail = [&](const std::string& msg) {
        if (error) *error = msg;
        return false;
    };
    if (input.segments.empty()) return fail("snapshot has no segments");
    if (input.fps != 30 && input.fps != 60) return fail("unsupported frame rate");
    if (range.end_pts_90k <= range.start_pts_90k) return fail("empty export interval");
    std::string e;

    // Determine output geometry from the first segment's video stream description.
    int out_w = input.width, out_h = input.height;
    if (out_w <= 0 || out_h <= 0) {
        AvFormatPtr probe;
        if (!open_ts(input.segments.front().path, &probe, &e)) return fail(e);
        int vi = av_find_best_stream(probe.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (vi < 0) return fail("snapshot segment has no video stream");
        out_w = probe->streams[vi]->codecpar->width;
        out_h = probe->streams[vi]->codecpar->height;
    }
    if (out_w <= 0 || out_h <= 0 || (out_w & 1) || (out_h & 1)) return fail("invalid video geometry");

    D3dDeviceInfo dev;
    if (!create_d3d_device_default(&dev, &e)) return fail(e);
    VideoEncoderConfig vc;
    vc.encoder = input.encoder;
    vc.width = out_w;
    vc.height = out_h;
    vc.fps = input.fps;
    vc.bitrate_kbps = input.bitrate_kbps;
    vc.cqp = input.cqp;
    vc.qp_i = input.qp_i;
    vc.qp_p = input.qp_p;
    vc.gop = input.fps;
    vc.global_header = true;
    VideoEncoder venc;
    if (!venc.open(dev.device.Get(), dev, vc, &e)) return fail("export encoder: " + e);

    std::vector<std::unique_ptr<AacEncoder>> aenc(input.tracks.size());
    for (std::size_t i = 0; i < input.tracks.size(); ++i) {
        aenc[i] = std::make_unique<AacEncoder>();
        if (!aenc[i]->open(sink_channels(input.tracks[i]), sink_channels(input.tracks[i]) == 1 ? 96000 : 192000, &e))
            return fail("export AAC encoder: " + e);
    }

    // Quota check before creating any file: max_bytes must be at least the anticipated partial.
    BoundedFile file;
    if (!file.open(partial, quota, cls, max_bytes, false, &e)) return fail(e);
    Muxer mux;
    AVFormatContext* raw = nullptr;
    int r = avformat_alloc_output_context2(&raw, nullptr, "mp4", nullptr);
    if (r < 0 || !raw) {
        file.close();
        DeleteFileW(partial.c_str());
        return fail("avformat_alloc_output_context2 failed: " + av_error_string(r));
    }
    mux.fmt.reset(raw);
    constexpr int kIoBuf = 65536;
    auto* io_buf = static_cast<std::uint8_t*>(av_malloc(kIoBuf));
    if (!io_buf) {
        file.close();
        DeleteFileW(partial.c_str());
        return fail("av_malloc failed");
    }
    mux.io.file = &file;
    mux.pb = avio_alloc_context(io_buf, kIoBuf, 1, &mux.io, nullptr, io_write, io_seek);
    if (!mux.pb) {
        av_free(io_buf);
        file.close();
        DeleteFileW(partial.c_str());
        return fail("avio_alloc_context failed");
    }
    mux.fmt->pb = mux.pb;
    mux.fmt->flags |= AVFMT_FLAG_CUSTOM_IO;

    auto cleanup_fail = [&](const std::string& msg) {
        // AvFormatPtr frees the custom AVIO buffer and context.
        mux.fmt.reset();
        file.close();
        DeleteFileW(partial.c_str());
        return fail(msg);
    };

    AVStream* vstream = avformat_new_stream(mux.fmt.get(), nullptr);
    if (!vstream) return cleanup_fail("avformat_new_stream failed");
    vstream->time_base = AVRational{1, input.fps};
    vstream->avg_frame_rate = AVRational{input.fps, 1};
    if (!venc.fill_codecpar(vstream->codecpar) || !vstream->codecpar->extradata || vstream->codecpar->extradata_size <= 0) {
        return cleanup_fail("hardware encoder did not provide H.264 extradata for MP4");
    }
    std::vector<AVStream*> astreams(input.tracks.size(), nullptr);
    for (std::size_t i = 0; i < input.tracks.size(); ++i) {
        AVStream* st = avformat_new_stream(mux.fmt.get(), nullptr);
        if (!st) return cleanup_fail("avformat_new_stream failed");
        st->time_base = AVRational{1, 48000};
        if (!aenc[i]->fill_codecpar(st->codecpar) || !st->codecpar->extradata || st->codecpar->extradata_size <= 0) {
            return cleanup_fail("AAC encoder did not provide extradata for MP4");
        }
        astreams[i] = st;
    }
    r = avformat_write_header(mux.fmt.get(), nullptr);
    if (r < 0) return cleanup_fail("avformat_write_header failed: " + av_error_string(r));
    mux.header_written = true;

    ExportOutput result;
    if (!encode_video_pass(input, range, mux, vstream, venc, input.fps, out_w, out_h, &result, &e)) return cleanup_fail(e);
    for (std::size_t i = 0; i < input.tracks.size(); ++i) {
        if (!encode_audio_pass(input.tracks[i], input, range, mux, astreams[i], aenc[i].get(), &result, &e))
            return cleanup_fail(e);
    }
    r = av_write_trailer(mux.fmt.get());
    if (r < 0) return cleanup_fail("av_write_trailer failed: " + av_error_string(r) + " (" + mux.io.error + ")");
    mux.fmt.reset();
    if (!file.seal(&e)) return cleanup_fail("seal: " + e);
    if (!file.flush(&e)) return cleanup_fail("flush: " + e);
    result.output_bytes = file.size();
    file.close();
    result.duration_ms = result.video_frames * 1000 / input.fps;
    if (out) *out = result;
    return true;
}

} // namespace rb
