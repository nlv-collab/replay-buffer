#pragma once

#include "media/ffmpeg_util.h"
#include "media/wasapi_capture.h"

#include <cstdint>
#include <string>
#include <vector>

namespace rb {

struct EncodedAudioPacket {
    std::vector<std::uint8_t> data; // raw AAC access unit (without ADTS)
    std::int64_t pts_samples = 0;   // presentation start, 48 kHz sample frames from session origin
};

class AacEncoder {
public:
    AacEncoder() = default;
    ~AacEncoder();
    AacEncoder(AacEncoder&&) noexcept = default;
    AacEncoder& operator=(AacEncoder&&) noexcept = default;
    AacEncoder(const AacEncoder&) = delete;
    AacEncoder& operator=(const AacEncoder&) = delete;

    bool open(int channels, int bitrate_bps, std::string* error);
    void close();
    bool valid() const noexcept { return ctx_ != nullptr; }
    int frame_size() const noexcept { return frame_size_; }
    int channels() const noexcept { return channels_; }

    // PCM is interleaved float32, exactly frame_size() sample frames.
    bool encode(const float* interleaved, int64_t start_sample, std::vector<EncodedAudioPacket>* out,
                std::string* error);
    bool fill_codecpar(AVCodecParameters* par) const;
    bool flush(std::vector<EncodedAudioPacket>* out, std::string* error);

private:
    AvCodecCtxPtr ctx_;
    AvFramePtr frame_;
    AvPacketPtr pkt_;
    int channels_ = 2;
    int frame_size_ = 1024;
};

// Builds a 7-byte ADTS header (AAC-LC, 48 kHz) for one raw access unit.
void make_adts_header(std::uint8_t* out7, std::size_t payload_size, int channels);

// Places independently timestamped 48 kHz capture blocks onto the master sample timeline
// (sample index relative to origin_qpc), fills gaps/disconnects with discrete silence and feeds
// a continuous AAC encoder without resetting it at segment boundaries.
class AudioTimeline {
public:
    AudioTimeline() = default;
    void configure(int channels, WasapiCapture* capture, AacEncoder* encoder);

    // Origin of the master timeline (QPC of the first valid video frame). Blocks before the
    // origin are discarded; audio arriving early stays queued in the capture until then.
    void set_origin(std::int64_t origin_qpc_100ns);
    bool has_origin() const noexcept { return origin_set_; }
    int sample_rate() const { return 48000; }
    int channels() const { return channels_; }

    // Extends the encoded audio timeline up to target_samples (absolute sample index from origin).
    // If wait_ms > 0 and captured blocks do not cover the target yet, waits up to wait_ms for them;
    // whatever is still missing when the deadline expires becomes silence.
    void pump(std::int64_t target_samples, int wait_ms, std::vector<EncodedAudioPacket>* out, std::string* error);

    // Absolute sample index that the next encoded AAC frame will start at.
    std::int64_t encoded_until() const noexcept { return encode_pos_; }
    std::int64_t samples_for_100ns(std::int64_t delta_100ns) const;

private:
    void integrate(const AudioBlock& block);
    void drop_consumed();

    int channels_ = 2;
    WasapiCapture* capture_ = nullptr;
    AacEncoder* encoder_ = nullptr;
    bool origin_set_ = false;
    std::int64_t origin_ = 0;
    std::vector<float> pending_; // interleaved samples starting at pending_start_
    std::int64_t pending_start_ = 0; // absolute sample index
    std::int64_t encode_pos_ = 0;
    std::int64_t covered_end_ = 0; // highest absolute sample end seen in captured blocks since origin
    bool any_block_ = false;
    std::vector<float> frame_buf_;
};

} // namespace rb
