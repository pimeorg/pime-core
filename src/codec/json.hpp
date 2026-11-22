#ifndef PIME_CODEC_JSON_HPP
#define PIME_CODEC_JSON_HPP

#include <string>
#include <string_view>

#include "cbor.hpp"

namespace pime::codec {

/* JSON <-> Value. Objects map to Type::Map with text keys, arrays to
 * Type::Array, integers keep their signedness, reals become Type::Float.
 * Encoding a Type::Bytes value writes its raw bytes as a JSON string; callers
 * that need text should pass Type::Text. */
pime_status decode_json(std::string_view text, Value* out);
void encode_json(const Value& value, std::string* out);

}  // namespace pime::codec

#endif
