#include "workspace.hpp"

#include <algorithm>
#include <cstring>

namespace pime::cap {

namespace {

void append_head(uint8_t major, uint64_t value, std::vector<uint8_t>* out) {
    const uint8_t base = static_cast<uint8_t>(major << 5);
    if (value < 24) {
        out->push_back(static_cast<uint8_t>(base | value));
    } else if (value <= 0xff) {
        out->push_back(static_cast<uint8_t>(base | 24));
        out->push_back(static_cast<uint8_t>(value));
    } else if (value <= 0xffff) {
        out->push_back(static_cast<uint8_t>(base | 25));
        out->push_back(static_cast<uint8_t>(value >> 8));
        out->push_back(static_cast<uint8_t>(value));
    } else {
        out->push_back(static_cast<uint8_t>(base | 26));
        for (int shift = 24; shift >= 0; shift -= 8)
            out->push_back(static_cast<uint8_t>(value >> shift));
    }
}

}  // namespace

Workspace::Workspace(uint32_t max_bytes) : max_bytes_(max_bytes) {
    values_.reserve(32);
    staged_.reserve(8);
}

void Workspace::reset() {
    values_.clear();
    staged_.clear();
    used_ = 0;
    seq_ = 0;
}

std::string Workspace::full_key(const std::string& alias, const std::string& key) {
    std::string out;
    out.reserve(7 + alias.size() + 1 + key.size());
    out.append("plugin/", 7);
    out.append(alias);
    out.push_back('/');
    out.append(key);
    return out;
}

bool Workspace::valid_full_key(const std::string& key, std::string* alias) {
    const std::string prefix = "plugin/";
    if (key.rfind(prefix, 0) != 0) return false;
    size_t slash = key.find('/', prefix.size());
    if (slash == std::string::npos || slash == prefix.size()) return false;
    if (alias) *alias = key.substr(prefix.size(), slash - prefix.size());
    return true;
}

void Workspace::encode_text_wire(std::string_view text,
                                 std::vector<uint8_t>* out) {
    out->clear();
    out->reserve(text.size() + 3);
    append_head(3, text.size(), out);
    if (!text.empty()) {
        const size_t off = out->size();
        out->resize(off + text.size());
        std::memcpy(out->data() + off, text.data(), text.size());
    }
}

pime_status Workspace::set(const std::string& alias, const std::string& key,
                           const codec::Value& value) {
    std::vector<uint8_t> encoded;
    codec::encode(value, &encoded);
    return set_raw(alias, key, encoded.data(), encoded.size());
}

pime_status Workspace::set_raw(std::string_view alias, std::string_view key,
                               const uint8_t* cbor_val, size_t cbor_len) {
    if (alias.empty() || key.empty() || (!cbor_val && cbor_len > 0))
        return PIME_INVALID;
    std::string full;
    full.reserve(7 + alias.size() + 1 + key.size());
    full.append("plugin/", 7);
    full.append(alias.data(), alias.size());
    full.push_back('/');
    full.append(key.data(), key.size());

    auto old_staged = staged_.find(full);
    auto old = values_.find(full);

    /* Skip staging if identical bytes are already committed and unstaged. */
    if (old_staged == staged_.end() && old != values_.end() &&
        old->second.val_wire.size() == cbor_len &&
        (cbor_len == 0 ||
         std::memcmp(old->second.val_wire.data(), cbor_val, cbor_len) == 0)) {
        return PIME_OK;
    }

    const uint64_t add = full.size() + 8 + cbor_len;
    uint64_t existing = 0;
    if (old_staged != staged_.end()) {
        existing = old_staged->second.accounted_size;
    } else if (old != values_.end()) {
        existing = old->second.accounted_size;
    }
    const uint64_t next_used = used_ + add - existing;
    if (next_used > max_bytes_) {
        const uint64_t grown = std::max<uint64_t>(next_used, static_cast<uint64_t>(max_bytes_) * 2ull);
        max_bytes_ = grown > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(grown);
    }
    used_ = next_used;

    Entry entry;
    if (old != values_.end()) {
        entry.key_wire = old->second.key_wire;
    } else {
        encode_text_wire(full, &entry.key_wire);
    }
    entry.val_wire.assign(cbor_val, cbor_val + cbor_len);
    entry.order = ++seq_;
    entry.accounted_size = add;
    staged_[std::move(full)] = std::move(entry);
    return PIME_OK;
}

bool Workspace::get(const std::string& key, codec::Value* out) const {
    if (!out) return false;
    auto it = values_.find(key);
    if (it == values_.end()) return false;
    return codec::decode(it->second.val_wire.data(), it->second.val_wire.size(),
                         out) == PIME_OK;
}

bool Workspace::get_self(const std::string& alias, const std::string& key,
                         codec::Value* out) const {
    return get(full_key(alias, key), out);
}

codec::Value Workspace::delta() const {
    codec::Value arr = codec::Value::array_v();
    for (const auto& kv : staged_) {
        codec::Value entry = codec::Value::map_v();
        entry.set("k", codec::Value::text_v(kv.first));
        codec::Value decoded;
        if (codec::decode(kv.second.val_wire.data(), kv.second.val_wire.size(),
                          &decoded) == PIME_OK) {
            entry.set("v", std::move(decoded));
        }
        arr.push(std::move(entry));
    }
    return arr;
}

pime_status Workspace::commit() {
    for (auto& kv : staged_) values_[kv.first] = std::move(kv.second);
    staged_.clear();
    return PIME_OK;
}

void Workspace::discard() { staged_.clear(); }

codec::Value Workspace::snapshot() const {
    codec::Value map = codec::Value::map_v();
    for (const auto& kv : values_) {
        codec::Value decoded;
        if (codec::decode(kv.second.val_wire.data(), kv.second.val_wire.size(),
                          &decoded) == PIME_OK) {
            map.set(kv.first, std::move(decoded));
        }
    }
    return map;
}

void Workspace::encode_snapshot(std::vector<uint8_t>* out) const {
    if (!out) return;
    out->clear();
    if (values_.empty()) {
        out->push_back(0xA0);
        return;
    }

    std::vector<const Entry*> ordered;
    ordered.reserve(values_.size());
    size_t total = 9;
    for (const auto& kv : values_) {
        ordered.push_back(&kv.second);
        total += kv.second.key_wire.size() + kv.second.val_wire.size();
    }
    /* Small scalar keys first (ascending size, then write order) so every
     * plugin reading action/raw/complete/mode finds them in the first ~200 B;
     * large arrays (candidates) last in reverse write order so downstream
     * plugins find the latest candidates list before upstream ones. */
    std::sort(ordered.begin(), ordered.end(), [](const Entry* a, const Entry* b) {
        const bool a_small = a->val_wire.size() <= 64;
        const bool b_small = b->val_wire.size() <= 64;
        if (a_small != b_small) return a_small;
        if (a_small) return a->order < b->order;
        return a->order > b->order;
    });

    out->reserve(total);
    append_head(5, ordered.size(), out);
    for (const Entry* e : ordered) {
        const size_t klen = e->key_wire.size();
        const size_t vlen = e->val_wire.size();
        const size_t off = out->size();
        out->resize(off + klen + vlen);
        std::memcpy(out->data() + off, e->key_wire.data(), klen);
        std::memcpy(out->data() + off + klen, e->val_wire.data(), vlen);
    }
}

}  // namespace pime::cap
