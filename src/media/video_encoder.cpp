#include "media/video_encoder.h"

#include <algorithm>
#include <cstring>

namespace rb {

using Microsoft::WRL::ComPtr;

namespace {

std::vector<std::string> candidate_encoders(const D3dDeviceInfo& info, const std::string& requested) {
    if (requested == "nvenc") return {"h264_nvenc"};
    if (requested == "amf") return {"h264_amf"};
    if (requested == "qsv") return {"h264_qsv"};
    // Same adapter by default: NVIDIA -> NVENC, AMD -> AMF, Intel -> QSV.
    if (info.vendor_id == 0x10de) return {"h264_nvenc", "h264_amf", "h264_qsv"};
    if (info.vendor_id == 0x1002) return {"h264_amf", "h264_nvenc", "h264_qsv"};
    if (info.vendor_id == 0x8086) return {"h264_qsv", "h264_nvenc", "h264_amf"};
    return {"h264_nvenc", "h264_amf", "h264_qsv"};
}

std::string short_name(const std::string& codec_name) {
    if (codec_name == "h264_nvenc") return "nvenc";
    if (codec_name == "h264_amf") return "amf";
    if (codec_name == "h264_qsv") return "qsv";
    return codec_name;
}

bool open_impl(ID3D11Device* device, const D3dDeviceInfo& info, const VideoEncoderConfig& cfg,
               const std::string& requested, AvCodecCtxPtr* out_ctx, AvBufferRefPtr* out_dev,
               AvBufferRefPtr* out_frames, AvPacketPtr* out_pkt, std::string* out_name,
               std::string* error) {
    const AVCodec* codec = avcodec_find_encoder_by_name(requested.c_str());
    if (!codec) {
        if (error) *error = requested + ": encoder is not present in this FFmpeg build";
        return false;
    }

    enum AVPixelFormat chosen = AV_PIX_FMT_NONE;
    for (int i = 0;; ++i) {
        const AVCodecHWConfig* c = avcodec_get_hw_config(codec, i);
        if (!c) break;
        if ((c->methods & (AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX | AV_CODEC_HW_CONFIG_METHOD_HW_FRAMES_CTX)) &&
            c->device_type == AV_HWDEVICE_TYPE_D3D11VA && c->pix_fmt == AV_PIX_FMT_D3D11) {
            if (requested == "h264_qsv") continue; // QSV needs its own child device context
            chosen = c->pix_fmt;
            break;
        }
    }
    if (chosen != AV_PIX_FMT_D3D11) {
        if (error) *error = requested + ": no hardware D3D11 input path in this build";
        return false;
    }

    AvCodecCtxPtr ctx(avcodec_alloc_context3(codec));
    if (!ctx) {
        if (error) *error = "avcodec_alloc_context3 failed";
        return false;
    }
    ctx->width = cfg.width;
    ctx->height = cfg.height;
    ctx->time_base = AVRational{1, cfg.fps};
    ctx->framerate = AVRational{cfg.fps, 1};
    ctx->pix_fmt = AV_PIX_FMT_D3D11;
    ctx->gop_size = cfg.gop > 0 ? cfg.gop : cfg.fps;
    ctx->max_b_frames = 0;
    ctx->profile = AV_PROFILE_H264_HIGH;
    ctx->flags |= AV_CODEC_FLAG_CLOSED_GOP;
    if (cfg.cqp) ctx->bit_rate = 0;
    else {
        ctx->bit_rate = static_cast<int64_t>(cfg.bitrate_kbps) * 1000;
        ctx->rc_max_rate = ctx->bit_rate;
        ctx->rc_buffer_size = static_cast<int>(ctx->bit_rate * 2);
    }

    AVBufferRef* dev = make_d3d11va_device_ctx(device, error);
    if (!dev) return false;
    AvBufferRefPtr dev_ref(dev);
    ctx->hw_device_ctx = av_buffer_ref(dev_ref.get());
    if (!ctx->hw_device_ctx) {
        if (error) *error = "failed to reference hardware device context";
        return false;
    }

    AVDictionary* options = nullptr;
    av_dict_set(&options, "bf", "0", 0);
    av_dict_set(&options, "forced_idr", "1", 0);
    av_dict_set(&options, "forced-idr", "1", 0);
    av_dict_set(&options, "profile", "high", 0);
    av_dict_set(&options, "g", std::to_string(ctx->gop_size).c_str(), 0);

    if (requested == "h264_amf") {
        av_dict_set(&options, "usage", "lowlatency", 0);
        av_dict_set(&options, "quality", "speed", 0);
        av_dict_set(&options, "latency", "1", 0);
        av_dict_set(&options, "async_depth", "1", 0);
        av_dict_set(&options, "filler_data", "0", 0);
        if (cfg.cqp) {
            av_dict_set(&options, "rc", "cqp", 0);
            av_dict_set(&options, "qp_i", std::to_string(cfg.qp_i).c_str(), 0);
            av_dict_set(&options, "qp_p", std::to_string(cfg.qp_p).c_str(), 0);
            av_dict_set(&options, "qp_b", std::to_string(cfg.qp_p).c_str(), 0);
        } else {
            av_dict_set(&options, "rc", "cbr", 0);
            av_dict_set(&options, "enforce_hrd", "1", 0);
        }
    } else if (requested == "h264_nvenc") {
        av_dict_set(&options, "preset", "p1", 0);
        av_dict_set(&options, "tune", "ll", 0);
        av_dict_set(&options, "zerolatency", "1", 0);
        av_dict_set(&options, "b_adapt", "0", 0);
        av_dict_set(&options, "rc-lookahead", "0", 0);
        av_dict_set(&options, "delay", "0", 0);
        av_dict_set(&options, "cbr", "1", 0);
        if (cfg.cqp) {
            av_dict_set(&options, "rc", "constqp", 0);
            av_dict_set(&options, "qp", std::to_string(cfg.qp_p).c_str(), 0);
            av_dict_set(&options, "init_qpI", std::to_string(cfg.qp_i).c_str(), 0);
            av_dict_set(&options, "init_qpP", std::to_string(cfg.qp_p).c_str(), 0);
        } else {
            av_dict_set(&options, "rc", "cbr", 0);
        }
    } else if (requested == "h264_qsv") {
        av_dict_set(&options, "preset", "veryfast", 0);
        av_dict_set(&options, "look_ahead", "0", 0);
    }
    AVBufferRef* frames = av_hwframe_ctx_alloc(dev_ref.get());
    if (!frames) {
        if (error) *error = "av_hwframe_ctx_alloc failed";
        return false;
    }
    AvBufferRefPtr frames_ref(frames);
    auto* fc = reinterpret_cast<AVHWFramesContext*>(frames_ref->data);
    fc->format = AV_PIX_FMT_D3D11;
    fc->sw_format = AV_PIX_FMT_NV12;
    fc->width = cfg.width;
    fc->height = cfg.height;
    fc->initial_pool_size = 0;
    int r = av_hwframe_ctx_init(frames_ref.get());
    if (r < 0) {
        if (error) *error = "av_hwframe_ctx_init: " + av_error_string(r);
        return false;
    }
    ctx->hw_frames_ctx = av_buffer_ref(frames_ref.get());
    if (!ctx->hw_frames_ctx) {
        if (error) *error = "failed to attach hw frames context";
        return false;
    }

    if (cfg.global_header) ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    r = avcodec_open2(ctx.get(), codec, &options);
    if (options) {
        av_dict_free(&options);
    }
    if (r < 0) {
        if (error) *error = requested + ": avcodec_open2: " + av_error_string(r);
        return false;
    }

    *out_ctx = std::move(ctx);
    *out_dev = std::move(dev_ref);
    *out_frames = std::move(frames_ref);
    *out_pkt = make_packet();
    *out_name = short_name(requested);
    return true;
}

} // namespace

bool is_idr_h264(const std::uint8_t* data, std::size_t size) {
    // Annex B scan for NAL unit type 5 (IDR slice).
    if (!data) return false;
    for (std::size_t i = 0; i + 4 < size; ++i) {
        std::size_t p = i;
        if (data[p] == 0 && data[p + 1] == 0 && data[p + 2] == 1) {
            p += 3;
        } else if (data[p] == 0 && data[p + 1] == 0 && data[p + 2] == 0 && data[p + 3] == 1) {
            p += 4;
        } else {
            continue;
        }
        if (p < size && (data[p] & 0x1f) == 5) return true;
        i = p;
    }
    return false;
}

VideoEncoder::~VideoEncoder() { close(); }

void VideoEncoder::close() {
    ctx_.reset();
    frames_ctx_.reset();
    device_ctx_.reset();
    frame_.reset();
    packet_.reset();
    opened_ = false;
}

bool VideoEncoder::open(ID3D11Device* device, const D3dDeviceInfo& info, const VideoEncoderConfig& cfg,
                        std::string* error) {
    close();
    cfg_ = cfg;
    std::string last_error;
    for (const auto& candidate : candidate_encoders(info, cfg.encoder)) {
        std::string e;
        if (open_impl(device, info, cfg, candidate, &ctx_, &device_ctx_, &frames_ctx_, &packet_, &name_, &e)) {
            frame_ = make_frame();
            if (!frame_) {
                close();
                if (error) *error = "av_frame_alloc failed";
                return false;
            }
            frame_->format = AV_PIX_FMT_D3D11;
            frame_->width = cfg.width;
            frame_->height = cfg.height;
            frame_->hw_frames_ctx = av_buffer_ref(frames_ctx_.get());
            if (!frame_->hw_frames_ctx) {
                close();
                if (error) *error = "failed to attach hw frames context";
                return false;
            }
            last_pts_ = 0;
            opened_ = true;
            return true;
        }
        last_error = e;
        if (cfg.encoder != "auto") break;
    }
    if (error) *error = last_error.empty() ? "no hardware H.264 encoder available for this adapter" : last_error;
    return false;
}

bool VideoEncoder::drain(std::vector<EncodedPacket>* out, std::string* error) {
    for (;;) {
        av_packet_unref(packet_.get());
        int r = avcodec_receive_packet(ctx_.get(), packet_.get());
        if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return true;
        if (r < 0) {
            if (error) *error = name_ + ": avcodec_receive_packet: " + av_error_string(r);
            return false;
        }
        if (out) {
            EncodedPacket p;
            p.data.assign(packet_->data, packet_->data + packet_->size);
            p.pts = packet_->pts;
            p.dts = packet_->dts;
            p.key = (packet_->flags & AV_PKT_FLAG_KEY) != 0;
            p.idr = is_idr_h264(p.data.data(), p.data.size());
            out->push_back(std::move(p));
        }
    }
}

AvFramePtr VideoEncoder::acquire_frame(std::string* error) {
    if (!opened_) {
        if (error) *error = "video encoder is not open";
        return nullptr;
    }
    AvFramePtr f = make_frame();
    int r = av_hwframe_get_buffer(frames_ctx_.get(), f.get(), 0);
    if (r < 0) {
        if (error) *error = name_ + ": av_hwframe_get_buffer: " + av_error_string(r);
        return nullptr;
    }
    return f;
}

bool VideoEncoder::submit_frame(AvFramePtr frame, std::int64_t pts, bool force_idr, std::vector<EncodedPacket>* out,
                                std::string* error) {
    if (!opened_ || !frame) {
        if (error) *error = "video encoder is not open";
        return false;
    }
    frame->pts = pts;
    frame->duration = 1;
    // Request a real IDR at every GOP boundary; the bitstream is still checked with is_idr_h264
    // after encoding, so a backend that emits an ordinary I-frame will not be mistaken for IDR.
    const int64_t gop = ctx_->gop_size > 0 ? ctx_->gop_size : ctx_->framerate.num;
    const bool key = force_idr || (gop > 0 && pts % gop == 0);
    frame->pict_type = key ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
    frame->flags = 0;
    int r = avcodec_send_frame(ctx_.get(), frame.get());
    if (r < 0) {
        if (error) *error = name_ + ": avcodec_send_frame: " + av_error_string(r);
        return false;
    }
    last_pts_ = pts;
    return drain(out, error);
}

bool VideoEncoder::fill_codecpar(AVCodecParameters* par) const {
    if (!ctx_ || !par) return false;
    return avcodec_parameters_from_context(par, ctx_.get()) >= 0;
}

bool VideoEncoder::flush(std::vector<EncodedPacket>* out, std::string* error) {
    if (!opened_) return true;
    int r = avcodec_send_frame(ctx_.get(), nullptr);
    if (r < 0 && r != AVERROR_EOF) {
        if (error) *error = name_ + ": avcodec_send_frame(NULL): " + av_error_string(r);
        return false;
    }
    return drain(out, error);
}

std::vector<EncoderProbeResult> probe_hardware_encoders(ID3D11Device* device, const D3dDeviceInfo& info) {
    std::vector<EncoderProbeResult> results;
    for (const std::string name : {"h264_nvenc", "h264_amf", "h264_qsv"}) {
        EncoderProbeResult res;
        res.encoder = name;
        VideoEncoderConfig cfg;
        cfg.encoder = name;
        cfg.width = 640;
        cfg.height = 360;
        cfg.fps = 30;
        cfg.bitrate_kbps = 4000;
        cfg.gop = 30;
        VideoEncoder enc;
        std::string e;
        if (!enc.open(device, info, cfg, &e)) {
            res.detail = e;
            results.push_back(res);
            continue;
        }
        res.config_ok = true;
        res.open_ok = true;
        std::vector<EncodedPacket> packets;
        bool ok = true;
        for (std::int64_t i = 0; i < 2 && ok; ++i) {
            AvFramePtr f = enc.acquire_frame(&e);
            if (!f) { ok = false; break; }
            ok = enc.submit_frame(std::move(f), i, true, &packets, &e);
        }
        if (!ok) {
            res.detail = e;
            results.push_back(res);
            continue;
        }
        if (!enc.flush(&packets, &e)) {
            res.detail = e;
            results.push_back(res);
            continue;
        }
        res.encode_ok = !packets.empty();
        for (const auto& p : packets) res.forced_idr_ok |= p.idr;
        res.detail = "packets=" + std::to_string(packets.size()) + (res.forced_idr_ok ? " idr=yes" : " idr=no");
        results.push_back(res);
    }
    return results;
}

} // namespace rb
