#ifndef PIME_CAPABILITIES_WORKSPACE_HPP
#define PIME_CAPABILITIES_WORKSPACE_HPP

#include <pime/abi.h>

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "codec/cbor.hpp"

namespace pime::cap {

/* Shared key/value area for one chain invocation. Writes stage into a delta
 * and become visible to downstream plugins only after commit(). Values are
 * stored in pre-encoded CBOR form so hot-path chain dispatch copies raw slices
 * without constructing or re-encoding codec::Value trees. */
class Workspace {
public:
    explicit Workspace(uint32_t max_bytes = 256 * 1024);

    void reset();
    pime_status set(const std::string& alias, const std::string& key,
                    const codec::Value& value);
    pime_status set_raw(std::string_view alias, std::string_view key,
                        const uint8_t* cbor_val, size_t cbor_len);
    bool get(const std::string& key, codec::Value* out) const;
    bool get_self(const std::string& alias, const std::string& key,
                  codec::Value* out) const;
    codec::Value delta() const;
    pime_status commit();
    void discard();
    codec::Value snapshot() const;
    bool has_staged() const { return !staged_.empty(); }

    /* Encodes the committed map straight from stored raw CBOR slices, ordering
     * small scalar keys first and larger arrays (candidates) last in reverse
     * write order so downstream plugins find scalars and the latest candidate
     * list with minimal CBOR skipping. */
    void encode_snapshot(std::vector<uint8_t>* out) const;

    static std::string full_key(const std::string& alias, const std::string& key);
    static bool valid_full_key(const std::string& key, std::string* alias);

private:
    struct Entry {
        std::vector<uint8_t> key_wire;
        std::vector<uint8_t> val_wire;
        uint64_t order = 0;
        uint64_t accounted_size = 0;
    };

    static void encode_text_wire(std::string_view text, std::vector<uint8_t>* out);

    uint32_t max_bytes_;
    uint64_t used_ = 0;
    uint64_t seq_ = 0;
    std::unordered_map<std::string, Entry> values_;
    std::unordered_map<std::string, Entry> staged_;
};

}  // namespace pime::cap

#endif
