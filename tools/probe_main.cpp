#include "media/d3d11_util.h"
#include "media/ffmpeg_util.h"
#include "media/screen_capture.h"
#include "media/video_encoder.h"

#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

int main() {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    HMONITOR mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    rb::D3dDeviceInfo info;
    std::string err;
    if (!rb::create_d3d_device_for_monitor(mon, &info, &err)) {
        std::printf("device error: %s\n", err.c_str());
        return 2;
    }
    std::wprintf(L"adapter: %s (vendor %04x device %04x)\n", info.adapter_name.c_str(), info.vendor_id, info.device_id);
    std::printf("HDR monitor: %s\n", rb::monitor_is_hdr(mon) ? "yes" : "no");

    rb::Nv12Converter conv;
    if (!conv.init(info.device.Get(), info.context.Get(), 1920, 1080, 1920, 1080, 4, &err)) {
        std::printf("converter error: %s\n", err.c_str());
        return 3;
    }
    std::printf("NV12 converter: ok\n");

    for (const char* codec_name : {"h264_nvenc", "h264_amf", "h264_qsv"}) {
        const AVCodec* c = avcodec_find_encoder_by_name(codec_name);
        if (!c) { std::printf("%s missing\n", codec_name); continue; }
        for (int i = 0;; ++i) {
            const AVCodecHWConfig* hc = avcodec_get_hw_config(c, i);
            if (!hc) break;
            std::printf("  %s hwcfg[%d]: pix_fmt=%s device=%s methods=0x%x\n", codec_name, i,
                        av_get_pix_fmt_name(hc->pix_fmt), av_hwdevice_get_type_name(hc->device_type), hc->methods);
        }
    }
    av_log_set_level(AV_LOG_WARNING);
    auto results = rb::probe_hardware_encoders(info.device.Get(), info);
    for (const auto& r : results) {
        std::printf("%-12s config=%d open=%d encode=%d forced_idr=%d  %s\n", r.encoder.c_str(), r.config_ok,
                    r.open_ok, r.encode_ok, r.forced_idr_ok, r.detail.c_str());
    }

    rb::ScreenCapture capture;
    err.clear();
    if (!capture.init(mon, info.device.Get(), info.context.Get(), &err)) {
        std::printf("capture init failed: %s\n", err.c_str());
        return 4;
    }
    if (!capture.start(&err)) {
        std::printf("capture start failed: %s\n", err.c_str());
        return 5;
    }
    Microsoft::WRL::ComPtr<ID3D11Texture2D> frame_tex;
    UINT cw = 0, ch = 0;
    std::int64_t cqpc = 0;
    bool have = false;
    for (int i = 0; i < 300 && !have; ++i) {
        have = capture.latest(&frame_tex, &cw, &ch, &cqpc);
        if (!have) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::printf("capture backend=%s frame=%d %ux%u lost=%d\n", capture.backend_name().c_str(), have ? 1 : 0, cw, ch,
                capture.lost() ? 1 : 0);
    if (!have) return 6;

    rb::VideoEncoderConfig vc;
    vc.width = 1920;
    vc.height = 1080;
    vc.fps = 60;
    rb::VideoEncoder enc;
    err.clear();
    if (!enc.open(info.device.Get(), info, vc, &err)) {
        std::printf("encoder open failed: %s\n", err.c_str());
        return 7;
    }
    rb::Nv12Converter cap_conv;
    if (!cap_conv.init(info.device.Get(), info.context.Get(), static_cast<int>(cw), static_cast<int>(ch), vc.width,
                       vc.height, 8, &err)) {
        std::printf("capture converter init failed: %s\n", err.c_str());
        return 8;
    }
    int packets = 0, idr_packets = 0;
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 120; ++i) {
        auto target = t0 + std::chrono::microseconds(static_cast<long long>(i) * 1000000 / vc.fps);
        std::this_thread::sleep_until(target);
        if (!capture.latest(&frame_tex, &cw, &ch, &cqpc)) continue;
        auto frame = enc.acquire_frame(&err);
        if (!frame) { std::printf("acquire failed: %s\n", err.c_str()); break; }
        if (!cap_conv.convert(frame_tex.Get(), static_cast<UINT>(i % 8), &err)) {
            std::printf("convert failed: %s\n", err.c_str());
            break;
        }
        // D3D11VA pool textures lack RENDER_TARGET bind, so a video processor cannot target them
        // directly. Copy the already-converted NV12 surface into the encoder frame on the GPU.
        auto* enc_tex = reinterpret_cast<ID3D11Texture2D*>(frame->data[0]);
        auto enc_slice = static_cast<UINT>(reinterpret_cast<std::uintptr_t>(frame->data[1]));
        D3D11_TEXTURE2D_DESC ed{};
        enc_tex->GetDesc(&ed);
        if (ed.ArraySize > 1) {
            info.context->CopySubresourceRegion(enc_tex, D3D11CalcSubresource(0, enc_slice, ed.MipLevels), 0, 0, 0,
                                                cap_conv.texture(static_cast<UINT>(i % 8)), 0, nullptr);
        } else {
            info.context->CopyResource(enc_tex, cap_conv.texture(static_cast<UINT>(i % 8)));
        }
        std::vector<rb::EncodedPacket> out;
        if (!enc.submit_frame(std::move(frame), i, i == 0, &out, &err)) {
            std::printf("submit failed: %s\n", err.c_str());
            break;
        }
        for (const auto& p : out) {
            ++packets;
            if (p.idr) ++idr_packets;
        }
    }
    {
        std::vector<rb::EncodedPacket> out;
        if (enc.flush(&out, &err)) packets += static_cast<int>(out.size());
    }
    std::printf("capture encode: backend=%s packets=%d idr=%d lost=%d\n", capture.backend_name().c_str(), packets,
                idr_packets, capture.lost() ? 1 : 0);
    capture.stop();
    return 0;
}
