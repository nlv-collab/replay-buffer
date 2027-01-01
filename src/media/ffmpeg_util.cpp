#include "media/ffmpeg_util.h"

extern "C" {
#include <libavutil/hwcontext_d3d11va.h>
}

namespace rb {

std::string av_error_string(int err) {
    char buf[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(err, buf, sizeof(buf));
    return std::string(buf);
}

void AvFormatDeleter::operator()(AVFormatContext* c) const {
    if (!c) return;
    if (c->pb) {
        if (c->flags & AVFMT_FLAG_CUSTOM_IO) {
            av_freep(&c->pb->buffer);
            avio_context_free(&c->pb);
        } else {
            // Closes the underlying file handle as well as freeing the AVIO context.
            avio_closep(&c->pb);
        }
    }
    avformat_free_context(c);
}

AVBufferRef* make_d3d11va_device_ctx(ID3D11Device* device, std::string* error) {
    if (!device) {
        if (error) *error = "null D3D11 device";
        return nullptr;
    }
    AVBufferRef* ref = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
    if (!ref) {
        if (error) *error = "av_hwdevice_ctx_alloc failed";
        return nullptr;
    }
    auto* devctx = reinterpret_cast<AVHWDeviceContext*>(ref->data);
    auto* hw = reinterpret_cast<AVD3D11VADeviceContext*>(devctx->hwctx);
    hw->device = device;
    device->AddRef();
    int r = av_hwdevice_ctx_init(ref);
    if (r < 0) {
        if (error) *error = "av_hwdevice_ctx_init: " + av_error_string(r);
        av_buffer_unref(&ref);
        return nullptr;
    }
    return ref;
}

} // namespace rb
