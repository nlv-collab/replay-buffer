#pragma once

#include "media/ffmpeg_util.h"
#include "media/d3d11_util.h"

#include <cstdint>
#include <string>
#include <vector>

namespace rb {

struct VideoEncoderConfig {
    std::string encoder = "auto"; // auto | nvenc | amf | qsv
    int width = 1920;
    int height = 1080;
    int fps = 60;
    int bitrate_kbps = 20000;
    bool cqp = false;
    int qp_i = 20;
    int qp_p = 22;
    int gop = 0; // 0 => fps
    bool global_header = false; // export: carry SPS/PPS in extradata, not in packets
};

struct EncodedPacket {
    std::vector<std::uint8_t> data;
    std::int64_t pts = 0;
    std::int64_t dts = 0;
    bool key = false;
    bool idr = false;
};

struct EncoderProbeResult {
    std::string encoder;
    bool config_ok = false;
    bool open_ok = false;
    bool encode_ok = false;
    bool forced_idr_ok = false;
    std::string detail;
};

bool is_idr_h264(const std::uint8_t* data, std::size_t size);
std::vector<EncoderProbeResult> probe_hardware_encoders(ID3D11Device* device, const D3dDeviceInfo& info);

// H.264 High, NV12 8-bit, no B-frames, closed GOP, hardware frames only.
// Frames are submitted as slices of an NV12 texture array already on the GPU.
class VideoEncoder {
public:
    VideoEncoder() = default;
    ~VideoEncoder();
    VideoEncoder(const VideoEncoder&) = delete;
    VideoEncoder& operator=(const VideoEncoder&) = delete;

    bool open(ID3D11Device* device, const D3dDeviceInfo& info, const VideoEncoderConfig& cfg, std::string* error);
    void close();
    bool valid() const noexcept { return ctx_ != nullptr; }

    // Frames are taken from the encoder's own D3D11/NV12 hardware pool, filled on the GPU by
    // Nv12Converter::convert_to and submitted back with the same buffer.
    AvFramePtr acquire_frame(std::string* error);
    bool submit_frame(AvFramePtr frame, std::int64_t pts, bool force_idr, std::vector<EncodedPacket>* out,
                      std::string* error);
    bool flush(std::vector<EncodedPacket>* out, std::string* error);
    bool fill_codecpar(AVCodecParameters* par) const;

    const std::string& name() const noexcept { return name_; }
    int fps() const noexcept { return cfg_.fps; }
    int width() const noexcept { return cfg_.width; }
    int height() const noexcept { return cfg_.height; }

private:
    bool drain(std::vector<EncodedPacket>* out, std::string* error);
    VideoEncoderConfig cfg_;
    std::string name_;
    AvCodecCtxPtr ctx_;
    AvBufferRefPtr device_ctx_;
    AvBufferRefPtr frames_ctx_;
    AvFramePtr frame_;
    AvPacketPtr packet_;
    std::int64_t last_pts_ = 0;
    bool opened_ = false;
};

} // namespace rb
