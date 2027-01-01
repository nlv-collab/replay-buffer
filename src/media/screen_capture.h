#pragma once

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

namespace rb {

// Monitor capture: WGC (FreeThreaded frame pool) primary, DXGI Desktop Duplication fallback.
// FrameArrived / AcquireNextFrame only copied into a private BGRA texture; all encoding happens
// later on a CFR schedule in the recorder loop.
class ScreenCapture {
public:
    ScreenCapture();
    ~ScreenCapture();
    ScreenCapture(const ScreenCapture&) = delete;
    ScreenCapture& operator=(const ScreenCapture&) = delete;

    bool init(HMONITOR monitor, ID3D11Device* device, ID3D11DeviceContext* context, std::string* error);
    bool start(std::string* error);
    void stop();

    // True while the source item was closed or the duplication was lost.
    bool lost() const noexcept { return lost_.load(); }
    bool is_wgc() const noexcept { return wgc_; }
    std::string backend_name() const { return wgc_ ? "WGC" : "DXGI"; }

    // Returns a reference to the newest captured BGRA texture (owned by this object), the content
    // size in pixels and the QPC arrival time.
    bool latest(Microsoft::WRL::ComPtr<ID3D11Texture2D>* texture, UINT* width, UINT* height, std::int64_t* qpc);

    // Called by the DXGI polling helper when a new frame has been copied.
    bool grab_dxgi(int timeout_ms, std::string* error);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* context_ = nullptr;
    HMONITOR monitor_ = nullptr;
    bool wgc_ = false;
    bool started_ = false;
    std::atomic<bool> lost_{false};
};

} // namespace rb
