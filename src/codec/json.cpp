#include "json.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace pime::codec {

namespace {

constexpr int kMaxDepth = 64;

void append_utf8(uint32_t cp, std::string* out) {
    if (cp <= 0x7F) {
        out->push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out->push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out->push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out->push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

class Parser {
public:
    explicit Parser(std::string_view text) : text_(text) {}

    bool parse(Value* out) {
        if (!value(out)) return false;
        skip_ws();
        return pos_ == text_.size();
    }

private:
    void skip_ws() {
        while (pos_ < text_.size()) {
            const char c = text_[pos_];
            if (c != ' ' && c != '\t' && c != '\n' && c != '\r') break;
            ++pos_;
        }
    }

    bool take(char c) {
        skip_ws();
        if (pos_ >= text_.size() || text_[pos_] != c) return false;
        ++pos_;
        return true;
    }

    bool literal(const char* word) {
        const size_t len = std::strlen(word);
        if (text_.compare(pos_, len, word) != 0) return false;
        pos_ += len;
        return true;
    }

    bool hex4(uint32_t* out) {
        if (pos_ + 4 > text_.size()) return false;
        uint32_t value = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = text_[pos_++];
            value <<= 4;
            if (c >= '0' && c <= '9') value |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') value |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') value |= static_cast<uint32_t>(c - 'A' + 10);
            else return false;
        }
        *out = value;
        return true;
    }

    bool string(std::string* out) {
        if (!take('"')) return false;
        out->clear();
        while (pos_ < text_.size()) {
            const char c = text_[pos_++];
            if (c == '"') return true;
            if (c != '\\') {
                out->push_back(c);
                continue;
            }
            if (pos_ >= text_.size()) return false;
            const char esc = text_[pos_++];
            switch (esc) {
                case '"': out->push_back('"'); break;
                case '\\': out->push_back('\\'); break;
                case '/': out->push_back('/'); break;
                case 'b': out->push_back('\b'); break;
                case 'f': out->push_back('\f'); break;
                case 'n': out->push_back('\n'); break;
                case 'r': out->push_back('\r'); break;
                case 't': out->push_back('\t'); break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!hex4(&cp)) return false;
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        if (pos_ + 2 > text_.size() || text_[pos_] != '\\' ||
                            text_[pos_ + 1] != 'u')
                            return false;
                        pos_ += 2;
                        uint32_t low = 0;
                        if (!hex4(&low)) return false;
                        if (low < 0xDC00 || low > 0xDFFF) return false;
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                    } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                        return false;
                    }
                    append_utf8(cp, out);
                    break;
                }
                default:
                    return false;
            }
        }
        return false;
    }

    bool number(Value* out) {
        skip_ws();
        const size_t start = pos_;
        bool floating = false;
        if (pos_ < text_.size() && text_[pos_] == '-') ++pos_;
        if (pos_ >= text_.size()) return false;
        if (text_[pos_] == '0') {
            ++pos_;
        } else if (text_[pos_] >= '1' && text_[pos_] <= '9') {
            while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9')
                ++pos_;
        } else {
            return false;
        }
        if (pos_ < text_.size() && text_[pos_] == '.') {
            floating = true;
            ++pos_;
            const size_t digits = pos_;
            while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9')
                ++pos_;
            if (pos_ == digits) return false;
        }
        if (pos_ < text_.size() && (text_[pos_] == 'e' || text_[pos_] == 'E')) {
            floating = true;
            ++pos_;
            if (pos_ < text_.size() && (text_[pos_] == '+' || text_[pos_] == '-'))
                ++pos_;
            const size_t digits = pos_;
            while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9')
                ++pos_;
            if (pos_ == digits) return false;
        }
        const std::string text(text_.substr(start, pos_ - start));
        if (!floating) {
            if (text[0] == '-') {
                const long long value = std::strtoll(text.c_str(), nullptr, 10);
                *out = Value::int_v(value);
            } else {
                const unsigned long long value =
                    std::strtoull(text.c_str(), nullptr, 10);
                *out = Value::uint_v(value);
            }
            return true;
        }
        *out = Value::float_v(std::strtod(text.c_str(), nullptr));
        return true;
    }

    bool value(Value* out) {
        if (++depth_ > kMaxDepth) return false;
        skip_ws();
        if (pos_ >= text_.size()) return false;
        const char c = text_[pos_];
        bool ok = false;
        if (c == '{') {
            ++pos_;
            Value map = Value::map_v();
            skip_ws();
            if (pos_ < text_.size() && text_[pos_] == '}') {
                ++pos_;
                ok = true;
            } else {
                for (;;) {
                    std::string key;
                    if (!string(&key)) break;
                    if (!take(':')) break;
                    Value item;
                    if (!value(&item)) break;
                    map.set(key, std::move(item));
                    if (take(',')) continue;
                    if (take('}')) {
                        ok = true;
                        break;
                    }
                    break;
                }
            }
            if (ok) *out = std::move(map);
        } else if (c == '[') {
            ++pos_;
            Value array = Value::array_v();
            skip_ws();
            if (pos_ < text_.size() && text_[pos_] == ']') {
                ++pos_;
                ok = true;
            } else {
                for (;;) {
                    Value item;
                    if (!value(&item)) break;
                    array.push(std::move(item));
                    if (take(',')) continue;
                    if (take(']')) {
                        ok = true;
                        break;
                    }
                    break;
                }
            }
            if (ok) *out = std::move(array);
        } else if (c == '"') {
            std::string text;
            ok = string(&text);
            if (ok) *out = Value::text_v(text);
        } else if (c == 't') {
            ok = literal("true");
            if (ok) *out = Value::boolean_v(true);
        } else if (c == 'f') {
            ok = literal("false");
            if (ok) *out = Value::boolean_v(false);
        } else if (c == 'n') {
            ok = literal("null");
            if (ok) *out = Value::null();
        } else {
            ok = number(out);
        }
        --depth_;
        return ok;
    }

    std::string_view text_;
    size_t pos_ = 0;
    int depth_ = 0;
};

void write_string(std::string_view text, std::string* out) {
    out->push_back('"');
    for (const char ch : text) {
        const unsigned char c = static_cast<unsigned char>(ch);
        switch (c) {
            case '"': out->append("\\\""); break;
            case '\\': out->append("\\\\"); break;
            case '\b': out->append("\\b"); break;
            case '\f': out->append("\\f"); break;
            case '\n': out->append("\\n"); break;
            case '\r': out->append("\\r"); break;
            case '\t': out->append("\\t"); break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out->append(buf);
                } else {
                    out->push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out->push_back('"');
}

}  // namespace

pime_status decode_json(std::string_view text, Value* out) {
    if (!out) return PIME_INVALID;
    Parser parser(text);
    Value value;
    if (!parser.parse(&value)) return PIME_CORRUPT;
    *out = std::move(value);
    return PIME_OK;
}

void encode_json(const Value& value, std::string* out) {
    switch (value.type) {
        case Type::Null:
            out->append("null");
            break;
        case Type::Bool:
            out->append(value.boolean ? "true" : "false");
            break;
        case Type::UInt: {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%llu",
                          static_cast<unsigned long long>(value.uint_value));
            out->append(buf);
            break;
        }
        case Type::Int: {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%lld",
                          static_cast<long long>(value.int_value));
            out->append(buf);
            break;
        }
        case Type::Float: {
            char buf[40];
            const double number = value.float_value;
            if (number != number || number > 1e308 || number < -1e308) {
                out->append("null");
            } else {
                std::snprintf(buf, sizeof(buf), "%.17g", number);
                out->append(buf);
            }
            break;
        }
        case Type::Text:
        case Type::Bytes:
            write_string(value.text, out);
            break;
        case Type::Array: {
            out->push_back('[');
            for (size_t i = 0; i < value.array.size(); ++i) {
                if (i) out->push_back(',');
                encode_json(value.array[i], out);
            }
            out->push_back(']');
            break;
        }
        case Type::Map: {
            out->push_back('{');
            for (size_t i = 0; i < value.map.size(); ++i) {
                if (i) out->push_back(',');
                write_string(value.map[i].first.as_text(), out);
                out->push_back(':');
                encode_json(value.map[i].second, out);
            }
            out->push_back('}');
            break;
        }
    }
}

}  // namespace pime::codec
