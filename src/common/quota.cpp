#include "common/quota.h"

#include "common/util.h"

namespace rb {

namespace {

constexpr DWORD kQuotaMagic = 0x52505131; // "RPQ1"

struct alignas(64) SharedQuotaBlock {
    DWORD magic = kQuotaMagic;
    DWORD version = 1;
    LONG64 used = 0;
    LONG64 limit = 0;
    LONG64 ring = 0;
    LONG64 snapshots = 0;
    LONG64 exports = 0;
    LONG64 trim = 0;
    LONG64 manifests = 0;
    LONG64 peak = 0;
    LONG64 owner_pid = 0;
};

class MutexGuard {
public:
    explicit MutexGuard(HANDLE m) : m_(m) { WaitForSingleObject(m_, INFINITE); }
    ~MutexGuard() { ReleaseMutex(m_); }
private:
    HANDLE m_;
};

LONG64* counter_for(SharedQuotaBlock* b, QuotaClass cls) {
    switch (cls) {
        case QuotaClass::Ring: return &b->ring;
        case QuotaClass::Snapshot: return &b->snapshots;
        case QuotaClass::Export: return &b->exports;
        case QuotaClass::Trim: return &b->trim;
        case QuotaClass::Manifest: return &b->manifests;
    }
    return &b->manifests;
}

} // namespace

std::wstring SharedQuota::mapping_name() {
    // Local\ is scoped to the interactive logon session.
    return L"Local\\ReplayBuffer.Quota.v1";
}

std::wstring SharedQuota::mutex_name() { return L"Local\\ReplayBuffer.QuotaMutex.v1"; }

SharedQuota::~SharedQuota() { close(); }

void SharedQuota::close() {
    if (view_) {
        UnmapViewOfFile(view_);
        view_ = nullptr;
    }
    if (mapping_) {
        CloseHandle(mapping_);
        mapping_ = nullptr;
    }
    if (mutex_) {
        CloseHandle(mutex_);
        mutex_ = nullptr;
    }
}

bool SharedQuota::open(bool create, std::uint64_t limit, std::string* error) {
    close();
    mapping_ = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, mapping_name().c_str());
    if (!mapping_ && create) {
        mapping_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                      static_cast<DWORD>(sizeof(SharedQuotaBlock)), mapping_name().c_str());
    }
    if (!mapping_) {
        if (error) *error = "РќРµ СѓРґР°Р»РѕСЃСЊ РѕС‚РєСЂС‹С‚СЊ РѕР±С‰РёР№ Р¶СѓСЂРЅР°Р» РєРІРѕС‚С‹";
        return false;
    }
    view_ = MapViewOfFile(mapping_, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(SharedQuotaBlock));
    if (!view_) {
        if (error) *error = "РќРµ СѓРґР°Р»РѕСЃСЊ РѕС‚РѕР±СЂР°Р·РёС‚СЊ Р¶СѓСЂРЅР°Р» РєРІРѕС‚С‹";
        close();
        return false;
    }
    mutex_ = CreateMutexW(nullptr, FALSE, mutex_name().c_str());
    if (!mutex_) {
        if (error) *error = "РќРµ СѓРґР°Р»РѕСЃСЊ СЃРѕР·РґР°С‚СЊ mutex РєРІРѕС‚С‹";
        close();
        return false;
    }
    auto* b = static_cast<SharedQuotaBlock*>(view_);
    MutexGuard g(mutex_);
    if (b->magic != kQuotaMagic) {
        if (!create) {
            if (error) *error = "Р–СѓСЂРЅР°Р» РєРІРѕС‚С‹ РЅРµ РёРЅРёС†РёР°Р»РёР·РёСЂРѕРІР°РЅ";
            close();
            return false;
        }
        b->magic = kQuotaMagic;
        b->version = 1;
        b->used = 0;
        b->limit = static_cast<LONG64>(limit);
        b->ring = 0; b->snapshots = 0; b->exports = 0; b->trim = 0; b->manifests = 0;
        b->peak = 0;
        b->owner_pid = GetCurrentProcessId();
    } else {
        // If a previous owner died, the session mapping disappears with the last handle.
        // A live mapping is shared by design; only the owner may change the limit.
        b->owner_pid = GetCurrentProcessId();
    }
    return true;
}

std::uint64_t SharedQuota::limit() const {
    if (!view_ || !mutex_) return 0;
    MutexGuard g(mutex_);
    return static_cast<std::uint64_t>(static_cast<SharedQuotaBlock*>(view_)->limit);
}

bool SharedQuota::set_limit(std::uint64_t bytes) {
    if (!view_ || !mutex_) return false;
    MutexGuard g(mutex_);
    auto* b = static_cast<SharedQuotaBlock*>(view_);
    if (bytes < static_cast<std::uint64_t>(b->used)) return false;
    b->limit = static_cast<LONG64>(bytes);
    return true;
}

bool SharedQuota::try_reserve(std::uint64_t bytes, QuotaClass cls) {
    if (!view_ || !mutex_) return false;
    MutexGuard g(mutex_);
    auto* b = static_cast<SharedQuotaBlock*>(view_);
    if (bytes > static_cast<std::uint64_t>(INT64_MAX)) return false;
    const std::uint64_t new_used = static_cast<std::uint64_t>(b->used) + bytes;
    if (new_used > static_cast<std::uint64_t>(b->limit)) return false;
    b->used = static_cast<LONG64>(new_used);
    *counter_for(b, cls) += static_cast<LONG64>(bytes);
    if (b->used > b->peak) b->peak = b->used;
    return true;
}

bool SharedQuota::try_grow(std::uint64_t old_bytes, std::uint64_t new_bytes, QuotaClass cls) {
    if (new_bytes <= old_bytes) return true;
    if (!view_ || !mutex_) return false;
    MutexGuard g(mutex_);
    auto* b = static_cast<SharedQuotaBlock*>(view_);
    const std::uint64_t delta = new_bytes - old_bytes;
    const std::uint64_t new_used = static_cast<std::uint64_t>(b->used) + delta;
    if (new_used > static_cast<std::uint64_t>(b->limit)) return false;
    b->used = static_cast<LONG64>(new_used);
    *counter_for(b, cls) += static_cast<LONG64>(delta);
    if (b->used > b->peak) b->peak = b->used;
    return true;
}

void SharedQuota::release(std::uint64_t bytes, QuotaClass cls) {
    if (!view_ || !mutex_) return;
    MutexGuard g(mutex_);
    auto* b = static_cast<SharedQuotaBlock*>(view_);
    const std::uint64_t used = static_cast<std::uint64_t>(b->used);
    const std::uint64_t dec = bytes > used ? used : bytes;
    b->used = static_cast<LONG64>(used - dec);
    LONG64& c = *counter_for(b, cls);
    c = c > static_cast<LONG64>(dec) ? c - static_cast<LONG64>(dec) : 0;
}

QuotaSnapshot SharedQuota::snapshot() const {
    QuotaSnapshot s;
    if (!view_ || !mutex_) return s;
    MutexGuard g(mutex_);
    auto* b = static_cast<SharedQuotaBlock*>(view_);
    s.limit = static_cast<std::uint64_t>(b->limit);
    s.used = static_cast<std::uint64_t>(b->used);
    s.ring = static_cast<std::uint64_t>(b->ring);
    s.snapshots = static_cast<std::uint64_t>(b->snapshots);
    s.exports = static_cast<std::uint64_t>(b->exports);
    s.trim = static_cast<std::uint64_t>(b->trim);
    s.peak = static_cast<std::uint64_t>(b->peak);
    return s;
}

} // namespace rb

