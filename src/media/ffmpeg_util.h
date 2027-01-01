#pragma once

// Small RAII helpers over the FFmpeg C API used by capture and export.
// No owning raw pointers leak outside these wrappers.

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libavutil/time.h>
#include <libavutil/timecode.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include <d3d11.h>
#include <wrl/client.h>

#include <memory>
#include <string>

namespace rb {

std::string av_error_string(int err);

struct AvFrameDeleter {
    void operator()(AVFrame* f) const { av_frame_free(&f); }
};
struct AvPacketDeleter {
    void operator()(AVPacket* p) const { av_packet_free(&p); }
};
struct AvCodecCtxDeleter {
    void operator()(AVCodecContext* c) const { avcodec_free_context(&c); }
};
struct AvFormatDeleter {
    void operator()(AVFormatContext* c) const;
};
struct AvBufferRefDeleter {
    void operator()(AVBufferRef* b) const { av_buffer_unref(&b); }
};
struct SwrDeleter {
    void operator()(SwrContext* s) const { swr_free(&s); }
};

using AvFramePtr = std::unique_ptr<AVFrame, AvFrameDeleter>;
using AvPacketPtr = std::unique_ptr<AVPacket, AvPacketDeleter>;
using AvCodecCtxPtr = std::unique_ptr<AVCodecContext, AvCodecCtxDeleter>;
using AvFormatPtr = std::unique_ptr<AVFormatContext, AvFormatDeleter>;
using AvBufferRefPtr = std::unique_ptr<AVBufferRef, AvBufferRefDeleter>;
using SwrPtr = std::unique_ptr<SwrContext, SwrDeleter>;

inline AvFramePtr make_frame() { return AvFramePtr(av_frame_alloc()); }
inline AvPacketPtr make_packet() { return AvPacketPtr(av_packet_alloc()); }

// Hardware device context bound to an existing D3D11 device.
AVBufferRef* make_d3d11va_device_ctx(ID3D11Device* device, std::string* error);

} // namespace rb
