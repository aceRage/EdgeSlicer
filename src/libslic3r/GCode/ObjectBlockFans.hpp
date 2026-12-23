#ifndef slic3r_GCode_ObjectBlockFans_hpp_
#define slic3r_GCode_ObjectBlockFans_hpp_

#include <cctype>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace Slic3r {

// A Bambu printer skips an object by dropping its label blocks (M624 ... M625) whole, with the fan lines in them. The
// cooling buffer writes a fan line only where the speed changes, so what follows a dropped block would print with the fans
// as they were before it.
//
// Reads the finished G-code line by line. A fan that a block of an object leaves at another speed than it found it is set
// once more before the next extrusion that is not the object's: before the first block of another object, or before an
// extrusion outside the blocks (the prime tower). Not when a line outside the blocks sets that fan first. Printed or
// dropped, the object then leaves the fans the same. When nothing is skipped, the added line sets the speed the fan
// already has.
class ObjectBlockFans
{
public:
    // The lines to write before `line`, usually none.
    std::vector<std::string> lines_before(std::string_view line)
    {
        const std::string_view command = next_word(line);
        if (command == "M624") {
            const std::string_view   label = next_word(line);
            std::vector<std::string> out;
            // The next block of the same object is dropped as well: nothing to set yet.
            if (label != m_label)
                out = take_changed();
            m_label       = std::string(label);
            m_in_block    = true;
            m_conditional = 0;
            m_at_start    = m_fans;
            return out;
        }
        if (command == "M625") {
            if (m_in_block)
                for (const auto &[fan, speed] : m_fans)
                    if (auto it = m_at_start.find(fan); it == m_at_start.end() || it->second != speed)
                        m_changed.insert(fan);
            m_in_block = false;
        } else if (command == "M622") {
            // M622 J<n> ... M623 runs only when the printer's flag says so (time-lapse and similar): not known here.
            ++m_conditional;
        } else if (command == "M623") {
            if (m_conditional > 0)
                --m_conditional;
        } else if (command == "M620") {
            // M620 S<filament> ... M621: the printer may ignore it all when it has that filament loaded.
            if (const std::string_view word = next_word(line); !word.empty() && word.front() == 'S')
                m_in_filament_change = true;
        } else if (command == "M621") {
            m_in_filament_change = false;
        } else if ((command == "M106" || command == "M107") && m_conditional == 0) {
            // Bambu printers read M106 without P, and M107, as the part fan: P1.
            std::string fan = "1", speed;
            for (std::string_view word = next_word(line); !word.empty(); word = next_word(line))
                if (word.front() == 'P')
                    fan = std::string(word.substr(1));
                else
                    speed += " " + std::string(word);
            if (command == "M107")
                speed = " S0";
            else if (speed.empty())
                speed = " S255";
            m_fans[fan] = speed;
            if (!m_in_block && !m_in_filament_change)
                m_changed.erase(fan);
        } else if (!m_changed.empty() && !m_in_block && (command == "G1" || command == "G2" || command == "G3")) {
            bool moves = false, extrudes = false;
            for (std::string_view word = next_word(line); !word.empty(); word = next_word(line))
                if (word.front() == 'X' || word.front() == 'Y')
                    moves = true;
                else if (word.front() == 'E')
                    extrudes = std::strtod(std::string(word.substr(1)).c_str(), nullptr) > 0.;
            if (moves && extrudes)
                return take_changed();
        }
        return {};
    }

private:
    std::vector<std::string> take_changed()
    {
        std::vector<std::string> out;
        for (const std::string &fan : m_changed)
            out.push_back("M106 P" + fan + m_fans[fan] + "\n");
        m_changed.clear();
        return out;
    }

    // Takes the next word off the line; empty at its end or at a comment.
    static std::string_view next_word(std::string_view &line)
    {
        auto is_space = [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; };
        while (!line.empty() && is_space(line.front()))
            line.remove_prefix(1);
        size_t n = 0;
        while (n < line.size() && !is_space(line[n]) && line[n] != ';')
            ++n;
        const std::string_view word = line.substr(0, n);
        line.remove_prefix(n);
        return word;
    }

    std::map<std::string, std::string> m_fans;     // fan number -> the rest of its last line (" S255")
    std::map<std::string, std::string> m_at_start; // the same where the last block started
    std::set<std::string>              m_changed;  // the fans to set again
    std::string                        m_label;    // of the last block
    bool                               m_in_block           = false;
    bool                               m_in_filament_change = false;
    int                                m_conditional        = 0;
};

} // namespace Slic3r

#endif // slic3r_GCode_ObjectBlockFans_hpp_
