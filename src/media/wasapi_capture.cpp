#include "media/wasapi_capture.h"

#include "common/util.h"

#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>
#include <wrl/client.h>

extern "C" {
#include <libavutil/opt.h>
#include <libavutil/channel_layout.h>
#include <libavutil/samplefmt.h>
#include <libavutil/mathematics.h>
#include <libswresample/swresample.h>
}

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace rb {

using Microsoft::WRL::ComPtr;

namespace {

std::string hr_str(HRESULT hr) {
    char b[32];
    std::snprintf(b, sizeof(b), "0x%08lX", static_cast<unsigned long>(hr));
    return b;
}

std::wstring friendly_name(IMMDevice* device) {
    ComPtr<IPropertyStore> store;
    std::wstring out;
    if (FAILED(device->OpenPropertyStore(STGM_READ, &store)) || !store) return out;
    PROPVARIANT pv;
    PropVariantInit(&pv);
    if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
        out = pv.pwszVal;
    }
    PropVariantClear(&pv);
    return out;
}

bool select_endpoint(IMMDeviceEnumerator* en, bool capture, const std::wstring& id, ComPtr<IMMDevice>* out,
                     std::string* error) {
    HRESULT hr;
    if (id.empty()) {
        hr = en->GetDefaultAudioEndpoint(capture ? eCapture : eRender, eConsole, out->ReleaseAndGetAddressOf());
    } else {
        hr = en->GetDevice(id.c_str(), out->ReleaseAndGetAddressOf());
    }
    if (FAILED(hr) || !*out) {
        if (error) *error = "WASAPI endpoint unavailable: " + hr_str(hr);
        return false;
    }
    DWORD state = 0;
    if (FAILED((*out)->GetState(&state)) || state != DEVICE_STATE_ACTIVE) {
        if (error) *error = "WASAPI endpoint is not active";
        return false;
    }
    return true;
}

} // namespace

std::vector<AudioEndpointInfo> enum_audio_endpoints(bool capture) {
    std::vector<AudioEndpointInfo> result;
    bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    ComPtr<IMMDeviceEnumerator> en;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) {
        if (com) CoUninitialize();
        return result;
    }
    std::wstring default_id;
    {
        ComPtr<IMMDevice> def;
        if (SUCCEEDED(en->GetDefaultAudioEndpoint(capture ? eCapture : eRender, eConsole, &def)) && def) {
            wchar_t* id = nullptr;
            if (SUCCEEDED(def->GetId(&id)) && id) {
                default_id = id;
                CoTaskMemFree(id);
            }
        }
    }
    ComPtr<IMMDeviceCollection> coll;
    if (SUCCEEDED(en->EnumAudioEndpoints(capture ? eCapture : eRender, DEVICE_STATE_ACTIVE, &coll)) && coll) {
        UINT count = 0;
        coll->GetCount(&count);
        for (UINT i = 0; i < count; ++i) {
            ComPtr<IMMDevice> dev;
            if (FAILED(coll->Item(i, &dev)) || !dev) continue;
            wchar_t* id = nullptr;
            if (FAILED(dev->GetId(&id)) || !id) continue;
            AudioEndpointInfo info;
            info.id = id;
            CoTaskMemFree(id);
            info.name = friendly_name(dev.Get());
            if (info.name.empty()) info.name = info.id;
            info.is_default = (info.id == default_id);
            result.push_back(std::move(info));
        }
    }
    if (com) CoUninitialize();
    return result;
}

std::wstring default_audio_endpoint_id(bool capture) {
    std::wstring result;
    bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    ComPtr<IMMDeviceEnumerator> en;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) {
        ComPtr<IMMDevice> def;
        if (SUCCEEDED(en->GetDefaultAudioEndpoint(capture ? eCapture : eRender, eConsole, &def)) && def) {
            wchar_t* id = nullptr;
            if (SUCCEEDED(def->GetId(&id)) && id) {
                result = id;
                CoTaskMemFree(id);
            }
        }
    }
    if (com) CoUninitialize();
    return result;
}

struct WasapiCapture::Impl {
    bool loopback = false;
    int out_channels = 2;
    std::wstring endpoint_id;
    std::wstring dev_name;
    ComPtr<IMMDeviceEnumerator> enumerator;
    ComPtr<IMMDevice> device;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioCaptureClient> capture;
    HANDLE event = nullptr;
    WAVEFORMATEX* mix = nullptr;
    SwrContext* swr = nullptr;
    AVChannelLayout in_layout{};
    AVChannelLayout out_layout{};
    AVSampleFormat in_fmt = AV_SAMPLE_FMT_FLT;
    int in_rate = 48000;
    int in_channels = 2;
    std::thread thread;
    std::atomic<bool> running{false};
    std::atomic<bool> lost{false};
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<AudioBlock> queue;
    std::size_t queued_frames = 0;

    ~Impl() { cleanup(); }

    void cleanup() {
        running = false;
        if (event) SetEvent(event);
        if (thread.joinable()) thread.join();
        if (swr) swr_free(&swr);
        if (mix) CoTaskMemFree(mix);
        mix = nullptr;
        av_channel_layout_uninit(&in_layout);
        av_channel_layout_uninit(&out_layout);
        if (event) CloseHandle(event);
        event = nullptr;
        capture.Reset();
        client.Reset();
        device.Reset();
        enumerator.Reset();
    }

    void push_block(std::int64_t qpc, const float* data, int frames) {
        if (frames <= 0) return;
        AudioBlock block;
        block.qpc_start_100ns = qpc;
        block.frames = frames;
        block.channels = out_channels;
        block.interleaved.assign(data, data + static_cast<std::size_t>(frames) * out_channels);
        {
            std::lock_guard<std::mutex> lock(mutex);
            queue.push_back(std::move(block));
            queued_frames += static_cast<std::size_t>(frames);
            while (queued_frames > 96000 && queue.size() > 1) {
                queued_frames -= static_cast<std::size_t>(queue.front().frames);
                queue.pop_front();
            }
        }
        cv.notify_all();
    }

    void read_packets() {
        UINT32 packet = 0;
        while (running) {
            HRESULT hr = capture->GetNextPacketSize(&packet);
            if (FAILED(hr)) {
                if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_NOT_INITIALIZED) lost = true;
                return;
            }
            if (packet == 0) return;
            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            UINT64 devpos = 0;
            UINT64 qpc100 = 0;
            hr = capture->GetBuffer(&data, &frames, &flags, &devpos, &qpc100);
            if (hr == AUDCLNT_S_BUFFER_EMPTY) return;
            if (FAILED(hr)) {
                if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_NOT_INITIALIZED) lost = true;
                return;
            }
            if (frames > 0) {
                const int64_t ts = qpc100 ? static_cast<int64_t>(qpc100) : qpc_now();
                const int out_cap = static_cast<int>(av_rescale_rnd(frames, 48000, in_rate, AV_ROUND_UP)) + 64;
                std::vector<float> out(static_cast<std::size_t>(out_cap) * out_channels, 0.0f);
                int got = 0;
                if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT) && data) {
                    const uint8_t* in[1] = {data};
                    got = swr_convert(swr, reinterpret_cast<uint8_t**>(out.data()), out_cap, in,
                                      static_cast<int>(frames));
                } else {
                    got = static_cast<int>(av_rescale_rnd(frames, 48000, in_rate, AV_ROUND_NEAR_INF));
                    if (got > out_cap) got = out_cap;
                }
                if (got > 0) push_block(ts, out.data(), got);
            }
            capture->ReleaseBuffer(frames);
        }
    }

    void thread_main() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        while (running) {
            DWORD w = WaitForSingleObject(event, 100);
            if (!running) break;
            if (w == WAIT_OBJECT_0 || w == WAIT_TIMEOUT) {
                read_packets();
                if (lost) break;
            }
        }
        CoUninitialize();
    }
};

WasapiCapture::WasapiCapture() : impl_(std::make_unique<Impl>()) {}
WasapiCapture::~WasapiCapture() { stop(); }

bool WasapiCapture::init(bool loopback, const std::wstring& endpoint_id, int out_channels, std::string* error) {
    Impl& d = *impl_;
    if (d.running) return false;
    d.cleanup();
    d.loopback = loopback;
    d.endpoint_id = endpoint_id;
    d.out_channels = out_channels == 1 ? 1 : 2;
    d.lost = false;

    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool need_uninit = SUCCEEDED(hr);
    hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&d.enumerator));
    if (FAILED(hr)) {
        if (error) *error = "MMDeviceEnumerator creation failed: " + hr_str(hr);
        if (need_uninit) CoUninitialize();
        return false;
    }
    if (!select_endpoint(d.enumerator.Get(), !loopback, endpoint_id, &d.device, error)) {
        if (need_uninit) CoUninitialize();
        return false;
    }
    d.dev_name = friendly_name(d.device.Get());
    hr = d.device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                            reinterpret_cast<void**>(d.client.GetAddressOf()));
    if (FAILED(hr) || !d.client) {
        if (error) *error = "IAudioClient activation failed: " + hr_str(hr);
        if (need_uninit) CoUninitialize();
        return false;
    }
    hr = d.client->GetMixFormat(&d.mix);
    if (FAILED(hr) || !d.mix) {
        if (error) *error = "GetMixFormat failed: " + hr_str(hr);
        if (need_uninit) CoUninitialize();
        return false;
    }
    d.in_rate = static_cast<int>(d.mix->nSamplesPerSec);
    d.in_channels = static_cast<int>(d.mix->nChannels);
    DWORD mask = 0;
    if (d.mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        auto* ext = reinterpret_cast<WAVEFORMATEXTENSIBLE*>(d.mix);
        mask = ext->dwChannelMask;
        const GUID& sub = ext->SubFormat;
        if (IsEqualGUID(sub, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT)) {
            d.in_fmt = AV_SAMPLE_FMT_FLT;
        } else if (d.mix->wBitsPerSample == 16) {
            d.in_fmt = AV_SAMPLE_FMT_S16;
        } else {
            d.in_fmt = AV_SAMPLE_FMT_S32;
        }
    } else if (d.mix->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
        d.in_fmt = AV_SAMPLE_FMT_FLT;
    } else {
        d.in_fmt = d.mix->wBitsPerSample == 16 ? AV_SAMPLE_FMT_S16 : AV_SAMPLE_FMT_S32;
    }
    if (mask != 0) {
        av_channel_layout_from_mask(&d.in_layout, mask);
    } else {
        av_channel_layout_default(&d.in_layout, d.in_channels);
    }
    if (d.out_channels == 1) {
        av_channel_layout_default(&d.out_layout, 1);
    } else {
        av_channel_layout_default(&d.out_layout, 2);
    }
    int ret = swr_alloc_set_opts2(&d.swr, &d.out_layout, AV_SAMPLE_FMT_FLT, 48000, &d.in_layout, d.in_fmt,
                                  d.in_rate, 0, nullptr);
    if (ret < 0 || swr_init(d.swr) < 0) {
        if (error) *error = "swr_init failed for audio endpoint";
        if (need_uninit) CoUninitialize();
        return false;
    }
    DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
    if (loopback) flags |= AUDCLNT_STREAMFLAGS_LOOPBACK;
    // 100 ms in 100-ns units; shared-mode event-driven loopback is supported on Windows 10 1703+.
    hr = d.client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 1000000, 0, d.mix, nullptr);
    if (FAILED(hr)) {
        if (error) *error = "IAudioClient::Initialize failed: " + hr_str(hr);
        if (need_uninit) CoUninitialize();
        return false;
    }
    d.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!d.event) {
        if (error) *error = "CreateEvent failed for audio capture";
        if (need_uninit) CoUninitialize();
        return false;
    }
    hr = d.client->SetEventHandle(d.event);
    if (SUCCEEDED(hr)) hr = d.client->GetService(__uuidof(IAudioCaptureClient),
                                                 reinterpret_cast<void**>(d.capture.GetAddressOf()));
    if (FAILED(hr) || !d.capture) {
        if (error) *error = "GetService(IAudioCaptureClient) failed: " + hr_str(hr);
        if (need_uninit) CoUninitialize();
        return false;
    }
    if (need_uninit) CoUninitialize();
    return true;
}

bool WasapiCapture::start(std::string* error) {
    Impl& d = *impl_;
    if (d.running) return true;
    if (!d.client || !d.capture) {
        if (error) *error = "audio capture not initialized";
        return false;
    }
    d.lost = false;
    HRESULT hr = d.client->Start();
    if (FAILED(hr)) {
        if (error) *error = "IAudioClient::Start failed: " + hr_str(hr);
        return false;
    }
    d.running = true;
    d.thread = std::thread([&d] { d.thread_main(); });
    return true;
}

void WasapiCapture::stop() {
    Impl& d = *impl_;
    if (d.running) {
        d.running = false;
        if (d.event) SetEvent(d.event);
        if (d.thread.joinable()) d.thread.join();
    }
    if (d.client) d.client->Stop();
    d.capture.Reset();
    d.client.Reset();
}

bool WasapiCapture::lost() const noexcept { return impl_->lost.load(); }
std::wstring WasapiCapture::device_name() const { return impl_->dev_name; }

bool WasapiCapture::pop_block(AudioBlock* out) {
    Impl& d = *impl_;
    std::lock_guard<std::mutex> lock(d.mutex);
    if (d.queue.empty()) return false;
    if (out) *out = std::move(d.queue.front());
    d.queued_frames -= static_cast<std::size_t>(d.queue.front().frames);
    d.queue.pop_front();
    return true;
}

bool WasapiCapture::wait_any(int timeout_ms) {
    Impl& d = *impl_;
    std::unique_lock<std::mutex> lock(d.mutex);
    return d.cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&d] { return !d.queue.empty(); });
}

bool WasapiCapture::wait_block(AudioBlock* out, int timeout_ms) {
    Impl& d = *impl_;
    std::unique_lock<std::mutex> lock(d.mutex);
    if (!d.cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&d] { return !d.queue.empty() || !d.running; })) {
        return false;
    }
    if (d.queue.empty()) return false;
    if (out) *out = std::move(d.queue.front());
    d.queued_frames -= static_cast<std::size_t>(d.queue.front().frames);
    d.queue.pop_front();
    return true;
}

} // namespace rb
