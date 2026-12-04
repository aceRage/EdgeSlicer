#include "FlushVolumeOverrides.hpp"

#include "FlushVolPredictor.hpp"
#include "Utils.hpp"

#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <fstream>
#include <limits>
#include <sstream>

#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>
#include "nlohmann/json.hpp"

namespace Slic3r {

namespace {

bool flush_override_parse_hex(const std::string &text, FlushVolumeOverrides::Rgb &out)
{
    std::string s = text;
    if (!s.empty() && s[0] == '#')
        s.erase(0, 1);
    if (s.size() != 6 || !std::all_of(s.begin(), s.end(), [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; }))
        return false;
    const unsigned long v = std::stoul(s, nullptr, 16);
    out.r = static_cast<unsigned char>((v >> 16) & 0xFF);
    out.g = static_cast<unsigned char>((v >> 8) & 0xFF);
    out.b = static_cast<unsigned char>(v & 0xFF);
    return true;
}

} // namespace

const FlushVolumeOverrides &FlushVolumeOverrides::instance()
{
    static const FlushVolumeOverrides table = [] {
        FlushVolumeOverrides t;
        const std::string path = resources_dir() + "/flush/printer_flush_overrides.json";
        boost::nowide::ifstream in(path);
        if (!in.is_open()) {
            BOOST_LOG_TRIVIAL(warning) << "flush overrides: no table at " << path;
            return t;
        }
        std::stringstream buffer;
        buffer << in.rdbuf();
        if (!t.load_json(buffer.str()))
            BOOST_LOG_TRIVIAL(error) << "flush overrides: could not read " << path;
        return t;
    }();
    return table;
}

bool FlushVolumeOverrides::load_json(const std::string &text)
{
    m_palette.clear();
    m_rules.clear();
    try {
        const nlohmann::json root = nlohmann::json::parse(text);
        for (const auto &colour : root.at("palette")) {
            Rgb c;
            if (!flush_override_parse_hex(colour.at("hex").get<std::string>(), c))
                throw std::runtime_error("bad palette colour");
            m_palette.push_back(c);
        }
        for (const auto &rule_json : root.at("rules")) {
            Rule rule;
            for (const auto &model : rule_json.at("printer_models"))
                rule.printer_models.push_back(model.get<std::string>());
            for (const auto &pair : rule_json.at("pairs")) {
                Rgb from, to;
                if (!pair.is_array() || pair.size() != 3 || !flush_override_parse_hex(pair[0].get<std::string>(), from) ||
                    !flush_override_parse_hex(pair[1].get<std::string>(), to) || !pair[2].is_number())
                    throw std::runtime_error("bad pair");
                Entry e;
                e.from   = nearest_palette_colour(from);
                e.to     = nearest_palette_colour(to);
                e.volume = static_cast<int>(pair[2].get<double>());
                if (e.from < 0 || e.to < 0 || e.volume <= 0)
                    throw std::runtime_error("bad pair");
                rule.entries.push_back(e);
            }
            m_rules.push_back(std::move(rule));
        }
    } catch (const std::exception &ex) {
        BOOST_LOG_TRIVIAL(error) << "flush overrides: " << ex.what();
        m_palette.clear();
        m_rules.clear();
        return false;
    }
    return true;
}

int FlushVolumeOverrides::nearest_palette_colour(const Rgb &c) const
{
    int   best      = -1;
    float best_dist = std::numeric_limits<float>::max();
    const FlushPredict::RGBColor rgb(c.r, c.g, c.b);
    for (size_t i = 0; i < m_palette.size(); ++i) {
        const float d = FlushPredict::calc_color_distance(rgb, FlushPredict::RGBColor(m_palette[i].r, m_palette[i].g, m_palette[i].b));
        if (d < best_dist) {
            best_dist = d;
            best      = int(i);
        }
    }
    return best;
}

std::optional<int> FlushVolumeOverrides::lookup(const std::string &printer_model, const Rgb &from, const Rgb &to) const
{
    if (printer_model.empty() || m_rules.empty())
        return std::nullopt;
    int from_idx = -2, to_idx = -2; // snapped on first use
    for (const Rule &rule : m_rules) {
        if (std::find(rule.printer_models.begin(), rule.printer_models.end(), printer_model) == rule.printer_models.end())
            continue;
        if (from_idx == -2) {
            from_idx = nearest_palette_colour(from);
            to_idx   = nearest_palette_colour(to);
        }
        if (from_idx == to_idx) // the same snapped colour: nothing measured, keep the computed volume
            return std::nullopt;
        // The later rule wins when two rules name the same pair.
        std::optional<int> hit;
        for (const Entry &e : rule.entries)
            if (e.from == from_idx && e.to == to_idx)
                hit = e.volume;
        if (hit)
            return hit;
    }
    return std::nullopt;
}

} // namespace Slic3r
