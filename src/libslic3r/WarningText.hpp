#pragma once

#include <string>

namespace Slic3r {

// Slicing warning notifications (GUI NotificationManager) group the warnings that share a warning id into one
// notification and append each new warning's text on its own line. The Plater re-pushes every current warning of an
// object's step each time that step raises another one, so without a check the same text is appended again for every
// later warning of the step (owner 2026-12-16: the painted stabilizer warning shown three times, the fin spot warning
// twice, in posSupportMaterial). Kept here, free of the GUI, so libslic3r_tests can cover it.

// True when `block` is already in `text` as whole lines: it starts at the start of `text` or after a '\n', and ends at
// the end of `text` or before a '\n'. "2 painted ..." does not match inside "12 painted ...".
inline bool text_has_block(const std::string &text, const std::string &block)
{
    if (block.empty())
        return true;
    for (size_t pos = text.find(block); pos != std::string::npos; pos = text.find(block, pos + 1)) {
        const size_t end = pos + block.size();
        if ((pos == 0 || text[pos - 1] == '\n') && (end == text.size() || text[end] == '\n'))
            return true;
    }
    return false;
}

// Appends `block` to `text` on a new line unless it is already there (see text_has_block). Returns whether it did.
inline bool append_unique_block(std::string &text, const std::string &block)
{
    if (text_has_block(text, block))
        return false;
    text += "\n";
    text += block;
    return true;
}

} // namespace Slic3r
