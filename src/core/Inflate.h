#pragma once
// DEFLATE (RFC 1951) and zlib (RFC 1950) decompression, after Mark Adler's puff.c: small, strict, fast enough for a few
// MB. The updater's ZIP reader (app/Updater) and KuGou's KRC lyrics (lyrics/WordSources) use it.
#include <cstddef>
#include <stdexcept>
#include <string>
#include <string_view>

namespace st {

// Thrown for damaged data, a stream that ends early or output beyond the limit.
struct InflateError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// A raw DEFLATE stream -> its bytes, at most `limit` of them.
std::string inflateRaw(std::string_view compressed, size_t limit);
// A zlib stream (2-byte header, DEFLATE, Adler-32 of the output) -> its bytes, at most `limit` of them. The header and
// the checksum are checked.
std::string inflateZlib(std::string_view compressed, size_t limit);

} // namespace st
