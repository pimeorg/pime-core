#include "platform.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>

#include <cstring>

namespace pime::platform {

namespace {

std::wstring to_wide(const std::string& path) {
    if (path.empty()) return {};
    UINT cp = CP_UTF8;
    DWORD flags = MB_ERR_INVALID_CHARS;
    int n = MultiByteToWideChar(cp, flags, path.data(),
                                static_cast<int>(path.size()), nullptr, 0);
    if (n <= 0) {
        cp = CP_ACP;
        flags = 0;
        n = MultiByteToWideChar(cp, flags, path.data(),
                                static_cast<int>(path.size()), nullptr, 0);
        if (n <= 0) return {};
    }
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(cp, flags, path.data(), static_cast<int>(path.size()),
                        out.data(), n);
    return out;
}

std::string to_utf8(const wchar_t* w) {
    if (!w || !*w) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(static_cast<size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), n, nullptr, nullptr);
    return out;
}

}  // namespace

int32_t timezone_offset_minutes() {
    TIME_ZONE_INFORMATION tz{};
    DWORD id = GetTimeZoneInformation(&tz);
    LONG bias = tz.Bias;
    if (id == TIME_ZONE_ID_DAYLIGHT) bias += tz.DaylightBias;
    else if (id == TIME_ZONE_ID_STANDARD) bias += tz.StandardBias;
    /* Windows bias is minutes west of UTC; return offset east of UTC. */
    return static_cast<int32_t>(-bias);
}

pime_status random_bytes(uint8_t* out, size_t len) {
    if (!out && len != 0) return PIME_INVALID;
    while (len > 0) {
        ULONG chunk = static_cast<ULONG>(len > 0x100000 ? 0x100000 : len);
        NTSTATUS st = BCryptGenRandom(nullptr, out, chunk,
                                      BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        if (st != 0) return PIME_RESOURCE;
        out += chunk;
        len -= chunk;
    }
    return PIME_OK;
}

bool wait_socket(intptr_t fd, bool for_write, uint32_t timeout_ms) {
    WSAPOLLFD entry{};
    entry.fd = static_cast<SOCKET>(fd);
    entry.events = for_write ? POLLOUT : POLLIN;
    const int result = WSAPoll(&entry, 1, static_cast<INT>(timeout_ms));
    return result > 0 && (entry.revents & (entry.events | POLLERR | POLLHUP)) != 0;
}

bool path_exists(const std::string& path) {
    const std::wstring w = to_wide(path);
    return !w.empty() && GetFileAttributesW(w.c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool is_directory(const std::string& path) {
    const std::wstring w = to_wide(path);
    if (w.empty()) return false;
    const DWORD attr = GetFileAttributesW(w.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

uint64_t file_size(const std::string& path) {
    const std::wstring w = to_wide(path);
    if (w.empty()) return 0;
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(w.c_str(), GetFileExInfoStandard, &fad)) return 0;
    if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return 0;
    return (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
}

pime_status read_file(const std::string& path, std::vector<uint8_t>* out) {
    if (!out) return PIME_INVALID;
    const std::wstring w = to_wide(path);
    if (w.empty()) return PIME_NOT_FOUND;
    HANDLE h = CreateFileW(
        w.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return PIME_NOT_FOUND;
    LARGE_INTEGER li{};
    if (!GetFileSizeEx(h, &li) || li.QuadPart < 0) {
        CloseHandle(h);
        return PIME_IO;
    }
    const size_t total = static_cast<size_t>(li.QuadPart);
    out->resize(total);
    size_t done = 0;
    while (done < total) {
        const DWORD chunk = static_cast<DWORD>(
            (total - done) > 0x40000000u ? 0x40000000u : (total - done));
        DWORD got = 0;
        if (!ReadFile(h, out->data() + done, chunk, &got, nullptr) || got == 0) {
            CloseHandle(h);
            return PIME_IO;
        }
        done += got;
    }
    CloseHandle(h);
    return PIME_OK;
}

pime_status read_file_range(const std::string& path, uint64_t offset,
                            uint64_t len, void* dst) {
    if (!dst && len > 0) return PIME_INVALID;
    const std::wstring w = to_wide(path);
    if (w.empty()) return PIME_NOT_FOUND;
    HANDLE h = CreateFileW(
        w.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return PIME_NOT_FOUND;
    LARGE_INTEGER pos{};
    pos.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN)) {
        CloseHandle(h);
        return PIME_IO;
    }
    uint8_t* p = static_cast<uint8_t*>(dst);
    uint64_t remaining = len;
    while (remaining > 0) {
        const DWORD chunk = static_cast<DWORD>(
            remaining > 0x40000000ull ? 0x40000000ull : remaining);
        DWORD got = 0;
        if (!ReadFile(h, p, chunk, &got, nullptr) || got != chunk) {
            CloseHandle(h);
            return PIME_IO;
        }
        p += got;
        remaining -= got;
    }
    CloseHandle(h);
    return PIME_OK;
}

pime_status write_file(const std::string& path, const void* data, size_t len,
                       bool append) {
    const std::wstring w = to_wide(path);
    if (w.empty()) return PIME_IO;
    HANDLE h = CreateFileW(
        w.c_str(), append ? FILE_APPEND_DATA : GENERIC_WRITE, FILE_SHARE_READ,
        nullptr, append ? OPEN_ALWAYS : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) return PIME_IO;
    const uint8_t* p = static_cast<const uint8_t*>(data);
    size_t done = 0;
    while (done < len) {
        const DWORD chunk = static_cast<DWORD>(
            (len - done) > 0x40000000u ? 0x40000000u : (len - done));
        DWORD written = 0;
        if (!WriteFile(h, p + done, chunk, &written, nullptr) ||
            written != chunk) {
            CloseHandle(h);
            return PIME_IO;
        }
        done += written;
    }
    CloseHandle(h);
    return PIME_OK;
}

pime_status replace_file(const std::string& from, const std::string& to) {
    const std::wstring wf = to_wide(from);
    const std::wstring wt = to_wide(to);
    if (wf.empty() || wt.empty()) return PIME_IO;
    const DWORD attr = GetFileAttributesW(wf.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) return PIME_NOT_FOUND;
    if ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        if (MoveFileExW(wf.c_str(), wt.c_str(), MOVEFILE_REPLACE_EXISTING))
            return PIME_OK;
    } else {
        if (MoveFileExW(wf.c_str(), wt.c_str(), 0)) return PIME_OK;
        remove_tree(to);
        if (MoveFileExW(wf.c_str(), wt.c_str(), 0)) return PIME_OK;
    }
    return PIME_IO;
}

pime_status copy_file(const std::string& from, const std::string& to) {
    const std::wstring wf = to_wide(from);
    const std::wstring wt = to_wide(to);
    if (wf.empty() || wt.empty()) return PIME_IO;
    auto ends_with = [](const std::wstring& s, const wchar_t* suf) {
        const size_t n = std::wcslen(suf);
        return s.size() >= n && _wcsicmp(s.c_str() + (s.size() - n), suf) == 0;
    };
    if (ends_with(wf, L".imebin") || ends_with(wf, L".pdict")) {
        DeleteFileW(wt.c_str());
        if (CreateHardLinkW(wt.c_str(), wf.c_str(), nullptr)) return PIME_OK;
    }
    return CopyFileW(wf.c_str(), wt.c_str(), FALSE) ? PIME_OK : PIME_IO;
}

pime_status list_directory(const std::string& path, std::vector<DirEntry>* out) {
    if (!out) return PIME_INVALID;
    std::wstring pattern = to_wide(path);
    if (pattern.empty()) return PIME_NOT_FOUND;
    if (pattern.back() != L'\\' && pattern.back() != L'/') pattern += L'\\';
    pattern += L'*';
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd,
                                   FindExSearchNameMatch, nullptr,
                                   FIND_FIRST_EX_LARGE_FETCH);
    if (find == INVALID_HANDLE_VALUE) return PIME_NOT_FOUND;
    do {
        if (fd.cFileName[0] == L'.' &&
            (fd.cFileName[1] == L'\0' ||
             (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0'))) {
            continue;
        }
        DirEntry de;
        de.name = to_utf8(fd.cFileName);
        de.is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (!de.is_dir) {
            de.size = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) |
                      fd.nFileSizeLow;
            de.mtime = (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime)
                        << 32) |
                       fd.ftLastWriteTime.dwLowDateTime;
        }
        out->push_back(std::move(de));
    } while (FindNextFileW(find, &fd));
    FindClose(find);
    return PIME_OK;
}

pime_status MappedFile::open(const std::string& path) {
    close();
    const std::wstring w = to_wide(path);
    if (w.empty()) return PIME_INVALID;
    HANDLE file = CreateFileW(
        w.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return PIME_NOT_FOUND;
    LARGE_INTEGER li{};
    if (!GetFileSizeEx(file, &li) || li.QuadPart < 0) {
        CloseHandle(file);
        return PIME_IO;
    }
    size_ = static_cast<uint64_t>(li.QuadPart);
    if (size_ == 0) {
        CloseHandle(file);
        open_ = true;
        return PIME_OK;
    }
    HANDLE mapping =
        CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!mapping) {
        CloseHandle(file);
        size_ = 0;
        return PIME_IO;
    }
    const void* view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
    CloseHandle(mapping);
    CloseHandle(file);
    if (!view) {
        size_ = 0;
        return PIME_IO;
    }
    data_ = static_cast<const uint8_t*>(view);
    open_ = true;
    return PIME_OK;
}

void MappedFile::close() {
    if (data_) {
        UnmapViewOfFile(data_);
        data_ = nullptr;
    }
    fallback_.clear();
    size_ = 0;
    open_ = false;
}

MappedFile::~MappedFile() { close(); }

pime_status Library::open(const std::string& path, std::string* error) {
    close();
    const std::wstring w = to_wide(path);
    HMODULE module = w.empty() ? nullptr : LoadLibraryW(w.c_str());
    if (!module) {
        if (error) *error = "LoadLibrary failed: " + std::to_string(GetLastError());
        return PIME_IO;
    }
    handle_ = reinterpret_cast<void*>(module);
    return PIME_OK;
}

void* Library::symbol(const char* name) {
    if (!handle_ || !name) return nullptr;
    return reinterpret_cast<void*>(
        GetProcAddress(reinterpret_cast<HMODULE>(handle_), name));
}

void Library::close() {
    if (handle_) {
        FreeLibrary(reinterpret_cast<HMODULE>(handle_));
        handle_ = nullptr;
    }
}

Library::~Library() { close(); }

}  // namespace pime::platform
