#include "package.hpp"

#include <algorithm>
#include <cstdlib>
#include <string_view>

#include "capabilities/crypto/crypto.hpp"
#include "platform/platform.hpp"
#include "util/sha256.hpp"
#include "util/string_util.hpp"

namespace pime::host {

namespace {

bool allowed_file(const std::string& path) {
    if (path == "manifest.yaml" || path == "SIGNATURE") return true;
    if (path == "plugin.wasm" || path == "plugin.lua") return true;
    if (path == "plugin.dll" || path == "plugin.so" || path == "plugin.dylib")
        return true;
    if (path.rfind("assets/", 0) == 0) return true;
    if (path.rfind("models/", 0) == 0) return true;
    return false;
}

std::string trim_line(std::string_view line) {
    return std::string(trim_view(line));
}

}  // namespace

PackageManager::PackageManager(PackageConfig config) : config_(std::move(config)) {}

PackageManager::~PackageManager() { save_hash_cache(); }

bool PackageManager::hash_cache_enabled() const {
    return !config_.cache_dir.empty() && !config_.strict_signature;
}

std::string PackageManager::hash_file(const std::string& path, uint64_t size,
                                      uint64_t mtime) const {
    const bool use_cache = hash_cache_enabled();
    std::string key;
    if (use_cache) {
        load_hash_cache();
        key = platform::path_absolute(path);
        const auto it = hash_cache_.find(key);
        if (it != hash_cache_.end() && it->second.size == size &&
            it->second.mtime == mtime) {
            return it->second.sha256;
        }
    }
    platform::MappedFile mf;
    if (mf.open(path) != PIME_OK) return std::string();
    std::string sha =
        crypto_hash::hex(crypto_hash::sha256(mf.data(), static_cast<size_t>(mf.size())));
    if (use_cache) {
        hash_cache_[key] = HashEntry{size, mtime, sha};
        hash_cache_dirty_ = true;
    }
    return sha;
}

void PackageManager::load_hash_cache() const {
    if (hash_cache_loaded_ || !hash_cache_enabled()) return;
    hash_cache_loaded_ = true;
    std::string text;
    if (platform::read_text_file(
            platform::path_join(config_.cache_dir, "plugin-hash-cache.txt"),
            &text) != PIME_OK) {
        return;
    }
    size_t start = 0;
    while (start < text.size()) {
        size_t end = text.find('\n', start);
        if (end == std::string::npos) end = text.size();
        const std::string_view line(text.data() + start, end - start);
        start = end + 1;
        const size_t t1 = line.find('\t');
        const size_t t2 = t1 == std::string_view::npos ? t1 : line.find('\t', t1 + 1);
        const size_t t3 = t2 == std::string_view::npos ? t2 : line.find('\t', t2 + 1);
        if (t1 == std::string_view::npos || t2 == std::string_view::npos ||
            t3 == std::string_view::npos) {
            continue;
        }
        HashEntry entry;
        entry.mtime = std::strtoull(std::string(line.substr(0, t1)).c_str(), nullptr, 10);
        entry.size = std::strtoull(
            std::string(line.substr(t1 + 1, t2 - t1 - 1)).c_str(), nullptr, 10);
        entry.sha256 = std::string(line.substr(t2 + 1, t3 - t2 - 1));
        const std::string path(line.substr(t3 + 1));
        if (entry.sha256.size() == 64 && !path.empty()) {
            hash_cache_[path] = std::move(entry);
        }
    }
}

void PackageManager::save_hash_cache() const {
    if (!hash_cache_enabled() || !hash_cache_dirty_) return;
    std::string out;
    for (const auto& kv : hash_cache_) {
        out += std::to_string(kv.second.mtime);
        out += '\t';
        out += std::to_string(kv.second.size);
        out += '\t';
        out += kv.second.sha256;
        out += '\t';
        out += kv.first;
        out += '\n';
    }
    platform::create_directories(config_.cache_dir);
    if (platform::write_file(
            platform::path_join(config_.cache_dir, "plugin-hash-cache.txt"),
            out.data(), out.size()) == PIME_OK) {
        hash_cache_dirty_ = false;
    }
}

pime_status PackageManager::collect_files(
    const std::string& root, const std::string& relative,
    std::vector<codec::PackageFile>* files, int depth) const {
    if (depth > 8) return PIME_INVALID;
    const std::string dir = relative.empty() ? root : platform::path_join(root, relative);
    std::vector<platform::DirEntry> entries;
    pime_status st = platform::list_directory(dir, &entries);
    if (st != PIME_OK) return st;
    for (const auto& entry : entries) {
        const std::string child =
            relative.empty() ? entry.name : relative + "/" + entry.name;
        if (!is_safe_relative_path(child)) return PIME_CORRUPT;
        if (entry.is_dir) {
            st = collect_files(root, child, files, depth + 1);
            if (st != PIME_OK) return st;
            continue;
        }
        if (!allowed_file(child)) return PIME_CORRUPT;
        codec::PackageFile file;
        file.path = child;
        file.size = entry.size;
        file.sha256 = hash_file(platform::path_join(root, child), entry.size,
                                entry.mtime);
        if (file.sha256.size() != 64) return PIME_IO;
        files->push_back(std::move(file));
    }
    return PIME_OK;
}

std::string PackageManager::install_path(const std::string& id,
                                         const std::string& version) const {
    return platform::path_join(platform::path_join(config_.plugin_dir, id), version);
}

pime_status PackageManager::scan(const std::string& dir, codec::Package* out) const {
    if (!out || !platform::is_directory(dir)) return PIME_NOT_FOUND;
    codec::Package package;
    package.dir = platform::path_absolute(dir);

    std::string manifest_text;
    pime_status st =
        platform::read_text_file(platform::path_join(dir, "manifest.yaml"), &manifest_text);
    if (st != PIME_OK) return PIME_NOT_FOUND;
    package.manifest = codec::parse_manifest(manifest_text);
    if (!package.manifest.valid) {
        out->error = package.manifest.error;
        return PIME_CORRUPT;
    }
    st = codec::validate_manifest(package.manifest, config_.core_version);
    if (st != PIME_OK) {
        out->error = "manifest validation failed";
        return st;
    }
    st = collect_files(dir, "", &package.files, 0);
    if (st != PIME_OK) {
        out->error = "invalid package layout";
        return st;
    }
    std::sort(package.files.begin(), package.files.end(),
              [](const auto& a, const auto& b) { return a.path < b.path; });

    bool has_entry = false;
    for (const auto& file : package.files) {
        if (file.path == "plugin.wasm" || file.path == "plugin.lua" ||
            file.path == "plugin.dll" || file.path == "plugin.so" ||
            file.path == "plugin.dylib")
            has_entry = true;
    }
    if (!has_entry) {
        out->error = "plugin entry file missing";
        return PIME_CORRUPT;
    }

    std::string sig_text;
    if (platform::read_text_file(platform::path_join(dir, "SIGNATURE"), &sig_text) ==
        PIME_OK) {
        st = codec::parse_signature(sig_text, &package.signature);
        if (st != PIME_OK) return PIME_CORRUPT;
        package.has_signature = true;
        package.manifest.signature.alg = package.signature.alg;
        package.manifest.signature.key_id = package.signature.key_id;
    }
    package.code_hash = codec::compute_code_hash(package);
    package.valid = true;
    *out = std::move(package);
    return PIME_OK;
}

std::vector<PackageManager::RootKey> PackageManager::load_roots() const {
    std::vector<RootKey> keys;
    if (config_.trust_store.empty()) return keys;
    std::string text;
    if (platform::read_text_file(platform::path_join(config_.trust_store, "roots.pem"),
                                 &text) != PIME_OK)
        return keys;
    std::string current_id;
    std::string pem;
    bool in_key = false;
    size_t start = 0;
    while (start <= text.size()) {
        size_t end = text.find('\n', start);
        if (end == std::string::npos) end = text.size();
        std::string line = trim_line(std::string_view(text).substr(start, end - start));
        if (line.rfind("# key_id:", 0) == 0) {
            current_id = trim_line(line.substr(9));
        } else if (line == "-----BEGIN PUBLIC KEY-----") {
            in_key = true;
            pem = line + "\n";
        } else if (in_key) {
            pem += line + "\n";
            if (line == "-----END PUBLIC KEY-----") {
                keys.push_back(RootKey{current_id, pem});
                current_id.clear();
                pem.clear();
                in_key = false;
            }
        }
        if (end == text.size()) break;
        start = end + 1;
    }
    return keys;
}

bool PackageManager::revoked(const std::string& key_id) const {
    if (config_.trust_store.empty()) return false;
    std::string text;
    if (platform::read_text_file(platform::path_join(config_.trust_store, "revoked.txt"),
                                 &text) != PIME_OK)
        return false;
    size_t start = 0;
    while (start <= text.size()) {
        size_t end = text.find('\n', start);
        if (end == std::string::npos) end = text.size();
        std::string line = trim_line(std::string_view(text).substr(start, end - start));
        if (!line.empty() && line.front() != '#' && line == key_id) return true;
        if (end == text.size()) break;
        start = end + 1;
    }
    return false;
}

pime_status PackageManager::verify(const codec::Package& package) const {
    if (!package.valid) return PIME_CORRUPT;
    if (!config_.strict_signature) {
        return config_.allow_insecure ? PIME_OK : PIME_DENIED;
    }
    if (!package.has_signature) return PIME_DENIED;
    if (revoked(package.signature.key_id)) return PIME_DENIED;
    const std::vector<RootKey> keys = load_roots();
    if (keys.empty()) return PIME_DENIED;
    if (!cap::crypto::have_openssl()) return PIME_UNSUPPORTED;

    const std::vector<uint8_t> payload = codec::package_signing_payload(package);
    bool matched_key = false;
    for (const auto& key : keys) {
        if (!key.key_id.empty() && key.key_id != package.signature.key_id) continue;
        matched_key = true;
        pime_status st = cap::crypto::verify_signature(
            key.pem, package.signature.alg, payload.data(), payload.size(),
            package.signature.bytes.data(), package.signature.bytes.size());
        if (st == PIME_OK) return PIME_OK;
    }
    return matched_key ? PIME_DENIED : PIME_NOT_FOUND;
}

pime_status PackageManager::install(const std::string& source_dir,
                                    codec::Package* out) {
    if (!out) return PIME_INVALID;
    codec::Package package;
    pime_status st = scan(source_dir, &package);
    if (st != PIME_OK) {
        *out = std::move(package);
        return st;
    }
    return install_scanned(source_dir, package, out);
}

pime_status PackageManager::install_scanned(const std::string& source_dir,
                                            const codec::Package& package,
                                            codec::Package* out) {
    if (!out) return PIME_INVALID;
    pime_status st = verify(package);
    if (st != PIME_OK) return st;

    const std::string target = install_path(package.manifest.id, package.manifest.version);
    const std::string sidecar = target + ".codehash";
    if (platform::is_directory(target)) {
        std::string recorded;
        if (platform::read_text_file(sidecar, &recorded) == PIME_OK &&
            trim_line(recorded) == package.code_hash) {
            *out = package;
            out->dir = platform::path_absolute(target);
            return PIME_OK;
        }
        codec::Package existing;
        if (scan(target, &existing) == PIME_OK) {
            if (existing.code_hash == package.code_hash) {
                platform::write_file(sidecar, package.code_hash.data(),
                                     package.code_hash.size());
                *out = package;
                out->dir = platform::path_absolute(target);
                return PIME_OK;
            }
        }
        if (config_.strict_signature || !config_.allow_insecure) {
            return PIME_CORRUPT;
        }
        platform::remove_file(sidecar);
        platform::remove_tree(target);
    }

    const std::string tmp = target + ".tmp";
    platform::remove_tree(tmp);
    st = platform::create_directories(tmp);
    if (st != PIME_OK) return PIME_IO;
    for (const auto& file : package.files) {
        const std::string src = platform::path_join(source_dir, file.path);
        const std::string dest = platform::path_join(tmp, file.path);
        const std::string parent = platform::path_parent(dest);
        if (platform::create_directories(parent) != PIME_OK) {
            platform::remove_tree(tmp);
            return PIME_IO;
        }
        st = platform::copy_file(src, dest);
        if (st != PIME_OK) {
            platform::remove_tree(tmp);
            return st;
        }
    }
    st = platform::replace_file(tmp, target);
    if (st != PIME_OK) {
        platform::remove_tree(tmp);
        return st;
    }
    platform::write_file(sidecar, package.code_hash.data(),
                         package.code_hash.size());
    *out = package;
    out->dir = platform::path_absolute(target);
    return PIME_OK;
}

pime_status PackageManager::uninstall(const std::string& id,
                                      const std::string& version) const {
    const std::string path = install_path(id, version);
    if (!platform::is_directory(path)) return PIME_NOT_FOUND;
    platform::remove_file(path + ".codehash");
    return platform::remove_tree(path);
}

}  // namespace pime::host
