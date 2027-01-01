#pragma once

// File writer whose every physical growth is reserved in SharedQuota first.
// Logical EOF may be smaller than the reserved high-water mark while a file is
// in progress; seal() shrinks allocation to the real data and releases unused
// reservation. No code path writes beyond the bytes accepted by the ledger.

#include "common/quota.h"

#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <string>

namespace rb {

std::uint32_t allocation_unit_for(const std::filesystem::path& path);

class BoundedFile {
public:
    BoundedFile() = default;
    ~BoundedFile();
    BoundedFile(const BoundedFile&) = delete;
    BoundedFile& operator=(const BoundedFile&) = delete;

    bool open(const std::filesystem::path& path, SharedQuota* quota, QuotaClass cls, std::uint64_t max_bytes,
              bool delete_on_close, std::string* error = nullptr);
    bool write(const void* data, std::size_t size, std::string* error = nullptr);
    bool seek(std::int64_t offset, DWORD origin = FILE_BEGIN, std::string* error = nullptr);
    bool read_at(std::uint64_t offset, void* data, std::size_t size, std::size_t* got = nullptr) const;
    bool truncate_logical(std::uint64_t size, std::string* error = nullptr);
    bool seal(std::string* error = nullptr);
    bool flush(std::string* error = nullptr);
    void close();
    // Closes the handle but keeps the reservation in the shared ledger. Used for snapshot
    // files that must outlive the capture worker and stay accounted until export cleanup.
    std::uint64_t close_keeping_quota();

    [[nodiscard]] HANDLE handle() const noexcept { return h_; }
    [[nodiscard]] bool valid() const noexcept { return h_ != nullptr && h_ != INVALID_HANDLE_VALUE; }
    [[nodiscard]] std::uint64_t size() const noexcept { return logical_size_; }
    [[nodiscard]] std::uint64_t reserved() const noexcept { return reserved_; }
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
    [[nodiscard]] std::int64_t position() const noexcept { return pos_; }

private:
    bool ensure_capacity(std::uint64_t needed, std::string* error);
    void release_all();

    HANDLE h_ = nullptr;
    SharedQuota* quota_ = nullptr;
    QuotaClass cls_ = QuotaClass::Ring;
    std::uint64_t max_bytes_ = 0;
    std::uint64_t reserved_ = 0;
    std::uint64_t logical_size_ = 0;
    std::int64_t pos_ = 0;
    std::uint32_t unit_ = 4096;
    bool delete_on_close_ = false;
    std::filesystem::path path_;
};

} // namespace rb
