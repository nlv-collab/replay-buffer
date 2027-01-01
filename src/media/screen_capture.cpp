#include "media/screen_capture.h"

#include "common/util.h"

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <d3d10.h>
#include <dxgi1_6.h>

#include <algorithm>
#include <chrono>
#include <cstring>

namespace {

using Microsoft::WRL::ComPtr;

std::string hr_text(HRESULT hr) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%08lX", static_cast<unsigned long>(hr));
    return buf;
}

ComPtr<IDXGIOutput> find_output_for_monitor(IDXGIDevice* dxgi_device, HMONITOR monitor) {
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dxgi_device->GetAdapter(&adapter))) return nullptr;
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIOutput> output;
        if (adapter->EnumOutputs(i, &output) == DXGI_ERROR_NOT_FOUND) break;
        if (!output) continue;
        DXGI_OUTPUT_DESC desc{};
        if (SUCCEEDED(output->GetDesc(&desc)) && desc.Monitor == monitor) return output;
    }
    return nullptr;
}

} // namespace

namespace rb {

using Microsoft::WRL::ComPtr;

struct ScreenCapture::Impl {
    HMONITOR monitor = nullptr;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;

    // WGC
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem item{nullptr};
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool pool{nullptr};
    winrt::Windows::Graphics::Capture::GraphicsCaptureSession session{nullptr};
    winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice rt_device{nullptr};
    winrt::event_token frame_token{};
    winrt::event_token closed_token{};
    bool wgc_subscribed = false;

    // DXGI
    ComPtr<IDXGIOutputDuplication> duplication;

    std::mutex mutex;
    ComPtr<ID3D11Texture2D> buffers[2];
    ComPtr<ID3D11Texture2D> front;
    int front_index = -1;
    UINT width = 0;
    UINT height = 0;
    std::int64_t qpc = 0;

    bool ensure_buffers_locked(UINT w, UINT h, DXGI_FORMAT format, std::string* error) {
        if (buffers[0] && width == w && height == h) return true;
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = w;
        desc.Height = h;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        for (int i = 0; i < 2; ++i) {
            ComPtr<ID3D11Texture2D> texture;
            HRESULT hr = device->CreateTexture2D(&desc, nullptr, &texture);
            if (FAILED(hr)) {
                if (error) *error = "CreateTexture2D (capture buffer) failed: " + hr_text(hr);
                return false;
            }
            buffers[i] = texture;
        }
        width = w;
        height = h;
        front.Reset();
        front_index = -1;
        return true;
    }

    void publish_locked(ID3D11Texture2D* src, UINT w, UINT h, std::int64_t now, std::string* error) {
        D3D11_TEXTURE2D_DESC sd{};
        src->GetDesc(&sd);
        DXGI_FORMAT format = sd.Format == DXGI_FORMAT_B8G8R8A8_UNORM
                                 ? DXGI_FORMAT_B8G8R8A8_UNORM
                                 : sd.Format;
        if (!ensure_buffers_locked(w, h, format, error)) return;
        int back = front_index == 0 ? 1 : 0;
        context->CopyResource(buffers[back].Get(), src);
        front = buffers[back];
        front_index = back;
        qpc = now;
    }
};

ScreenCapture::ScreenCapture() : impl_(std::make_unique<Impl>()) {}
ScreenCapture::~ScreenCapture() { stop(); }

bool ScreenCapture::init(HMONITOR monitor, ID3D11Device* device, ID3D11DeviceContext* context, std::string* error) {
    stop();
    impl_->monitor = monitor;
    impl_->device = device;
    impl_->context = context;
    impl_->duplication.Reset();
    impl_->item = nullptr;
    impl_->pool = nullptr;
    impl_->session = nullptr;
    impl_->rt_device = nullptr;
    impl_->wgc_subscribed = false;
    impl_->front.Reset();
    impl_->front_index = -1;
    lost_ = false;
    wgc_ = false;
    started_ = false;

    device_ = device;
    context_ = context;
    monitor_ = monitor;

    // Serialize immediate-context calls from the WGC callback thread and the recorder thread.
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(&mt))) && mt) mt->SetMultithreadProtected(TRUE);

    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
    } catch (const winrt::hresult_error&) {
        // Already initialized in another mode; capture objects are free-threaded.
    }

    // Primary: Windows Graphics Capture for this monitor (no picker, no game integration).
    try {
        auto interop = winrt::get_activation_factory<
            winrt::Windows::Graphics::Capture::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        winrt::Windows::Graphics::Capture::GraphicsCaptureItem item{nullptr};
        HRESULT hr = interop->CreateForMonitor(
            monitor, winrt::guid_of<winrt::Windows::Graphics::Capture::GraphicsCaptureItem>(),
            winrt::put_abi(item));
        if (SUCCEEDED(hr) && item) {
            ComPtr<IDXGIDevice> dxgi_device;
            hr = device->QueryInterface(IID_PPV_ARGS(&dxgi_device));
            winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice rt_device{nullptr};
            if (SUCCEEDED(hr)) {
                hr = CreateDirect3D11DeviceFromDXGIDevice(
                    dxgi_device.Get(), reinterpret_cast<::IInspectable**>(winrt::put_abi(rt_device)));
            }
            if (SUCCEEDED(hr) && rt_device) {
                MONITORINFO mi{sizeof(mi)};
                GetMonitorInfoW(monitor, &mi);
                const int mw = mi.rcMonitor.right - mi.rcMonitor.left;
                const int mh = mi.rcMonitor.bottom - mi.rcMonitor.top;
                auto pool = winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool::CreateFreeThreaded(
                    rt_device,
                    winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized,
                    3, {mw, mh});
                auto session = pool.CreateCaptureSession(item);
                impl_->item = item;
                impl_->rt_device = rt_device;
                impl_->pool = pool;
                impl_->session = session;
                wgc_ = true;
                return true;
            }
        }
    } catch (const winrt::hresult_error&) {
        // fall through to DXGI
    }
    impl_->item = nullptr;
    impl_->pool = nullptr;
    impl_->session = nullptr;
    impl_->rt_device = nullptr;

    // Fallback: DXGI Desktop Duplication for the output that hosts this monitor.
    ComPtr<IDXGIDevice> dxgi_device;
    HRESULT hr = device->QueryInterface(IID_PPV_ARGS(&dxgi_device));
    if (FAILED(hr)) {
        if (error) *error = "IDXGIDevice unavailable: " + hr_text(hr);
        return false;
    }
    ComPtr<IDXGIOutput> output = find_output_for_monitor(dxgi_device.Get(), monitor);
    if (!output) {
        if (error) *error = "No DXGI output for the selected monitor";
        return false;
    }
    ComPtr<IDXGIOutput1> output1;
    hr = output.As(&output1);
    if (FAILED(hr)) {
        if (error) *error = "IDXGIOutput1 unavailable: " + hr_text(hr);
        return false;
    }
    hr = output1->DuplicateOutput(device, &impl_->duplication);
    if (FAILED(hr)) {
        if (error) *error = "DuplicateOutput failed: " + hr_text(hr);
        return false;
    }
    wgc_ = false;
    return true;
}

bool ScreenCapture::start(std::string* error) {
    if (started_) return true;
    if (!impl_->device) {
        if (error) *error = "ScreenCapture not initialized";
        return false;
    }
    if (wgc_) {
        try {
            auto item = impl_->item;
            impl_->frame_token = impl_->pool.FrameArrived(
                [this](const winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool& sender,
                       const winrt::Windows::Foundation::IInspectable&) {
                    try {
                        auto frame = sender.TryGetNextFrame();
                        if (!frame) return;
                        auto surface = frame.Surface();
                        auto access = surface.as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
                        ComPtr<ID3D11Texture2D> source;
                        if (FAILED(access->GetInterface(IID_PPV_ARGS(&source))) || !source) return;
                        auto size = frame.ContentSize();
                        const UINT w = static_cast<UINT>(std::max(0, size.Width));
                        const UINT h = static_cast<UINT>(std::max(0, size.Height));
                        if (w == 0 || h == 0) return;
                        std::lock_guard<std::mutex> lock(impl_->mutex);
                        impl_->publish_locked(source.Get(), w, h, qpc_now(), nullptr);
                    } catch (const winrt::hresult_error&) {
                        lost_ = true;
                    }
                });
            impl_->closed_token = item.Closed([this](
                                                  const winrt::Windows::Graphics::Capture::GraphicsCaptureItem&,
                                                  const winrt::Windows::Foundation::IInspectable&) {
                lost_ = true;
            });
            impl_->wgc_subscribed = true;
            // Windows 11 22H2+: border removal is best-effort and only through the official property.
            try {
                impl_->session.IsBorderRequired(false);
            } catch (const winrt::hresult_error&) {
                // No capability / no consent: keep the system border rather than using hacks.
            }
            impl_->session.StartCapture();
        } catch (const winrt::hresult_error& e) {
            if (error) *error = "WGC StartCapture failed: " + hr_text(static_cast<HRESULT>(e.code().value));
            return false;
        }
        started_ = true;
        return true;
    }
    // DXGI: obtain the initial frame so callers can wait for a first frame.
    if (!grab_dxgi(1000, error)) return false;
    started_ = true;
    return true;
}

void ScreenCapture::stop() {
    if (impl_->wgc_subscribed) {
        try {
            if (impl_->pool) impl_->pool.FrameArrived(impl_->frame_token);
        } catch (...) {
        }
        try {
            if (impl_->item) impl_->item.Closed(impl_->closed_token);
        } catch (...) {
        }
        impl_->wgc_subscribed = false;
    }
    try {
        if (impl_->session) impl_->session.Close();
    } catch (...) {
    }
    try {
        if (impl_->pool) impl_->pool.Close();
    } catch (...) {
    }
    impl_->session = nullptr;
    impl_->pool = nullptr;
    impl_->item = nullptr;
    impl_->rt_device = nullptr;
    impl_->duplication.Reset();
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->front.Reset();
        impl_->front_index = -1;
    }
    started_ = false;
}

bool ScreenCapture::latest(ComPtr<ID3D11Texture2D>* texture, UINT* width, UINT* height, std::int64_t* qpc) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->front) return false;
    if (texture) *texture = impl_->front;
    if (width) *width = impl_->width;
    if (height) *height = impl_->height;
    if (qpc) *qpc = impl_->qpc;
    return true;
}

bool ScreenCapture::grab_dxgi(int timeout_ms, std::string* error) {
    if (wgc_ || !impl_->duplication) {
        if (error) *error = "DXGI duplication is not active";
        return false;
    }
    DXGI_OUTDUPL_FRAME_INFO info{};
    ComPtr<IDXGIResource> resource;
    HRESULT hr = impl_->duplication->AcquireNextFrame(timeout_ms < 0 ? 0 : static_cast<UINT>(timeout_ms), &info, &resource);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) return true; // no desktop update is not a source loss
    if (hr == DXGI_ERROR_ACCESS_LOST) {
        lost_ = true;
        if (error) *error = "DXGI_ERROR_ACCESS_LOST";
        return false;
    }
    if (FAILED(hr)) {
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) lost_ = true;
        if (error) *error = "AcquireNextFrame failed: " + hr_text(hr);
        return false;
    }
    struct FrameGuard {
        IDXGIOutputDuplication* dup;
        ~FrameGuard() { if (dup) dup->ReleaseFrame(); }
    } guard{impl_->duplication.Get()};

    ComPtr<ID3D11Texture2D> source;
    hr = resource.As(&source);
    if (FAILED(hr) || !source) {
        if (error) *error = "Desktop frame is not a D3D11 texture";
        return false;
    }
    D3D11_TEXTURE2D_DESC sd{};
    source->GetDesc(&sd);
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->publish_locked(source.Get(), sd.Width, sd.Height, qpc_now(), error);
    return true;
}

} // namespace rb
