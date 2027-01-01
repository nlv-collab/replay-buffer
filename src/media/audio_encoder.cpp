#include "media/audio_encoder.h"

#include <algorithm>
#include <chrono>
#include <cstring>

namespace rb {

AacEncoder::~AacEncoder() { close(); }

void AacEncoder::close() {
    frame_.reset();
    pkt_.reset();
    ctx_.reset();
}

bool AacEncoder::open(int channels, int bitrate_bps, std::string* error) {
    close();
    const AVCodec* codec = avcodec_find_encoder_by_name("aac");
    if (!codec) {
        if (error) *error = "FFmpeg AAC encoder is not available";
        return false;
    }
    ctx_.reset(avcodec_alloc_context3(codec));
    if (!ctx_) {
        if (error) *error = "avcodec_alloc_context3(aac) failed";
        return false;
    }
    channels_ = channels == 1 ? 1 : 2;
    ctx_->sample_fmt = AV_SAMPLE_FMT_FLTP;
    ctx_->sample_rate = 48000;
    av_channel_layout_default(&ctx_->ch_layout, channels_);
    ctx_->bit_rate = bitrate_bps;
    ctx_->time_base = AVRational{1, 48000};
    ctx_->strict_std_compliance = FF_COMPLIANCE_NORMAL;
    int ret = avcodec_open2(ctx_.get(), codec, nullptr);
    if (ret < 0) {
        if (error) *error = "avcodec_open2(aac) failed: " + av_error_string(ret);
        close();
        return false;
    }
    frame_size_ = ctx_->frame_size > 0 ? ctx_->frame_size : 1024;
    frame_.reset(av_frame_alloc());
    pkt_.reset(av_packet_alloc());
    if (!frame_ || !pkt_) {
        if (error) *error = "audio frame allocation failed";
        close();
        return false;
    }
    frame_->nb_samples = frame_size_;
    frame_->format = ctx_->sample_fmt;
    frame_->sample_rate = 48000;
    av_channel_layout_copy(&frame_->ch_layout, &ctx_->ch_layout);
    ret = av_frame_get_buffer(frame_.get(), 0);
    if (ret < 0) {
        if (error) *error = "av_frame_get_buffer(audio) failed: " + av_error_string(ret);
        close();
        return false;
    }
    return true;
}

bool AacEncoder::encode(const float* interleaved, int64_t start_sample,
                        std::vector<EncodedAudioPacket>* out, std::string* error) {
    if (!ctx_ || !frame_) {
        if (error) *error = "AAC encoder is not open";
        return false;
    }
    int ret = av_frame_make_writable(frame_.get());
    if (ret < 0) {
        if (error) *error = "av_frame_make_writable(audio) failed: " + av_error_string(ret);
        return false;
    }
    for (int ch = 0; ch < channels_; ++ch) {
        auto* dst = reinterpret_cast<float*>(frame_->data[ch]);
        for (int i = 0; i < frame_size_; ++i) dst[i] = interleaved[i * channels_ + ch];
    }
    frame_->pts = start_sample;
    av_packet_unref(pkt_.get());
    ret = avcodec_send_frame(ctx_.get(), frame_.get());
    if (ret < 0) {
        if (error) *error = "AAC avcodec_send_frame failed: " + av_error_string(ret);
        return false;
    }
    while (true) {
        ret = avcodec_receive_packet(ctx_.get(), pkt_.get());
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) break;
        if (ret < 0) {
            if (error) *error = "AAC avcodec_receive_packet failed: " + av_error_string(ret);
            return false;
        }
        if (out) {
            EncodedAudioPacket p;
            p.data.assign(pkt_->data, pkt_->data + pkt_->size);
            p.pts_samples = pkt_->pts != AV_NOPTS_VALUE ? pkt_->pts : start_sample;
            out->push_back(std::move(p));
        }
        av_packet_unref(pkt_.get());
    }
    return true;
}

bool AacEncoder::fill_codecpar(AVCodecParameters* par) const {
    if (!ctx_ || !par) return false;
    return avcodec_parameters_from_context(par, ctx_.get()) >= 0;
}

bool AacEncoder::flush(std::vector<EncodedAudioPacket>* out, std::string* error) {
    if (!ctx_) return true;
    int ret = avcodec_send_frame(ctx_.get(), nullptr);
    if (ret < 0 && ret != AVERROR_EOF) {
        if (error) *error = "AAC flush failed: " + av_error_string(ret);
        return false;
    }
    while (true) {
        av_packet_unref(pkt_.get());
        ret = avcodec_receive_packet(ctx_.get(), pkt_.get());
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) break;
        if (ret < 0) {
            if (error) *error = "AAC receive_packet failed: " + av_error_string(ret);
            return false;
        }
        if (out) {
            EncodedAudioPacket p;
            p.data.assign(pkt_->data, pkt_->data + pkt_->size);
            p.pts_samples = pkt_->pts != AV_NOPTS_VALUE ? pkt_->pts : 0;
            out->push_back(std::move(p));
        }
    }
    return true;
}

void make_adts_header(std::uint8_t* o, std::size_t payload_size, int channels) {
    const int frame_len = static_cast<int>(payload_size) + 7;
    const int profile = 1;      // AAC-LC (audio object type 2)
    const int sf_index = 3;     // 48000 Hz
    const int ch_cfg = channels == 1 ? 1 : 2;
    o[0] = 0xFF;
    o[1] = 0xF1; // MPEG-4, layer 0, no CRC
    o[2] = static_cast<std::uint8_t>(((profile & 3) << 6) | ((sf_index & 0xF) << 2) | ((ch_cfg >> 2) & 1));
    o[3] = static_cast<std::uint8_t>(((ch_cfg & 3) << 6) | ((frame_len >> 11) & 3));
    o[4] = static_cast<std::uint8_t>((frame_len >> 3) & 0xFF);
    o[5] = static_cast<std::uint8_t>(((frame_len & 7) << 5) | 0x1F);
    o[6] = 0xFC;
}

void AudioTimeline::configure(int channels, WasapiCapture* capture, AacEncoder* encoder) {
    channels_ = channels == 1 ? 1 : 2;
    capture_ = capture;
    encoder_ = encoder;
    origin_set_ = false;
    origin_ = 0;
    pending_.clear();
    pending_start_ = 0;
    encode_pos_ = 0;
    covered_end_ = 0;
    any_block_ = false;
}

void AudioTimeline::set_origin(std::int64_t origin_qpc_100ns) {
    origin_ = origin_qpc_100ns;
    origin_set_ = true;
    pending_.clear();
    pending_start_ = 0;
    encode_pos_ = 0;
    covered_end_ = 0;
    any_block_ = false;
}

std::int64_t AudioTimeline::samples_for_100ns(std::int64_t delta_100ns) const {
    // 48000 samples / 10,000,000 units; round to nearest with 64-bit arithmetic.
    if (delta_100ns >= 0) return (delta_100ns * 48000LL + 5000000LL) / 10000000LL;
    return -((-delta_100ns * 48000LL + 5000000LL) / 10000000LL);
}

void AudioTimeline::drop_consumed() {
    if (pending_.empty()) return;
    const std::int64_t frames = static_cast<std::int64_t>(pending_.size() / channels_);
    const std::int64_t end = pending_start_ + frames;
    if (encode_pos_ >= end) {
        pending_.clear();
        pending_start_ = encode_pos_;
    } else if (encode_pos_ > pending_start_) {
        const std::int64_t skip = encode_pos_ - pending_start_;
        pending_.erase(pending_.begin(), pending_.begin() + static_cast<std::ptrdiff_t>(skip * channels_));
        pending_start_ = encode_pos_;
    }
}

void AudioTimeline::integrate(const AudioBlock& block) {
    if (!origin_set_ || block.frames <= 0 || block.channels != channels_) return;
    const std::int64_t delta = block.qpc_start_100ns - origin_;
    std::int64_t start = (delta >= 0) ? (delta * 48000LL + 5000000LL) / 10000000LL
                                      : -((-delta * 48000LL + 5000000LL) / 10000000LL);
    std::int64_t lead = 0;
    if (start < 0) {
        lead = -start;
        start = 0;
    }
    if (start < encode_pos_) {
        lead += encode_pos_ - start;
        start = encode_pos_;
    }
    std::int64_t frames = block.frames - lead;
    if (frames <= 0) return;
    const float* src = block.interleaved.data() + lead * channels_;

    drop_consumed();
    const bool was_empty = pending_.empty();
    if (was_empty) {
        pending_start_ = start;
    } else if (start < pending_start_) {
        const std::int64_t overlap = pending_start_ - start;
        if (overlap >= frames) return;
        src += overlap * channels_;
        frames -= overlap;
        start = pending_start_;
    }
    const std::int64_t cur_frames = static_cast<std::int64_t>(pending_.size() / channels_);
    const std::int64_t end = pending_start_ + cur_frames;
    if (start > end) {
        if (was_empty) pending_start_ = start;
        else pending_.insert(pending_.end(), static_cast<std::size_t>((start - end) * channels_), 0.0f);
    }
    const std::int64_t offset = start - pending_start_;
    const std::int64_t offset_samples = offset * channels_;
    if (offset_samples >= static_cast<std::int64_t>(pending_.size())) {
        pending_.insert(pending_.end(), static_cast<std::size_t>((offset_samples - pending_.size())), 0.0f);
        pending_.insert(pending_.end(), src, src + frames * channels_);
    } else {
        const std::int64_t existing = static_cast<std::int64_t>(pending_.size()) - offset_samples;
        const std::int64_t copy_frames = std::min(frames, existing / channels_);
        std::memcpy(pending_.data() + offset_samples, src, static_cast<std::size_t>(copy_frames * channels_) * sizeof(float));
        if (frames > copy_frames) {
            const float* rest = src + copy_frames * channels_;
            pending_.insert(pending_.end(), rest, rest + (frames - copy_frames) * channels_);
        }
    }
    const std::int64_t this_end = start + frames;
    if (!any_block_ || this_end > covered_end_) covered_end_ = this_end;
    any_block_ = true;
}

void AudioTimeline::pump(std::int64_t target_samples, int wait_ms, std::vector<EncodedAudioPacket>* out,
                         std::string* error) {
    if (!origin_set_ || !capture_ || !encoder_) return;
    const int frame_size = encoder_->frame_size() > 0 ? encoder_->frame_size() : 1024;
    if (target_samples < 0) target_samples = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
    bool failed = false;
    while (!failed) {
        AudioBlock b;
        while (capture_->pop_block(&b)) {
            integrate(b);
            b = AudioBlock{};
        }
        drop_consumed();
        // Stop once the encoded timeline reaches the requested target sample. The target is a
        // boundary, not a frame count: the last emitted AAC frame may extend past it.
        if (encode_pos_ >= target_samples) break;
        if (wait_ms > 0 && !(any_block_ && covered_end_ >= encode_pos_ + frame_size)) {
            const auto now = std::chrono::steady_clock::now();
            if (now < deadline) {
                const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
                capture_->wait_any(static_cast<int>(std::max<long long>(1, std::min<long long>(rem, 10))));
                continue;
            }
            // Deadline expired: fall through to silence filling for whatever is still missing.
            wait_ms = 0;
        }
        // Build one frame at encode_pos_ (silence where no captured samples cover it).
        frame_buf_.assign(static_cast<std::size_t>(frame_size) * channels_, 0.0f);
        if (!pending_.empty() && pending_start_ <= encode_pos_) {
            const std::int64_t off_frames = encode_pos_ - pending_start_;
            const std::int64_t avail_frames = static_cast<std::int64_t>(pending_.size() / channels_) - off_frames;
            const int copy = static_cast<int>(std::min<std::int64_t>(frame_size, std::max<std::int64_t>(0, avail_frames)));
            if (copy > 0) {
                std::memcpy(frame_buf_.data(), pending_.data() + off_frames * channels_,
                            static_cast<std::size_t>(copy * channels_) * sizeof(float));
            }
        }
        const std::int64_t frame_pts = encode_pos_;
        if (!encoder_->encode(frame_buf_.data(), frame_pts, out, error)) {
            failed = true;
            break;
        }
        encode_pos_ += frame_size;
        drop_consumed();
    }
}

} // namespace rb
