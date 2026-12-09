#pragma once

// ASCII-only character classes for bytes of UTF-8 text: URL encoders, ids, file names and protocol fields.
//
// std::isalnum() and std::isalpha() follow the C locale's LC_CTYPE. On macOS, wxWidgets' start-up leaves
// LC_CTYPE as UTF-8, where bytes 0xC0-0xFF (and a few more) count as Latin-1 letters. A UTF-8 lead byte then
// passes as "alphanumeric": a URL encoder writes it out raw ("é" became "\xC3%A9", not "%C3%A9") and a name
// sanitiser keeps half a character. These answer the same for every locale and every platform.

namespace Slic3r {

constexpr bool is_ascii_digit(unsigned char c) { return c >= '0' && c <= '9'; }
constexpr bool is_ascii_alpha(unsigned char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }
constexpr bool is_ascii_alnum(unsigned char c) { return is_ascii_alpha(c) || is_ascii_digit(c); }

} // namespace Slic3r

