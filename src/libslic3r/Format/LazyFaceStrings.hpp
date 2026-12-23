#pragma once

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r {

// One string per triangle of a mesh being read from a 3MF: the paint, seam, support, fuzzy skin,
// texture displacement and face property attributes of each <triangle>. The importer keeps 13 such
// lists per object. As plain std::vector<std::string> they cost 13 x 32 B = 416 B per triangle even
// when no triangle carries any of those attributes, which on a 2-million-triangle object is about
// 0.8 GB of empty strings (plus the vector growth) for the length of the load.
//
// This list stores nothing until the first non-empty value arrives; from then on it holds one string
// per triangle, exactly like the vector did. size(), empty() and operator[] behave as the vector of
// all values pushed so far, so the readers see the same values (an empty string for every triangle
// before the first non-empty one, and for every triangle when none had a value).
class LazyFaceStrings
{
public:
    LazyFaceStrings() = default;
    LazyFaceStrings(const LazyFaceStrings &) = default;
    LazyFaceStrings &operator=(const LazyFaceStrings &) = default;
    // A moved-from list is empty, as a moved-from std::vector is.
    LazyFaceStrings(LazyFaceStrings &&other) noexcept : m_count(other.m_count), m_stored(other.m_stored), m_values(std::move(other.m_values))
    {
        other.m_count  = 0;
        other.m_stored = false;
        other.m_values.clear();
    }
    LazyFaceStrings &operator=(LazyFaceStrings &&other) noexcept
    {
        if (this != &other) {
            m_count        = other.m_count;
            m_stored       = other.m_stored;
            m_values       = std::move(other.m_values);
            other.m_count  = 0;
            other.m_stored = false;
            other.m_values.clear();
        }
        return *this;
    }

    void push_back(std::string &&value)
    {
        if (!m_stored && !value.empty()) {
            m_values.resize(m_count); // the earlier triangles had no value (none at all for the first triangle)
            m_stored = true;
        }
        if (m_stored)
            m_values.push_back(std::move(value));
        ++m_count;
    }
    void push_back(const std::string &value) { push_back(std::string(value)); }

    size_t size() const { return m_count; }
    bool   empty() const { return m_count == 0; }
    // The value of triangle i (i < size()); an empty string when the triangle had none.
    const std::string &operator[](size_t i) const { return m_stored ? m_values[i] : empty_string(); }

    // Assign triangle i (i < size()). Materializes storage when the first non-empty value is set
    // after a run of empty push_backs (OpenSCAD per-triangle p1 paint on import).
    void set(size_t i, std::string value)
    {
        if (i >= m_count)
            return;
        if (!m_stored) {
            if (value.empty())
                return;
            m_values.assign(m_count, std::string());
            m_stored = true;
        }
        m_values[i] = std::move(value);
    }

    // True once a non-empty value was stored (the list then holds one string per triangle).
    bool has_values() const { return m_stored; }

    void clear()
    {
        m_count  = 0;
        m_stored = false;
        std::vector<std::string>().swap(m_values);
    }

private:
    static const std::string &empty_string()
    {
        static const std::string s_empty;
        return s_empty;
    }

    size_t                   m_count{0};
    // Set by the first non-empty value: from then on m_values holds one string per triangle.
    bool                     m_stored{false};
    std::vector<std::string> m_values;
};

} // namespace Slic3r
