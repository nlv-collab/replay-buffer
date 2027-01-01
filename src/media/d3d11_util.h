#pragma once

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <string>
#include <vector>

namespace rb {

struct D3dDeviceInfo {
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    LUID luid{};
    std::wstring adapter_name;
    UINT vendor_id = 0;
    UINT device_id = 0;
};

// Creates a D3D11 device on the adapter that owns the given monitor.
bool create_d3d_device_for_monitor(HMONITOR monitor, D3dDeviceInfo* out, std::string* error);

// Fallback when a monitor has no DXGI output (should not happen in normal desktop).
bool create_d3d_device_default(D3dDeviceInfo* out, std::string* error);

// Detects an HDR (10-bit / wide colour) desktop for this monitor.
bool monitor_is_hdr(HMONITOR monitor);

// BGRA (capture) -> NV12 (encoder) on the GPU using the D3D11 Video Processor.
// Output is a texture array so several encode surfaces can be submitted in flight.
class Nv12Converter {
public:
    bool init(ID3D11Device* device, ID3D11DeviceContext* context, UINT src_w, UINT src_h, UINT dst_w,
              UINT dst_h, UINT surfaces, std::string* error);
    void shutdown();

    // Blits source into a destination NV12 texture (optionally a slice of a texture array),
    // preserving aspect ratio with letterbox bars.
    bool convert_to(ID3D11Texture2D* dst, UINT dst_slice, ID3D11Texture2D* src, std::string* error);
    bool convert(ID3D11Texture2D* src, UINT slice, std::string* error) {
        return convert_to(texture(slice), 0, src, error);
    }

    ID3D11Texture2D* texture(UINT surface) const noexcept {
        return surface < outputs_.size() ? outputs_[surface].Get() : nullptr;
    }
    UINT surfaces() const noexcept { return surfaces_; }
    UINT width() const noexcept { return dst_w_; }
    UINT height() const noexcept { return dst_h_; }

private:
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<ID3D11VideoDevice> video_device_;
    Microsoft::WRL::ComPtr<ID3D11VideoContext> video_context_;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessorEnumerator> enumerator_;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessor> processor_;
    std::vector<Microsoft::WRL::ComPtr<ID3D11Texture2D>> outputs_;
    UINT src_w_ = 0, src_h_ = 0, dst_w_ = 0, dst_h_ = 0, surfaces_ = 0;
};

} // namespace rb
