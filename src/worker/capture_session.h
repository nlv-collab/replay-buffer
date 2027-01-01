#pragma once

#include "common/quota.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace rb {

// Capture engine of ReplayWorker.exe --capture: GPU capture/encode, WASAPI, bounded MPEG-TS ring
// and snapshot copies. The sink must be thread-safe; it receives JSON messages:
//   capture_started, capture_stats, snapshot_done, snapshot_error, capture_error, capture_stopped.
class CaptureSession {
public:
    using MessageSink = std::function<void(const nlohmann::json&)>;

    CaptureSession();
    ~CaptureSession();
    CaptureSession(const CaptureSession&) = delete;
    CaptureSession& operator=(const CaptureSession&) = delete;

    bool start(const nlohmann::json& config, SharedQuota* quota, MessageSink sink, std::string* error);
    // Thread-safe: queues a snapshot request. payload: duration_seconds, qpc_100ns, snapshot_dir,
    // snapshot_files_prefix.
    void request_snapshot(const nlohmann::json& payload);
    void request_stop();
    // Blocking capture loop; returns when stopped or failed.
    void run();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace rb
