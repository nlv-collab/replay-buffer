#include "common/ipc.h"

#include "common/util.h"

#include <vector>

namespace rb {

nlohmann::json IpcMessage::to_json() const {
    return {{"version", version}, {"type", type}, {"request_id", request_id}, {"session_id", session_id},
            {"payload", payload}};
}

bool IpcMessage::from_json(const nlohmann::json& j, IpcMessage& out, std::string* error) {
    auto fail = [&](const char* r) {
        if (error) *error = r;
        return false;
    };
    if (!j.is_object()) return fail("IPC: не объект");
    out.version = j.value("version", 0);
    if (out.version != kIpcProtocolVersion) return fail("IPC: несовместимая версия протокола");
    out.type = j.value("type", std::string{});
    if (out.type.empty()) return fail("IPC: пустой type");
    out.request_id = j.value("request_id", std::uint64_t{0});
    out.session_id = j.value("session_id", std::uint64_t{0});
    out.payload = j.value("payload", nlohmann::json::object());
    return true;
}

std::string IpcMessage::encode() const { return to_json().dump() + "\n"; }

std::wstring make_pipe_name(DWORD supervisor_pid, const std::string& nonce) {
    return L"\\\\.\\pipe\\ReplayBuffer." + std::to_wstring(supervisor_pid) + L"." + from_utf8(nonce);
}

PipeEnd::~PipeEnd() { close(); }

void PipeEnd::close() {
    if (pipe_) {
        // Cancel any outstanding overlapped operation before closing.
        CancelIoEx(pipe_, nullptr);
        CloseHandle(pipe_);
        pipe_ = nullptr;
    }
    if (io_event_) {
        CloseHandle(io_event_);
        io_event_ = nullptr;
    }
    rx_buffer_.clear();
}

bool PipeEnd::create_server(const std::wstring& name, std::string* error) {
    close();
    io_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!io_event_) {
        if (error) *error = "CreateEvent failed";
        return false;
    }
    pipe_ = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                             PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1,
                             64 * 1024, 64 * 1024, 0, nullptr);
    if (pipe_ == INVALID_HANDLE_VALUE) {
        pipe_ = nullptr;
        if (error) *error = "CreateNamedPipeW failed: " + std::to_string(GetLastError());
        close();
        return false;
    }
    return true;
}

bool PipeEnd::accept(std::uint32_t timeout_ms, std::string* error) {
    if (!pipe_) return false;
    ResetEvent(io_event_);
    OVERLAPPED ov{};
    ov.hEvent = io_event_;
    const BOOL ok = ConnectNamedPipe(pipe_, &ov);
    if (ok) return true;
    const DWORD e = GetLastError();
    if (e == ERROR_PIPE_CONNECTED) return true;
    if (e != ERROR_IO_PENDING) {
        if (error) *error = "ConnectNamedPipe failed: " + std::to_string(e);
        return false;
    }
    if (WaitForSingleObject(io_event_, timeout_ms) != WAIT_OBJECT_0) {
        CancelIoEx(pipe_, &ov);
        if (error) *error = "Ожидание подключения worker истекло";
        return false;
    }
    DWORD bytes = 0;
    if (!GetOverlappedResult(pipe_, &ov, &bytes, FALSE)) {
        if (error) *error = "ConnectNamedPipe completion failed";
        return false;
    }
    return true;
}

bool PipeEnd::connect_client(const std::wstring& name, std::uint32_t timeout_ms, std::string* error) {
    close();
    io_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!io_event_) return false;
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    for (;;) {
        pipe_ = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                            FILE_FLAG_OVERLAPPED, nullptr);
        if (pipe_ != INVALID_HANDLE_VALUE) return true;
        pipe_ = nullptr;
        const DWORD e = GetLastError();
        if (e != ERROR_PIPE_BUSY) {
            if (error) *error = "Не удалось подключиться к IPC-каналу: " + std::to_string(e);
            close();
            return false;
        }
        if (GetTickCount64() >= deadline) {
            if (error) *error = "Таймаут подключения к IPC-каналу";
            close();
            return false;
        }
        WaitNamedPipeW(name.c_str(), 100);
    }
}

bool PipeEnd::send(const IpcMessage& msg, std::uint32_t timeout_ms, std::string* error) {
    if (!pipe_) {
        if (error) *error = "IPC-канал закрыт";
        return false;
    }
    std::string wire = msg.encode();
    std::size_t offset = 0;
    while (offset < wire.size()) {
        ResetEvent(io_event_);
        OVERLAPPED ov{};
        ov.hEvent = io_event_;
        DWORD written = 0;
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(wire.size() - offset, 0x10000));
        const BOOL ok = WriteFile(pipe_, wire.data() + offset, chunk, &written, &ov);
        if (!ok) {
            const DWORD e = GetLastError();
            if (e != ERROR_IO_PENDING) {
                if (error) *error = "IPC write failed: " + std::to_string(e);
                return false;
            }
            if (WaitForSingleObject(io_event_, timeout_ms) != WAIT_OBJECT_0) {
                CancelIoEx(pipe_, &ov);
                if (error) *error = "IPC write timeout";
                return false;
            }
            if (!GetOverlappedResult(pipe_, &ov, &written, FALSE)) {
                if (error) *error = "IPC write completion failed";
                return false;
            }
        }
        if (written == 0) {
            if (error) *error = "IPC peer closed";
            return false;
        }
        offset += written;
    }
    return true;
}

bool PipeEnd::receive(IpcMessage& msg, std::uint32_t timeout_ms, std::string* error) {
    if (!pipe_) {
        if (error) *error = "IPC-канал закрыт";
        return false;
    }
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    for (;;) {
        const std::size_t nl = rx_buffer_.find('\n');
        if (nl != std::string::npos) {
            std::string line = rx_buffer_.substr(0, nl);
            rx_buffer_.erase(0, nl + 1);
            if (line.empty()) continue;
            try {
                nlohmann::json j = nlohmann::json::parse(line);
                if (!IpcMessage::from_json(j, msg, error)) return false;
                return true;
            } catch (const std::exception& e) {
                if (error) *error = std::string("IPC JSON: ") + e.what();
                return false;
            }
        }
        if (rx_buffer_.size() > 4u * 1024 * 1024) {
            if (error) *error = "IPC message too large";
            return false;
        }
        const ULONGLONG now = GetTickCount64();
        if (now >= deadline && timeout_ms != INFINITE) {
            if (error) *error = "IPC timeout";
            return false;
        }
        const DWORD wait_ms = timeout_ms == INFINITE ? 250 : static_cast<DWORD>(
            std::min<ULONGLONG>(deadline - now, 250));
        ResetEvent(io_event_);
        OVERLAPPED ov{};
        ov.hEvent = io_event_;
        char buf[8192];
        DWORD got = 0;
        const BOOL ok = ReadFile(pipe_, buf, sizeof(buf), &got, &ov);
        if (!ok) {
            const DWORD e = GetLastError();
            if (e == ERROR_OPERATION_ABORTED) {
                if (error) *error = "IPC read cancelled";
                return false;
            }
            if (e != ERROR_IO_PENDING) {
                if (error) *error = "IPC read failed: " + std::to_string(e);
                return false;
            }
            const DWORD w = WaitForSingleObject(io_event_, wait_ms);
            if (w == WAIT_TIMEOUT) {
                CancelIoEx(pipe_, &ov);
                DWORD dummy = 0;
                GetOverlappedResult(pipe_, &ov, &dummy, TRUE);
                continue;
            }
            if (!GetOverlappedResult(pipe_, &ov, &got, FALSE)) {
                if (error) *error = "IPC peer closed";
                return false;
            }
        }
        if (got == 0) {
            if (error) *error = "IPC peer closed";
            return false;
        }
        rx_buffer_.append(buf, got);
    }
}

} // namespace rb
