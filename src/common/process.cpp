#include "common/process.h"

#include <algorithm>
#include <cwchar>
#include <vector>

namespace rb {

bool JobObject::create(std::string* error) {
    close();
    job_ = CreateJobObjectW(nullptr, nullptr); // anonymous, non-inheritable
    if (!job_) {
        if (error) *error = "CreateJobObjectW failed: " + std::to_string(GetLastError());
        return false;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &info, sizeof(info))) {
        if (error) *error = "SetInformationJobObject failed: " + std::to_string(GetLastError());
        close();
        return false;
    }
    return true;
}

bool JobObject::assign(HANDLE process, std::string* error) {
    if (!job_ || !process) return false;
    if (!AssignProcessToJobObject(job_, process)) {
        if (error) *error = "AssignProcessToJobObject failed: " + std::to_string(GetLastError());
        return false;
    }
    return true;
}

bool JobObject::terminate(unsigned code) {
    if (!job_) return false;
    return TerminateJobObject(job_, code) != FALSE;
}

void JobObject::close() {
    if (job_) {
        CloseHandle(job_);
        job_ = nullptr;
    }
}

bool JobObject::active_processes() const {
    if (!job_) return false;
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION info{};
    if (!QueryInformationJobObject(job_, JobObjectBasicAccountingInformation, &info, sizeof(info), nullptr)) return false;
    return info.ActiveProcesses > 0;
}

bool spawn_worker_in_job(const std::wstring& application, const std::wstring& command_line, JobObject& job,
                         const std::vector<HANDLE>& inherited, WorkerProcess& out, std::string* error) {
    out = WorkerProcess{};
    if (!job.valid()) {
        if (error) *error = "Job Object не создан";
        return false;
    }

    std::vector<HANDLE> handles;
    std::vector<HANDLE> to_inherit;
    for (HANDLE h : inherited) {
        if (h && h != INVALID_HANDLE_VALUE) to_inherit.push_back(h);
    }

    SIZE_T attr_size = 0;
    std::vector<std::uint8_t> attr_storage;
    LPPROC_THREAD_ATTRIBUTE_LIST attrs = nullptr;
    if (!to_inherit.empty()) {
        InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
        attr_storage.resize(attr_size);
        attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_storage.data());
        if (!InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size)) {
            if (error) *error = "InitializeProcThreadAttributeList failed";
            return false;
        }
        if (!UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, to_inherit.data(),
                                       to_inherit.size() * sizeof(HANDLE), nullptr, nullptr)) {
            DeleteProcThreadAttributeList(attrs);
            if (error) *error = "UpdateProcThreadAttribute failed";
            return false;
        }
    }

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.lpAttributeList = attrs;

    std::vector<wchar_t> cmd(command_line.begin(), command_line.end());
    cmd.push_back(L'\0');
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(application.empty() ? nullptr : application.c_str(), cmd.data(), nullptr, nullptr,
                                   to_inherit.empty() ? FALSE : TRUE,
                                   CREATE_SUSPENDED | CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
                                   nullptr, nullptr, &si.StartupInfo, &pi);
    if (attrs) DeleteProcThreadAttributeList(attrs);
    if (!ok) {
        if (error) *error = "CreateProcessW failed: " + std::to_string(GetLastError());
        return false;
    }

    // Assign before the first instruction of the child executes.
    if (!job.assign(pi.hProcess, error)) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 2000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return false;
    }
    if (ResumeThread(pi.hThread) == static_cast<DWORD>(-1)) {
        if (error) *error = "ResumeThread failed: " + std::to_string(GetLastError());
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return false;
    }
    out.process.reset(pi.hProcess);
    out.thread.reset(pi.hThread);
    out.pid = pi.dwProcessId;
    return true;
}

bool wait_for_process(HANDLE process, DWORD timeout_ms) {
    if (!process) return true;
    return WaitForSingleObject(process, timeout_ms) == WAIT_OBJECT_0;
}

bool process_exited(HANDLE process, DWORD* exit_code) {
    if (!process) return true;
    DWORD code = 0;
    if (!GetExitCodeProcess(process, &code)) return true;
    if (exit_code) *exit_code = code;
    return code != STILL_ACTIVE;
}

SingleInstance::SingleInstance(const wchar_t* name) {
    mutex_ = CreateMutexW(nullptr, TRUE, name);
    if (mutex_ && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(mutex_);
        mutex_ = nullptr;
    }
}

SingleInstance::~SingleInstance() {
    if (mutex_) {
        ReleaseMutex(mutex_);
        CloseHandle(mutex_);
        mutex_ = nullptr;
    }
}

} // namespace rb
