#pragma once

#include <type_traits>

// ASCII-only character classes and case changes for bytes of UTF-8 text: URL encoders, ids, file names, keys,
// protocol fields, trims and case-insensitive compares.
//
// The <cctype> functions follow the C locale's LC_CTYPE. On macOS, wxWidgets' start-up leaves LC_CTYPE as UTF-8,
// where bytes 0x80-0xFF count as Latin-1 characters:
// - isalnum()/isalpha() pass a UTF-8 lead byte as a letter: a URL encoder writes it out raw ("é" became "\xC3%A9",
//   not "%C3%A9") and a name sanitiser keeps half a character;
// - isspace(0xA0) is true: a trim cuts the second byte of "à" (C3 A0);
// - tolower()/toupper() map 0xC0-0xDE and back: lowercasing "É" (C3 89) gives E3 89, which is not UTF-8.
// These answer the same for every locale and every platform. isdigit() and isxdigit() do not depend on the locale.

namespace Slic3r {

constexpr bool is_ascii_digit(unsigned char c) { return c >= '0' && c <= '9'; }
constexpr bool is_ascii_alpha(unsigned char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }
constexpr bool is_ascii_alnum(unsigned char c) { return is_ascii_alpha(c) || is_ascii_digit(c); }

namespace ascii_ctype_detail {
// Bytes only. An int or a wide character (wchar_t, wxUniChar) is refused at compile time rather than cut to its low
// byte: a code point is not a byte, and its own wide function (std::iswspace, std::towlower) is the one to use.
template<class C> constexpr unsigned char byte_of(C c)
{
    static_assert(std::is_same<C, char>::value || std::is_same<C, unsigned char>::value || std::is_same<C, signed char>::value,
                  "ASCII character functions take a byte (char or unsigned char); cast an int that holds one, or use the "
                  "wide function for a wide character");
    return static_cast<unsigned char>(c);
}
} // namespace ascii_ctype_detail

// Space, tab, line feed, vertical tab, form feed, carriage return: what isspace() means in the "C" locale.
template<class C> constexpr bool is_ascii_space(C c)
{
    const unsigned char b = ascii_ctype_detail::byte_of(c);
    return b == ' ' || (b >= '\t' && b <= '\r');
}
template<class C> constexpr bool is_ascii_upper(C c)
{
    const unsigned char b = ascii_ctype_detail::byte_of(c);
    return b >= 'A' && b <= 'Z';
}
template<class C> constexpr bool is_ascii_lower(C c)
{
    const unsigned char b = ascii_ctype_detail::byte_of(c);
    return b >= 'a' && b <= 'z';
}
// The printable ASCII characters that are neither letters, digits nor space.
template<class C> constexpr bool is_ascii_punct(C c)
{
    const unsigned char b = ascii_ctype_detail::byte_of(c);
    return b > ' ' && b < 0x7F && !is_ascii_alnum(b);
}
// A-Z to a-z; every other byte, UTF-8 ones included, stays as it is.
template<class C> constexpr C ascii_tolower(C c)
{
    const unsigned char b = ascii_ctype_detail::byte_of(c);
    return (b >= 'A' && b <= 'Z') ? C(b + ('a' - 'A')) : c;
}
// a-z to A-Z; every other byte, UTF-8 ones included, stays as it is.
template<class C> constexpr C ascii_toupper(C c)
{
    const unsigned char b = ascii_ctype_detail::byte_of(c);
    return (b >= 'a' && b <= 'z') ? C(b - ('a' - 'A')) : c;
}

} // namespace Slic3r
