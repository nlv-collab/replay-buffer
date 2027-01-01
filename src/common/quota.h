#pragma once

// Process-wide shared temporary budget ledger.
//
// Every temporary allocation (ring segments, snapshots, manifests, .partial
// exports and trim outputs) reserves bytes in this ledger before the file is
// grown. The ledger lives in a session-local file mapping so that the
// supervisor, capture worker and export workers all observe one limit.

#include <windows.h>

#include <cstdint>
#include <string>

namespace rb {

struct QuotaSnapshot {
    std::uint64_t limit = 0;
    std::uint64_t used = 0;
    std::uint64_t ring = 0;
    std::uint64_t snapshots = 0;
    std::uint64_t exports = 0;
    std::uint64_t trim = 0;
    std::uint64_t peak = 0;
};

enum class QuotaClass : std::uint32_t { Ring = 0, Snapshot = 1, Export = 2, Trim = 3, Manifest = 4 };

class SharedQuota {
public:
    SharedQuota() = default;
    ~SharedQuota();

    SharedQuota(const SharedQuota&) = delete;
    SharedQuota& operator=(const SharedQuota&) = delete;

    // create=true creates the mapping and initialises the limit. create=false opens an existing one.
    bool open(bool create, std::uint64_t limit, std::string* error = nullptr);
    void close();

    bool valid() const noexcept { return view_ != nullptr; }
    std::uint64_t limit() const;
    bool set_limit(std::uint64_t bytes);

    // Returns false without modifying the ledger when the reservation would exceed the limit.
    bool try_reserve(std::uint64_t bytes, QuotaClass cls);
    bool try_grow(std::uint64_t old_bytes, std::uint64_t new_bytes, QuotaClass cls);
    void release(std::uint64_t bytes, QuotaClass cls);

    QuotaSnapshot snapshot() const;

    static std::wstring mapping_name();
    static std::wstring mutex_name();

private:
    HANDLE mapping_ = nullptr;
    void* view_ = nullptr;
    HANDLE mutex_ = nullptr;
};

} // namespace rb
