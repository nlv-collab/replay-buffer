#pragma once

// Versioned, length-delimited local IPC (newline-delimited JSON over an
// overlapped named pipe). No raw video or audio crosses this boundary.

#include <nlohmann/json.hpp>

#include <windows.h>

#include <cstdint>
#include <string>

namespace rb {

constexpr int kIpcProtocolVersion = 1;

struct IpcMessage {
    int version = kIpcProtocolVersion;
    std::string type;
    std::uint64_t request_id = 0;
    std::uint64_t session_id = 0;
    nlohmann::json payload = nlohmann::json::object();

    nlohmann::json to_json() const;
    static bool from_json(const nlohmann::json& j, IpcMessage& out, std::string* error = nullptr);
    std::string encode() const;
};

std::wstring make_pipe_name(DWORD supervisor_pid, const std::string& nonce);

class PipeEnd {
public:
    PipeEnd() = default;
    ~PipeEnd();
    PipeEnd(const PipeEnd&) = delete;
    PipeEnd& operator=(const PipeEnd&) = delete;

    bool create_server(const std::wstring& name, std::string* error = nullptr);
    bool accept(std::uint32_t timeout_ms, std::string* error = nullptr);
    bool connect_client(const std::wstring& name, std::uint32_t timeout_ms, std::string* error = nullptr);

    bool send(const IpcMessage& msg, std::uint32_t timeout_ms, std::string* error = nullptr);
    // Returns false on timeout or closed pipe. check timeout_ms=0 for non-blocking drain.
    bool receive(IpcMessage& msg, std::uint32_t timeout_ms, std::string* error = nullptr);
    void close();

    [[nodiscard]] bool valid() const noexcept { return pipe_ != nullptr; }
    [[nodiscard]] HANDLE handle() const noexcept { return pipe_; }

private:
    HANDLE pipe_ = nullptr;
    HANDLE io_event_ = nullptr;
    std::string rx_buffer_;
};

} // namespace rb
