#ifndef PIME_CAPABILITIES_ASSET_HPP
#define PIME_CAPABILITIES_ASSET_HPP

#include <pime/abi.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "phl/handle.hpp"
#include "platform/platform.hpp"

namespace pime::cap {

struct Asset {
    std::string path;      /* absolute path on disk */
    uint64_t size = 0;     /* known at open; read() serves ranges from OS mapping */
    std::shared_ptr<platform::MappedFile> mapped;
    std::vector<uint8_t> data; /* fallback materialized lazily by map() only */
    bool loaded = false;
};

/* Read-only assets under the plugin package's assets/ directory. */
class AssetService {
public:
    pime_status list(const std::string& root, std::vector<std::string>* out);
    pime_status open(const std::string& root, const std::string& path,
                     uint64_t* handle);
    pime_status size(uint64_t handle, uint64_t* size) const;
    pime_status read(uint64_t handle, uint32_t offset, uint32_t len, void* out,
                     uint32_t cap, uint32_t* out_len) const;
    pime_status map(uint64_t handle, const void** ptr, uint32_t* size) const;
    /* Reads the whole asset straight into `dst` (e.g. guest linear memory),
     * with no intermediate host buffer. Caller must pass cap >= size. */
    pime_status stream(uint64_t handle, void* dst, uint32_t cap,
                       uint32_t* out_len) const;
    pime_status close(uint64_t handle);

private:
    phl::HandleRegistry<Asset> assets_;
    mutable std::mutex map_mutex_;
    mutable std::unordered_map<std::string, std::weak_ptr<platform::MappedFile>>
        mapped_by_path_;
};

}  // namespace pime::cap

#endif
