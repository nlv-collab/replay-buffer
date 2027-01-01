#include "media/d3d11_util.h"

#include <d3dcompiler.h>
#include <dxgi1_6.h>

#include <algorithm>
#include <cstring>

namespace rb {

using Microsoft::WRL::ComPtr;

namespace {

bool create_on_adapter(IDXGIAdapter1* adapter, D3dDeviceInfo* out, std::string* error) {
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL selected{};
    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    HRESULT hr = D3D11CreateDevice(adapter, adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
                                   nullptr, flags, levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
                                   &out->device, &selected, &out->context);
    if (FAILED(hr)) {
        if (error) *error = "D3D11CreateDevice failed: " + std::to_string(static_cast<long>(hr));
        return false;
    }
    out->adapter = adapter;
    if (adapter) {
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(adapter->GetDesc1(&desc))) {
            out->luid = desc.AdapterLuid;
            out->adapter_name = desc.Description;
            out->vendor_id = desc.VendorId;
            out->device_id = desc.DeviceId;
        }
    }
    return true;
}

} // namespace

bool create_d3d_device_for_monitor(HMONITOR monitor, D3dDeviceInfo* out, std::string* error) {
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        if (error) *error = "CreateDXGIFactory1 failed";
        return false;
    }
    for (UINT ai = 0;; ++ai) {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(ai, &adapter) == DXGI_ERROR_NOT_FOUND) break;
        for (UINT oi = 0;; ++oi) {
            Microsoft::WRL::ComPtr<IDXGIOutput> output;
            if (adapter->EnumOutputs(oi, &output) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_OUTPUT_DESC od{};
            if (SUCCEEDED(output->GetDesc(&od)) && od.Monitor == monitor) {
                return create_on_adapter(adapter.Get(), out, error);
            }
        }
    }
    if (error) *error = "no DXGI adapter owns the selected monitor";
    return false;
}

bool create_d3d_device_default(D3dDeviceInfo* out, std::string* error) {
    return create_on_adapter(nullptr, out, error);
}

bool monitor_is_hdr(HMONITOR monitor) {
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;
    for (UINT ai = 0;; ++ai) {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(ai, &adapter) == DXGI_ERROR_NOT_FOUND) break;
        for (UINT oi = 0;; ++oi) {
            Microsoft::WRL::ComPtr<IDXGIOutput> output;
            if (adapter->EnumOutputs(oi, &output) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_OUTPUT_DESC od{};
            if (FAILED(output->GetDesc(&od)) || od.Monitor != monitor) continue;
            Microsoft::WRL::ComPtr<IDXGIOutput6> out6;
            if (SUCCEEDED(output.As(&out6))) {
                DXGI_OUTPUT_DESC1 d{};
                if (SUCCEEDED(out6->GetDesc1(&d))) {
                    return d.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
                           d.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 ||
                           d.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P2020;
                }
            }
            return false;
        }
    }
    return false;
}

bool Nv12Converter::init(ID3D11Device* device, ID3D11DeviceContext* context, UINT src_w, UINT src_h,
                         UINT dst_w, UINT dst_h, UINT surfaces, std::string* error) {
    shutdown();
    device_ = device;
    context_ = context;
    src_w_ = src_w;
    src_h_ = src_h;
    dst_w_ = dst_w;
    dst_h_ = dst_h;
    surfaces_ = std::max<UINT>(1, surfaces);

    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&video_device_))) ||
        FAILED(context->QueryInterface(IID_PPV_ARGS(&video_context_)))) {
        if (error) *error = "ID3D11VideoDevice/Context unavailable";
        return false;
    }
    UINT support = 0;
    device->CheckFormatSupport(DXGI_FORMAT_NV12, &support);
    if (!(support & D3D11_FORMAT_SUPPORT_VIDEO_PROCESSOR_OUTPUT)) {
        if (error) *error = "NV12 video processor output is not supported by this GPU";
        return false;
    }

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
    cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    cd.InputWidth = src_w;
    cd.InputHeight = src_h;
    cd.OutputWidth = dst_w;
    cd.OutputHeight = dst_h;
    cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    if (FAILED(video_device_->CreateVideoProcessorEnumerator(&cd, &enumerator_)) ||
        FAILED(video_device_->CreateVideoProcessor(enumerator_.Get(), 0, &processor_))) {
        if (error) *error = "failed to create D3D11 video processor for NV12 conversion";
        return false;
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = dst_w;
    td.Height = dst_h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_NV12;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    for (UINT i = 0; i < surfaces_; ++i) {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
        HRESULT hr = device->CreateTexture2D(&td, nullptr, &tex);
        if (FAILED(hr)) {
            if (error) *error = "failed to create NV12 texture: " + std::to_string(static_cast<long>(hr));
            shutdown();
            return false;
        }
        outputs_.push_back(std::move(tex));
    }
    return true;
}

void Nv12Converter::shutdown() {
    processor_.Reset();
    enumerator_.Reset();
    outputs_.clear();
    video_context_.Reset();
    video_device_.Reset();
    context_.Reset();
    device_.Reset();
}

bool Nv12Converter::convert_to(ID3D11Texture2D* dst, UINT dst_slice, ID3D11Texture2D* src, std::string* error) {
    if (!src || !dst || !processor_) {
        if (error) *error = "converter not initialised or invalid surface";
        return false;
    }

    ComPtr<ID3D11VideoProcessorInputView> input;
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC idesc{};
    idesc.FourCC = 0;
    idesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    idesc.Texture2D.MipSlice = 0;
    idesc.Texture2D.ArraySlice = 0;
    HRESULT hr = video_device_->CreateVideoProcessorInputView(src, enumerator_.Get(), &idesc, &input);
    if (FAILED(hr)) {
        if (error) *error = "CreateVideoProcessorInputView failed: " + std::to_string(static_cast<long>(hr));
        return false;
    }

    D3D11_TEXTURE2D_DESC dst_desc{};
    dst->GetDesc(&dst_desc);
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC odesc{};
    if (dst_desc.ArraySize > 1) {
        odesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2DARRAY;
        odesc.Texture2DArray.MipSlice = 0;
        odesc.Texture2DArray.FirstArraySlice = dst_slice;
        odesc.Texture2DArray.ArraySize = 1;
    } else {
        odesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        odesc.Texture2D.MipSlice = 0;
    }
    ComPtr<ID3D11VideoProcessorOutputView> output;
    hr = video_device_->CreateVideoProcessorOutputView(dst, enumerator_.Get(), &odesc, &output);
    if (FAILED(hr)) {
        if (error) *error = "CreateVideoProcessorOutputView failed: " + std::to_string(static_cast<long>(hr)) +
                                " array=" + std::to_string(dst_desc.ArraySize) + " slice=" + std::to_string(dst_slice) +
                                " fmt=" + std::to_string(static_cast<int>(dst_desc.Format)) +
                                " bind=" + std::to_string(dst_desc.BindFlags) +
                                " misc=" + std::to_string(dst_desc.MiscFlags) +
                                " dim=" + std::to_string(static_cast<int>(odesc.ViewDimension));
        return false;
    }

    // Fit source into target preserving aspect ratio; even coordinates for NV12 chroma.
    const double src_aspect = static_cast<double>(src_w_) / std::max<UINT>(1, src_h_);
    const double dst_aspect = static_cast<double>(dst_w_) / std::max<UINT>(1, dst_h_);
    RECT dest{0, 0, static_cast<LONG>(dst_w_), static_cast<LONG>(dst_h_)};
    if (src_aspect > dst_aspect) {
        LONG h = static_cast<LONG>((static_cast<double>(dst_w_) / src_aspect) / 2.0) * 2;
        dest.top = (static_cast<LONG>(dst_h_) - h) / 2;
        dest.bottom = dest.top + h;
    } else if (src_aspect < dst_aspect) {
        LONG w = static_cast<LONG>((static_cast<double>(dst_h_) * src_aspect) / 2.0) * 2;
        dest.left = (static_cast<LONG>(dst_w_) - w) / 2;
        dest.right = dest.left + w;
    }

    D3D11_VIDEO_PROCESSOR_COLOR_SPACE in_cs{};
    in_cs.RGB_Range = 0;      // full-range RGB input
    in_cs.YCbCr_Matrix = 1;   // BT.709
    in_cs.Nominal_Range = 2;  // 0..255
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE out_cs{};
    out_cs.RGB_Range = 0;
    out_cs.YCbCr_Matrix = 1;  // BT.709
    out_cs.Nominal_Range = 1; // 16..235 limited
    video_context_->VideoProcessorSetStreamColorSpace(processor_.Get(), 0, &in_cs);
    video_context_->VideoProcessorSetOutputColorSpace(processor_.Get(), &out_cs);
    video_context_->VideoProcessorSetStreamAutoProcessingMode(processor_.Get(), 0, FALSE);

    RECT src_rect{0, 0, static_cast<LONG>(src_w_), static_cast<LONG>(src_h_)};
    video_context_->VideoProcessorSetStreamSourceRect(processor_.Get(), 0, TRUE, &src_rect);
    video_context_->VideoProcessorSetStreamDestRect(processor_.Get(), 0, TRUE, &src_rect);
    video_context_->VideoProcessorSetOutputTargetRect(processor_.Get(), TRUE, &dest);

    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = input.Get();
    hr = video_context_->VideoProcessorBlt(processor_.Get(), output.Get(), 0, 1, &stream);
    if (FAILED(hr)) {
        if (error) *error = "VideoProcessorBlt failed: " + std::to_string(static_cast<long>(hr));
        return false;
    }
    return true;
}

} // namespace rb
