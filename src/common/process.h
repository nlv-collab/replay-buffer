#pragma once

#include "common/util.h"

#include <windows.h>

#include <string>
#include <vector>

namespace rb {

class JobObject {
public:
    JobObject() = default;
    ~JobObject() { close(); }
    JobObject(const JobObject&) = delete;
    JobObject& operator=(const JobObject&) = delete;

    bool create(std::string* error = nullptr);
    bool assign(HANDLE process, std::string* error = nullptr);
    bool terminate(unsigned code = 1);
    void close();
    [[nodiscard]] HANDLE handle() const noexcept { return job_; }
    [[nodiscard]] bool valid() const noexcept { return job_ != nullptr; }
    bool active_processes() const;

private:
    HANDLE job_ = nullptr;
};

struct WorkerProcess {
    UniqueHandle process;
    UniqueHandle thread;
    DWORD pid = 0;
};

// Starts a child suspended, assigns it to job, and only then resumes it.
// Exactly the handles listed in inherited are made inheritable for the child.
bool spawn_worker_in_job(const std::wstring& application, const std::wstring& command_line, JobObject& job,
                         const std::vector<HANDLE>& inherited, WorkerProcess& out, std::string* error = nullptr);

bool wait_for_process(HANDLE process, DWORD timeout_ms);
bool process_exited(HANDLE process, DWORD* exit_code = nullptr);

// Session-scoped single instance guard.
class SingleInstance {
public:
    explicit SingleInstance(const wchar_t* name);
    ~SingleInstance();
    [[nodiscard]] bool acquired() const noexcept { return mutex_ != nullptr; }
private:
    HANDLE mutex_ = nullptr;
};

} // namespace rb
