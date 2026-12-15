#ifndef PIME_PLATFORM_PLATFORM_HPP
#define PIME_PLATFORM_PLATFORM_HPP

#include <pime/abi.h>

#include <cstdint>
#include <string>
#include <vector>

namespace pime::platform {

/* e.g. "windows-x64", "macos-arm64", "linux-x64" */
const char* current_platform();
const char* module_extension();

uint64_t monotonic_ms();
uint64_t wall_ms();
int32_t timezone_offset_minutes();
void sleep_ms(uint32_t ms);
void yield_thread();

pime_status random_bytes(uint8_t* out, size_t len);

/* Waits for a socket to become readable (or writable). Returns false on
 * timeout or error. Used by the transport adapters; no blocking fd I/O. */
bool wait_socket(intptr_t fd, bool for_write, uint32_t timeout_ms);

/* filesystem */
struct DirEntry {
    std::string name;
    bool is_dir = false;
    uint64_t size = 0;
    /* Last-write time as a filesystem-native tick count. Only used as a
     * change detector (e.g. package hash cache keys), never compared across
     * machines. */
    uint64_t mtime = 0;
};

bool path_exists(const std::string& path);
bool is_directory(const std::string& path);
pime_status read_file(const std::string& path, std::vector<uint8_t>* out);
/* Reads `len` bytes at `offset` straight into `dst` (no intermediate buffer). */
pime_status read_file_range(const std::string& path, uint64_t offset,
                            uint64_t len, void* dst);
pime_status read_text_file(const std::string& path, std::string* out);
pime_status write_file(const std::string& path, const void* data, size_t len,
                       bool append = false);
pime_status create_directories(const std::string& path);
pime_status list_directory(const std::string& path, std::vector<DirEntry>* out);
pime_status remove_file(const std::string& path);
pime_status remove_tree(const std::string& path);
/* Atomically replaces destination when the platform supports it. */
pime_status replace_file(const std::string& from, const std::string& to);
pime_status copy_file(const std::string& from, const std::string& to);
uint64_t file_size(const std::string& path);

std::string path_join(const std::string& a, const std::string& b);
std::string path_parent(const std::string& path);
std::string path_filename(const std::string& path);
std::string path_absolute(const std::string& path);
std::string current_directory();

/* read-only memory-mapped file */
class MappedFile {
public:
    MappedFile() = default;
    ~MappedFile();
    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;

    pime_status open(const std::string& path);
    void close();
    const uint8_t* data() const { return data_; }
    uint64_t size() const { return size_; }
    bool is_open() const { return open_; }

private:
    const uint8_t* data_ = nullptr;
    uint64_t size_ = 0;
    bool open_ = false;
    std::vector<uint8_t> fallback_;
};

/* dynamic library */
class Library {
public:
    Library() = default;
    ~Library();
    Library(const Library&) = delete;
    Library& operator=(const Library&) = delete;
    Library(Library&& other) noexcept : handle_(other.handle_) {
        other.handle_ = nullptr;
    }
    Library& operator=(Library&& other) noexcept {
        if (this != &other) {
            close();
            handle_ = other.handle_;
            other.handle_ = nullptr;
        }
        return *this;
    }

    pime_status open(const std::string& path, std::string* error);
    void* symbol(const char* name);
    void close();
    bool is_open() const { return handle_ != nullptr; }

private:
    void* handle_ = nullptr;
};

}  // namespace pime::platform

#endif
