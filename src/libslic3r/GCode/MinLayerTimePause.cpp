#include "MinLayerTimePause.hpp"
#include "../LocalesUtils.hpp"
#include "../GCodeWriter.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>

namespace Slic3r {
namespace MinLayerTimePause {

namespace {

using Box = BoundingBoxBase<Vec2d>;

// The four corners and the four edge midpoints of `box`.
std::vector<Vec2d> ring(const Box &box)
{
    const Vec2d c = box.center();
    return { box.min, Vec2d(box.max.x(), box.min.y()), box.max, Vec2d(box.min.x(), box.max.y()),
             Vec2d(c.x(), box.min.y()), Vec2d(box.max.x(), c.y()), Vec2d(c.x(), box.max.y()), Vec2d(box.min.x(), c.y()) };
}

bool on_bed(const Sites &sites, const Vec2d &p)
{
    if (!sites.bed.defined)
        return false;
    if (!sites.bed.inflated(-EDGE_MARGIN).contains(p))
        return false;
    return sites.bed_polygon.points.size() < 3 || sites.bed_polygon.contains(Point::new_scale(p.x(), p.y()));
}

bool clear_of(const std::vector<BoundingBoxf> &boxes, const Vec2d &p, double margin)
{
    return std::none_of(boxes.begin(), boxes.end(), [&p, margin](const BoundingBoxf &b) { return b.defined && b.inflated(margin).contains(p); });
}

// Usable for a park: on the bed, reachable, clear of the excluded areas, the objects and the tower.
bool free_spot(const Sites &sites, const Vec2d &p, const std::function<bool(const Vec2d &)> &reachable)
{
    return on_bed(sites, p) && (!reachable || reachable(p)) && clear_of(sites.exclusions, p, OBJECT_MARGIN * 0.5) &&
           clear_of(sites.objects, p, OBJECT_MARGIN - EPSILON) && (!sites.tower || !sites.tower->inflated(OBJECT_MARGIN - EPSILON).contains(p));
}

std::optional<Vec2d> nearest_free(const Sites &sites, const std::vector<Vec2d> &candidates, const Vec2d &from,
                                  const std::function<bool(const Vec2d &)> &reachable)
{
    std::optional<Vec2d> best;
    double               best_d2 = std::numeric_limits<double>::max();
    for (const Vec2d &p : candidates)
        if (free_spot(sites, p, reachable)) {
            const double d2 = (p - from).squaredNorm();
            if (d2 < best_d2 - EPSILON) {
                best_d2 = d2;
                best    = p;
            }
        }
    return best;
}

std::optional<Vec2d> away_from_print(const Sites &sites, const Vec2d &from, const std::function<bool(const Vec2d &)> &reachable)
{
    if (!sites.bed.defined)
        return std::nullopt;
    const Box inner = sites.bed.inflated(-EDGE_MARGIN);
    // The print's box: the objects and the tower.
    Box print;
    for (const BoundingBoxf &b : sites.objects)
        if (b.defined)
            print.merge(b);
    if (sites.tower)
        print.merge(*sites.tower);
    std::vector<Vec2d> candidates = ring(inner);
    if (print.defined) {
        // The bed edge points closest to the print, then the free strips just beyond each side of it.
        const Vec2d c = print.center();
        const Box   around = print.inflated(OBJECT_MARGIN);
        for (const Vec2d &p : { Vec2d(c.x(), inner.min.y()), Vec2d(c.x(), inner.max.y()), Vec2d(inner.min.x(), c.y()), Vec2d(inner.max.x(), c.y()),
                                Vec2d(c.x(), around.min.y()), Vec2d(c.x(), around.max.y()), Vec2d(around.min.x(), c.y()), Vec2d(around.max.x(), c.y()) })
            candidates.push_back(p);
        // Prefer the bed edge: only fall back to the strips right beside the print when no edge spot is free.
        std::vector<Vec2d> edge(candidates.begin(), candidates.begin() + 12);
        if (std::optional<Vec2d> p = nearest_free(sites, edge, from, reachable))
            return p;
        std::vector<Vec2d> beside(candidates.begin() + 12, candidates.end());
        return nearest_free(sites, beside, from, reachable);
    }
    return nearest_free(sites, candidates, from, reachable);
}

} // namespace

std::optional<Vec2d> park_point(const Sites &sites, MinLayerTimePausePark mode, const Vec2d &custom, const Vec2d &from,
                                const BoundingBoxf *current_object, const std::function<bool(const Vec2d &)> &reachable)
{
    if (mode == mltpCustom) {
        if (!sites.bed.defined)
            return custom;
        const Vec2d p = custom.cwiseMax(sites.bed.min).cwiseMin(sites.bed.max);
        if (!reachable || reachable(p))
            return p;
        // Out of the active extruder's reach: fall through to the automatic choice.
    }
    if (current_object != nullptr && current_object->defined) {
        // By object: finished objects may stand taller than the head, so stay beside the one being printed.
        // Printing by object keeps the objects much further apart than OBJECT_MARGIN.
        return nearest_free(sites, ring(current_object->inflated(OBJECT_MARGIN)), from, reachable);
    }
    if (mode == mltpPrimeTower && sites.tower && sites.tower->defined) {
        if (std::optional<Vec2d> p = nearest_free(sites, ring(sites.tower->inflated(OBJECT_MARGIN)), from, reachable))
            return p;
    }
    return away_from_print(sites, from, reachable);
}

std::optional<Vec2d> tower_wait_point(const Sites &sites, const std::function<bool(const Vec2d &)> &reachable)
{
    if (!sites.tower || !sites.tower->defined)
        return std::nullopt;
    const Vec2d p = sites.tower->center();
    if (!on_bed(sites, p) || (reachable && !reachable(p)))
        return std::nullopt;
    return p;
}

std::optional<Vec2d> wait_point_beside(const Sites &sites, size_t current, double head_clearance, const Vec2d &from,
                                       const std::function<bool(const Vec2d &)> &reachable)
{
    if (current >= sites.objects.size() || !sites.objects[current].defined)
        return std::nullopt;
    const std::vector<Vec2d> candidates = ring(sites.objects[current].inflated(OBJECT_MARGIN));
    // The distance to the nearest other copy or its tower. The copy's own tower is no taller than the copy is now.
    auto clearance = [&sites, current](const Vec2d &p) {
        double out = std::numeric_limits<double>::max();
        auto   add = [&out, &p](const BoundingBoxf &b) {
            if (b.defined)
                out = std::min(out, (p - p.cwiseMax(b.min).cwiseMin(b.max)).norm());
        };
        for (size_t i = 0; i < sites.objects.size(); ++i)
            if (i != current)
                add(sites.objects[i]);
        for (const auto &[owner, box] : sites.object_towers)
            if (owner != current)
                add(box);
        return out;
    };
    std::vector<Vec2d>   clear;
    std::optional<Vec2d> furthest;
    double               furthest_clearance = -1.;
    for (const Vec2d &p : candidates) {
        const double c = clearance(p);
        if (c >= head_clearance)
            clear.push_back(p);
        if (c > furthest_clearance + EPSILON && free_spot(sites, p, reachable)) {
            furthest           = p;
            furthest_clearance = c;
        }
    }
    if (std::optional<Vec2d> p = nearest_free(sites, clear, from, reachable))
        return p;
    return furthest;
}

float parse_wait_tolerance(std::string_view start_line)
{
    const size_t at = start_line.find(WAIT_ARG);
    return at == std::string_view::npos ? -1.f : float(atof_decimal_point(start_line.substr(at + std::strlen(WAIT_ARG))));
}

std::string short_layer_wait_gcode(float target, float tolerance, float floor, float layer_time)
{
    const float missing = target - std::max(0.f, layer_time);
    if (!(missing >= MIN_PAUSE_S) || !(missing >= tolerance || layer_time < floor - MIN_PAUSE_S))
        return {};
    return wait_gcode(missing);
}

std::string wait_gcode(float seconds)
{
    const long ms = std::lround(double(std::max(0.f, seconds)) * 1000.);
    char       buf[128];
    if (ms <= 0)
        std::snprintf(buf, sizeof(buf), "%s 0.00s\n", WAIT_COMMENT_TAG);
    else
        std::snprintf(buf, sizeof(buf), "%s %.2fs\nG4 P%ld\n", WAIT_COMMENT_TAG, double(ms) / 1000., ms);
    return buf;
}

std::string dwell_gcode(float target, float layer_time)
{
    const float missing = target - std::max(0.f, layer_time);
    if (!(missing >= MIN_PAUSE_S))
        return {};
    // G4 P (milliseconds): Marlin, RepRapFirmware, Klipper and Bambu all take it; Klipper has no G4 S.
    const long ms = std::lround(double(missing) * 1000.);
    char       buf[128];
    std::snprintf(buf, sizeof(buf), "%s %.2fs\nG4 P%ld\n", COMMENT_TAG, double(ms) / 1000., ms);
    return buf;
}

std::optional<ShuttleSpan> parse_shuttle_span(std::string_view line)
{
    if (line.substr(0, std::strlen(DWELL_TAG)) != DWELL_TAG)
        return std::nullopt;
    line.remove_prefix(std::strlen(DWELL_TAG));
    auto next_word = [&line]() -> std::string_view {
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t'))
            line.remove_prefix(1);
        size_t n = 0;
        while (n < line.size() && line[n] != ' ' && line[n] != '\t' && line[n] != '\n' && line[n] != '\r')
            ++n;
        std::string_view word = line.substr(0, n);
        line.remove_prefix(n);
        return word;
    };
    if (next_word() != SHUTTLE_ARG)
        return std::nullopt;
    double v[5];
    for (double &value : v) {
        const std::string_view word = next_word();
        if (word.empty())
            return std::nullopt;
        value = atof_decimal_point(word);
    }
    return ShuttleSpan{ Vec2d(v[0], v[1]), Vec2d(v[2], v[3]), float(v[4]) };
}

// The travel moves of a shuttle of `seconds` over `span`, ending at span.from; empty when the span is too short.
static std::string shuttle_moves(const ShuttleSpan &span, float seconds)
{
    const Vec2d  dir    = span.to - span.from;
    const double room   = dir.norm();
    // At most the top speed for two runs: a short wait shuttles a shorter span, never faster.
    const double length = std::min(room, double(std::max(0.f, seconds)) * double(std::max(1.f, span.max_speed)) / 2.);
    if (!(seconds > 0.f) || !(length >= 1.))
        return {};
    const Vec2d   far_end     = span.from + dir * (length / room);
    const Shuttle run     = MinLayerTimePause::shuttle(seconds, float(length), span.max_speed);
    std::string   out;
    char          buf[128];
    const long f = std::max(1l, std::lround(double(run.feedrate)));
    for (int pass = 0; pass < run.passes; ++pass) {
        const Vec2d &p = pass % 2 == 0 ? far_end : span.from;
        std::snprintf(buf, sizeof(buf), "G1 X%.3f Y%.3f F%ld\n", p.x(), p.y(), f);
        out += buf;
    }
    return out;
}

static std::string shuttle_comment(float seconds)
{
    char buf[128];
    std::snprintf(buf, sizeof(buf), "%s %.2fs (travel over the prime tower)\n", WAIT_COMMENT_TAG, double(seconds));
    return buf;
}

std::string shuttle_wait_gcode(const ShuttleSpan &span, float seconds)
{
    std::string moves = shuttle_moves(span, seconds);
    return moves.empty() ? moves : shuttle_comment(seconds) + moves;
}

std::string dip_args(const Dip &dip)
{
    char buf[128];
    std::snprintf(buf, sizeof(buf), " %s %d %d %.3f %.3f %d", DIP_ARG, dip.low, dip.print, double(dip.lead), double(dip.min_wait), dip.tool);
    return buf;
}

std::optional<Dip> parse_dip(std::string_view line)
{
    if (line.substr(0, std::strlen(DWELL_TAG)) != DWELL_TAG)
        return std::nullopt;
    line.remove_prefix(std::strlen(DWELL_TAG));
    // The DIP word, wherever it stands among the line's words.
    const std::string key = std::string(" ") + DIP_ARG + " ";
    const size_t      at  = line.find(key);
    if (at == std::string_view::npos)
        return std::nullopt;
    line.remove_prefix(at + key.size());
    double v[5];
    for (double &value : v) {
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t'))
            line.remove_prefix(1);
        size_t n = 0;
        while (n < line.size() && line[n] != ' ' && line[n] != '\t' && line[n] != '\n' && line[n] != '\r')
            ++n;
        if (n == 0)
            return std::nullopt;
        value = atof_decimal_point(line.substr(0, n));
        line.remove_prefix(n);
    }
    Dip dip;
    dip.low      = int(std::lround(v[0]));
    dip.print    = int(std::lround(v[1]));
    dip.lead     = float(v[2]);
    dip.min_wait = float(v[3]);
    dip.tool     = int(std::lround(v[4]));
    if (!(dip.low < dip.print) || !(dip.lead > 0.f) || !std::isfinite(dip.min_wait))
        return std::nullopt;
    return dip;
}

std::string wait_dwell_gcode(const std::optional<ShuttleSpan> &span, const std::optional<Dip> &dip, float seconds, GCodeFlavor flavor)
{
    const bool shuttles = span && !shuttle_moves(*span, seconds).empty();
    if (!dip || !(seconds >= dip->min_wait) || !(seconds > dip->lead))
        return shuttles ? shuttle_wait_gcode(*span, seconds) : wait_gcode(seconds);
    // One part of the wait: a shuttle that ends where it started, else a G4 of `ms` milliseconds.
    auto part = [&](float part_seconds, long ms) -> std::string {
        if (shuttles)
            if (std::string moves = shuttle_moves(*span, part_seconds); !moves.empty())
                return moves;
        if (ms <= 0)
            return {};
        char buf[48];
        std::snprintf(buf, sizeof(buf), "G4 P%ld\n", ms);
        return buf;
    };
    const long  total_ms = std::lround(double(seconds) * 1000.);
    const float first    = seconds - dip->lead;
    const long  first_ms = std::clamp(std::lround(double(first) * 1000.), 0l, total_ms);
    std::string out;
    if (shuttles)
        out = shuttle_comment(seconds);
    else {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "%s %.2fs\n", WAIT_COMMENT_TAG, double(total_ms) / 1000.);
        out = buf;
    }
    // M400 first: the temperature changes when the head gets there, not when the firmware reads the line.
    out += "M400\n";
    out += GCodeWriter::set_temperature(unsigned(std::max(0, dip->low)), flavor, false, dip->tool, DIP_DOWN_COMMENT);
    out += part(first, first_ms);
    out += "M400\n";
    out += GCodeWriter::set_temperature(unsigned(std::max(0, dip->print)), flavor, false, dip->tool, DIP_UP_COMMENT);
    out += part(seconds - first, total_ms - first_ms);
    return out;
}

} // namespace MinLayerTimePause
} // namespace Slic3r
