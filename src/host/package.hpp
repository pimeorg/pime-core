#ifndef PIME_HOST_PACKAGE_HPP
#define PIME_HOST_PACKAGE_HPP

#include <pime/abi.h>

#include <map>
#include <string>
#include <vector>

#include "codec/manifest.hpp"
#include "codec/package.hpp"
#include "util/semver.hpp"

namespace pime::host {

struct PackageConfig {
    std::string plugin_dir;
    std::string trust_store;
    /* Writable directory for the package hash cache. Empty disables the
     * cache (every scan re-hashes files). Ignored when strict_signature is
     * set, so a cached hash can never mask a tampered file. */
    std::string cache_dir;
    bool strict_signature = true;
    bool allow_insecure = false;
    SemVer core_version;
};

class PackageManager {
public:
    explicit PackageManager(PackageConfig config);
    ~PackageManager();

    void flush_hash_cache() const { save_hash_cache(); }

    pime_status scan(const std::string& dir, codec::Package* out) const;
    pime_status verify(const codec::Package& package) const;
    /* Verifies then atomically installs into plugin_dir/<id>/<version>. */
    pime_status install(const std::string& source_dir, codec::Package* out);
    pime_status install_scanned(const std::string& source_dir,
                                const codec::Package& scanned,
                                codec::Package* out);
    pime_status uninstall(const std::string& id, const std::string& version) const;

    std::string install_path(const std::string& id,
                             const std::string& version) const;

    const PackageConfig& config() const { return config_; }

    /* SHA-256 of one file, served from the persistent cache when size and
     * mtime are unchanged. Falls back to a fresh read+hash on a miss. */
    std::string hash_file(const std::string& path, uint64_t size,
                          uint64_t mtime) const;

private:
    struct RootKey {
        std::string key_id;
        std::string pem;
    };

    struct HashEntry {
        uint64_t size = 0;
        uint64_t mtime = 0;
        std::string sha256;
    };

    pime_status collect_files(const std::string& root,
                              const std::string& relative,
                              std::vector<codec::PackageFile>* files,
                              int depth) const;
    bool hash_cache_enabled() const;
    void load_hash_cache() const;
    void save_hash_cache() const;

    std::vector<RootKey> load_roots() const;
    bool revoked(const std::string& key_id) const;

    PackageConfig config_;
    mutable std::map<std::string, HashEntry> hash_cache_;
    mutable bool hash_cache_loaded_ = false;
    mutable bool hash_cache_dirty_ = false;
};

}  // namespace pime::host

#endif
