#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace rb {

struct AudioEndpointInfo {
    std::wstring id;
    std::wstring name;
    bool is_default = false;
};

std::vector<AudioEndpointInfo> enum_audio_endpoints(bool capture);
std::wstring default_audio_endpoint_id(bool capture);

// Captured, resampled 48 kHz float block. qpc_start_100ns is the QPC time (100 ns units) of the
// first output sample frame.
struct AudioBlock {
    std::int64_t qpc_start_100ns = 0;
    int frames = 0;
    int channels = 0;
    std::vector<float> interleaved;
};

// Shared-mode WASAPI capture for one endpoint: loopback (system audio) or microphone.
class WasapiCapture {
public:
    WasapiCapture();
    ~WasapiCapture();
    WasapiCapture(const WasapiCapture&) = delete;
    WasapiCapture& operator=(const WasapiCapture&) = delete;

    // endpoint_id empty => default eConsole / eCapture endpoint. out_channels=2 (stereo) or 1.
    bool init(bool loopback, const std::wstring& endpoint_id, int out_channels, std::string* error);
    bool start(std::string* error);
    void stop();
    bool lost() const noexcept;
    std::wstring device_name() const;

    // Queue of converted blocks (bounded to about two seconds of audio).
    bool pop_block(AudioBlock* out);
    bool wait_block(AudioBlock* out, int timeout_ms);
    // Wait until a block with at/before reach time is available; used by the boundary pump.
    bool wait_any(int timeout_ms);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace rb
