#include "asset.hpp"

#include <cstring>

#include "platform/platform.hpp"
#include "util/string_util.hpp"

namespace pime::cap {

namespace {

pime_status collect_files(const std::string& root, const std::string& relative,
                          std::vector<std::string>* out, int depth) {
    if (depth > 8) return PIME_OK;
    const std::string dir = relative.empty() ? root : platform::path_join(root, relative);
    std::vector<platform::DirEntry> entries;
    pime_status st = platform::list_directory(dir, &entries);
    if (st != PIME_OK) return st;
    for (const auto& entry : entries) {
        const std::string child =
            relative.empty() ? entry.name : relative + "/" + entry.name;
        if (entry.is_dir) {
            collect_files(root, child, out, depth + 1);
        } else {
            out->push_back(child);
        }
    }
    return PIME_OK;
}

}  // namespace

pime_status AssetService::list(const std::string& root,
                               std::vector<std::string>* out) {
    if (!out) return PIME_INVALID;
    out->clear();
    return collect_files(root, "", out, 0);
}

pime_status AssetService::open(const std::string& root, const std::string& path,
                               uint64_t* handle) {
    if (!handle || !is_safe_relative_path(path)) return PIME_INVALID;
    const std::string full = platform::path_join(root, path);
    if (!platform::path_exists(full)) return PIME_NOT_FOUND;
    auto asset = std::make_shared<Asset>();
    asset->path = full;
    asset->size = platform::file_size(full);
    *handle = assets_.insert(asset);
    return *handle ? PIME_OK : PIME_NO_MEMORY;
}

pime_status AssetService::size(uint64_t handle, uint64_t* size) const {
    if (!size) return PIME_INVALID;
    auto asset = assets_.get(handle, nullptr);
    if (!asset) return PIME_STALE;
    *size = asset->size;
    return PIME_OK;
}

pime_status AssetService::read(uint64_t handle, uint32_t offset, uint32_t len,
                               void* out, uint32_t cap,
                               uint32_t* out_len) const {
    if (!out_len) return PIME_INVALID;
    auto asset = assets_.get(handle, nullptr);
    if (!asset) return PIME_STALE;
    if (offset > asset->size) return PIME_INVALID;
    /* `len` is the caller's chunk size, not "everything up to EOF": large
     * dictionaries are read in pieces because one host reply is capped. */
    const uint64_t remaining = asset->size - offset;
    const uint32_t take =
        remaining < len ? static_cast<uint32_t>(remaining) : len;
    *out_len = take;
    if (take > cap) return PIME_BUFFER_TOO_SMALL;
    if (take && !out) return PIME_INVALID;
    if (take == 0) return PIME_OK;
    /* A read must not materialize the whole asset: a full pinyin dictionary
     * is ~45 MB, and plugins ask for 4 KB blocks. Only `map` needs the full
     * buffer; when it has already been loaded, serve the copy from memory. */
    if (asset->loaded) {
        std::memcpy(out, asset->data.data() + offset, take);
        return PIME_OK;
    }
    return platform::read_file_range(asset->path, offset, take, out);
}

pime_status AssetService::map(uint64_t handle, const void** ptr,
                              uint32_t* size) const {
    if (!ptr || !size) return PIME_INVALID;
    auto asset = assets_.get(handle, nullptr);
    if (!asset) return PIME_STALE;
    if (!asset->loaded) {
        pime_status st = platform::read_file(asset->path, &asset->data);
        if (st != PIME_OK) return st;
        asset->loaded = true;
    }
    *ptr = asset->data.data();
    *size = static_cast<uint32_t>(asset->data.size());
    return PIME_OK;
}

pime_status AssetService::stream(uint64_t handle, void* dst, uint32_t cap,
                                 uint32_t* out_len) const {
    if (!out_len) return PIME_INVALID;
    auto asset = assets_.get(handle, nullptr);
    if (!asset) return PIME_STALE;
    *out_len = static_cast<uint32_t>(asset->size);
    if (asset->size > cap) return PIME_BUFFER_TOO_SMALL;
    if (asset->size == 0) return PIME_OK;
    if (!dst) return PIME_INVALID;
    return platform::read_file_range(asset->path, 0, asset->size, dst);
}

pime_status AssetService::close(uint64_t handle) { return assets_.erase(handle); }

}  // namespace pime::cap
