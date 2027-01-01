#include "common/bounded_file.h"

#include "common/util.h"

#include <algorithm>

namespace rb {

std::uint32_t allocation_unit_for(const std::filesystem::path& path) {
    wchar_t root[MAX_PATH + 1]{};
    if (!GetVolumePathNameW(path.c_str(), root, MAX_PATH)) return 4096;
    DWORD spc = 0, bps = 0, free_clusters = 0, total = 0;
    if (!GetDiskFreeSpaceW(root, &spc, &bps, &free_clusters, &total) || spc == 0 || bps == 0) return 4096;
    const std::uint64_t unit = static_cast<std::uint64_t>(spc) * bps;
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(unit, 0x1000000));
}

BoundedFile::~BoundedFile() { close(); }

bool BoundedFile::open(const std::filesystem::path& path, SharedQuota* quota, QuotaClass cls, std::uint64_t max_bytes,
                       bool delete_on_close, std::string* error) {
    close();
    if (!quota || !quota->valid()) {
        if (error) *error = "Журнал квоты недоступен";
        return false;
    }
    path_ = path;
    quota_ = quota;
    cls_ = cls;
    max_bytes_ = max_bytes;
    delete_on_close_ = delete_on_close;
    unit_ = allocation_unit_for(path);
    if (!path.has_parent_path() || !std::filesystem::is_directory(path.parent_path())) {
        if (error) *error = "Каталог временного файла не существует";
        return false;
    }
    DWORD flags = FILE_ATTRIBUTE_TEMPORARY | (delete_on_close ? FILE_FLAG_DELETE_ON_CLOSE : 0);
    h_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                     nullptr, CREATE_NEW, flags, nullptr);
    if (h_ == INVALID_HANDLE_VALUE) {
        h_ = nullptr;
        if (error) *error = "Не удалось создать временный файл (код " + std::to_string(GetLastError()) + ")";
        return false;
    }
    pos_ = 0;
    logical_size_ = 0;
    reserved_ = 0;
    return true;
}

bool BoundedFile::ensure_capacity(std::uint64_t needed, std::string* error) {
    if (needed <= reserved_) return true;
    if (needed > max_bytes_) {
        if (error) *error = "Достигнут предел размера файла";
        return false;
    }
    const std::uint64_t rounded = ((needed + unit_ - 1) / unit_) * unit_;
    if (rounded > max_bytes_) {
        if (error) *error = "Достигнут предел размера файла";
        return false;
    }
    if (!quota_ || !quota_->try_grow(reserved_, rounded, cls_)) {
        if (error) *error = "Недостаточно временной квоты";
        return false;
    }
    // Physically extend the allocation before the bytes are written.
    FILE_END_OF_FILE_INFO eof{};
    eof.EndOfFile.QuadPart = static_cast<LONGLONG>(rounded);
    if (!SetFileInformationByHandle(h_, FileEndOfFileInfo, &eof, sizeof(eof))) {
        const DWORD e = GetLastError();
        quota_->release(rounded - reserved_, cls_);
        if (error) *error = "Не удалось зарезервировать место на диске (код " + std::to_string(e) + ")";
        return false;
    }
    FILE_STANDARD_INFO info{};
    if (GetFileInformationByHandleEx(h_, FileStandardInfo, &info, sizeof(info))) {
        const auto actual = static_cast<std::uint64_t>(info.AllocationSize.QuadPart);
        if (actual > rounded) {
            if (!quota_->try_grow(rounded, actual, cls_)) {
                eof.EndOfFile.QuadPart = 0;
                SetFileInformationByHandle(h_, FileEndOfFileInfo, &eof, sizeof(eof));
                quota_->release(rounded - reserved_, cls_);
                if (error) *error = "Файловая система выделила больше квоты, чем разрешено";
                return false;
            }
            reserved_ = actual;
            return true;
        }
    }
    reserved_ = rounded;
    return true;
}

bool BoundedFile::write(const void* data, std::size_t size, std::string* error) {
    if (!valid()) {
        if (error) *error = "Файл не открыт";
        return false;
    }
    if (size == 0) return true;
    const std::uint64_t end = static_cast<std::uint64_t>(pos_) + size;
    if (end < static_cast<std::uint64_t>(pos_)) {
        if (error) *error = "Переполнение позиции файла";
        return false;
    }
    if (!ensure_capacity(end, error)) return false;
    // Restore the position after capacity extension changed EOF, not the pointer.
    LARGE_INTEGER li{};
    li.QuadPart = pos_;
    if (!SetFilePointerEx(h_, li, nullptr, FILE_BEGIN)) {
        if (error) *error = "Не удалось установить позицию файла";
        return false;
    }
    const auto* p = static_cast<const std::uint8_t*>(data);
    std::size_t left = size;
    while (left > 0) {
        DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(left, 0x10000000));
        DWORD written = 0;
        if (!WriteFile(h_, p, chunk, &written, nullptr) || written == 0) {
            if (error) *error = "Ошибка записи файла (код " + std::to_string(GetLastError()) + ")";
            return false;
        }
        p += written;
        left -= written;
        pos_ += written;
    }
    if (end > logical_size_) logical_size_ = end;
    return true;
}

bool BoundedFile::seek(std::int64_t offset, DWORD origin, std::string* error) {
    if (!valid()) {
        if (error) *error = "Файл не открыт";
        return false;
    }
    std::int64_t base = 0;
    switch (origin) {
        case FILE_BEGIN: base = 0; break;
        case FILE_CURRENT: base = pos_; break;
        case FILE_END: base = static_cast<std::int64_t>(logical_size_); break;
        default: if (error) *error = "Неподдерживаемый origin"; return false;
    }
    const std::int64_t np = base + offset;
    if (np < 0 || np > static_cast<std::int64_t>(max_bytes_)) {
        if (error) *error = "Seek за пределы файла";
        return false;
    }
    // Seeking past EOF is allowed for sparse logical layout; capacity is reserved only on write.
    LARGE_INTEGER li{};
    li.QuadPart = np;
    if (!SetFilePointerEx(h_, li, nullptr, FILE_BEGIN)) {
        if (error) *error = "Ошибка позиционирования";
        return false;
    }
    pos_ = np;
    return true;
}

bool BoundedFile::read_at(std::uint64_t offset, void* data, std::size_t size, std::size_t* got) const {
    if (got) *got = 0;
    if (!valid()) return false;
    if (offset >= logical_size_) return true;
    const std::size_t avail = static_cast<std::size_t>(std::min<std::uint64_t>(size, logical_size_ - offset));
    OVERLAPPED ov{};
    ov.Offset = static_cast<DWORD>(offset & 0xFFFFFFFFull);
    ov.OffsetHigh = static_cast<DWORD>(offset >> 32);
    DWORD n = 0;
    if (!ReadFile(h_, data, static_cast<DWORD>(avail), &n, &ov)) return false;
    if (got) *got = n;
    return true;
}

bool BoundedFile::truncate_logical(std::uint64_t size, std::string* error) {
    if (!valid()) {
        if (error) *error = "Файл не открыт";
        return false;
    }
    if (size > reserved_) {
        if (!ensure_capacity(size, error)) return false;
    }
    FILE_END_OF_FILE_INFO eof{};
    eof.EndOfFile.QuadPart = static_cast<LONGLONG>(size);
    if (!SetFileInformationByHandle(h_, FileEndOfFileInfo, &eof, sizeof(eof))) {
        if (error) *error = "Не удалось изменить логический размер";
        return false;
    }
    logical_size_ = size;
    if (static_cast<std::uint64_t>(pos_) > size) pos_ = static_cast<std::int64_t>(size);
    return true;
}

bool BoundedFile::seal(std::string* error) {
    if (!valid()) {
        if (error) *error = "Файл не открыт";
        return false;
    }
    FILE_END_OF_FILE_INFO eof{};
    eof.EndOfFile.QuadPart = static_cast<LONGLONG>(logical_size_);
    if (!SetFileInformationByHandle(h_, FileEndOfFileInfo, &eof, sizeof(eof))) {
        if (error) *error = "Не удалось зафиксировать размер файла";
        return false;
    }
    FILE_STANDARD_INFO info{};
    if (!GetFileInformationByHandleEx(h_, FileStandardInfo, &info, sizeof(info))) {
        if (error) *error = "Не удалось получить AllocationSize";
        return false;
    }
    const auto actual = static_cast<std::uint64_t>(info.AllocationSize.QuadPart);
    if (actual > reserved_ && quota_) {
        if (!quota_->try_grow(reserved_, actual, cls_)) {
            if (error) *error = "Итоговый AllocationSize превышает квоту";
            return false;
        }
        reserved_ = actual;
    } else if (actual < reserved_ && quota_) {
        quota_->release(reserved_ - actual, cls_);
        reserved_ = actual;
    }
    return true;
}

bool BoundedFile::flush(std::string* error) {
    if (!valid()) return false;
    if (!FlushFileBuffers(h_)) {
        if (error) *error = "FlushFileBuffers завершился ошибкой";
        return false;
    }
    return true;
}

void BoundedFile::release_all() {
    if (quota_ && reserved_ > 0) quota_->release(reserved_, cls_);
    reserved_ = 0;
}

std::uint64_t BoundedFile::close_keeping_quota() {
    if (h_ && h_ != INVALID_HANDLE_VALUE) {
        FILE_END_OF_FILE_INFO eof{};
        eof.EndOfFile.QuadPart = static_cast<LONGLONG>(logical_size_);
        SetFileInformationByHandle(h_, FileEndOfFileInfo, &eof, sizeof(eof));
        if (delete_on_close_) {
            FILE_DISPOSITION_INFO di{};
            di.DeleteFile = TRUE;
            SetFileInformationByHandle(h_, FileDispositionInfo, &di, sizeof(di));
        }
        CloseHandle(h_);
    }
    h_ = nullptr;
    if (delete_on_close_ && !path_.empty()) DeleteFileW(path_.c_str());
    const std::uint64_t keep = reserved_;
    reserved_ = 0;
    return keep;
}

void BoundedFile::close() {
    if (h_ && h_ != INVALID_HANDLE_VALUE) {
        // Finalize logical EOF so trailing preallocated zeros never leak into the file.
        FILE_END_OF_FILE_INFO eof{};
        eof.EndOfFile.QuadPart = static_cast<LONGLONG>(logical_size_);
        SetFileInformationByHandle(h_, FileEndOfFileInfo, &eof, sizeof(eof));
        if (delete_on_close_) {
            FILE_DISPOSITION_INFO di{};
            di.DeleteFile = TRUE;
            SetFileInformationByHandle(h_, FileDispositionInfo, &di, sizeof(di));
        }
        CloseHandle(h_);
    }
    h_ = nullptr;
    release_all();
    if (delete_on_close_ && !path_.empty()) DeleteFileW(path_.c_str());
}

} // namespace rb
