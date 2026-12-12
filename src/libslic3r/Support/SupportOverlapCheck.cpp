#include "SupportOverlapCheck.hpp"

#include "../BoundingBox.hpp"
#include "../ClipperUtils.hpp"
#include "../ExtrusionEntity.hpp"
#include "../ExtrusionEntityCollection.hpp"
#include "../I18N.hpp"
#include "../Layer.hpp"
#include "../Print.hpp"
#include "../format.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <vector>

#include <tbb/parallel_for.h>

namespace Slic3r {
namespace support_overlap {

namespace {

// Support centrelines grouped by line width (in microns), so one boolean per width serves a whole layer.
using SupportLinesByWidth = std::map<int, Polylines>;

void collect_support_lines(const ExtrusionEntity *entity, SupportLinesByWidth &out)
{
    if (const auto *coll = dynamic_cast<const ExtrusionEntityCollection *>(entity)) {
        for (const ExtrusionEntity *e : coll->entities)
            collect_support_lines(e, out);
    } else if (const auto *path = dynamic_cast<const ExtrusionPath *>(entity)) {
        if (path->polyline.size() >= 2 && path->width > 0.f)
            out[int(std::lround(path->width * 1000.))].emplace_back(path->polyline);
    } else if (const auto *multi = dynamic_cast<const ExtrusionMultiPath *>(entity)) {
        for (const ExtrusionPath &p : multi->paths)
            collect_support_lines(&p, out);
    } else if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(entity)) {
        for (const ExtrusionPath &p : loop->paths)
            collect_support_lines(&p, out);
    }
}

// The object layer printed at print_z, or null.
const Layer *object_layer_at_print_z(const PrintObject &object, double print_z)
{
    const auto &layers = object.layers();
    auto it = std::lower_bound(layers.begin(), layers.end(), print_z - EPSILON,
                               [](const Layer *l, double z) { return l->print_z < z; });
    return it != layers.end() && std::abs((*it)->print_z - print_z) < EPSILON ? *it : nullptr;
}

} // namespace

Report check(const PrintObject &object, double min_area_mm2)
{
    Report report;
    const auto &support_layers = object.support_layers();
    if (support_layers.empty() || object.layers().empty())
        return report;

    std::vector<double> area(support_layers.size(), 0.);
    tbb::parallel_for(tbb::blocked_range<size_t>(0, support_layers.size()), [&](const tbb::blocked_range<size_t> &range) {
        for (size_t i = range.begin(); i < range.end(); ++ i) {
            const SupportLayer &support = *support_layers[i];
            if (support.support_fills.entities.empty())
                continue;
            const Layer *layer = object_layer_at_print_z(object, support.print_z);
            if (layer == nullptr || layer->lslices.empty())
                continue;
            SupportLinesByWidth lines;
            collect_support_lines(&support.support_fills, lines);
            if (lines.empty())
                continue;
            // Built from the points: the box of a single horizontal or vertical line counts as undefined and
            // BoundingBox::merge() would skip it.
            BoundingBox lines_bb;
            lines_bb.min = Point(std::numeric_limits<coord_t>::max(), std::numeric_limits<coord_t>::max());
            lines_bb.max = Point(std::numeric_limits<coord_t>::lowest(), std::numeric_limits<coord_t>::lowest());
            for (const auto &[w, pls] : lines)
                for (const Polyline &pl : pls)
                    for (const Point &p : pl.points) {
                        lines_bb.min = lines_bb.min.cwiseMin(p);
                        lines_bb.max = lines_bb.max.cwiseMax(p);
                    }
            lines_bb.defined = true;
            if (! lines_bb.overlap(get_extents(layer->lslices)))
                continue;
            // Only the slices near the support, shrunk a little so a line along the outline does not count.
            ExPolygons slices_near;
            for (const ExPolygon &ex : layer->lslices)
                if (get_extents(ex).overlap(lines_bb))
                    slices_near.emplace_back(ex);
            const ExPolygons inside = shrink_ex(slices_near, scaled<float>(INSET_MM));
            if (inside.empty())
                continue;
            double a = 0.;
            for (const auto &[w_um, pls] : lines) {
                double len = 0.;
                for (const Polyline &pl : intersection_pl(pls, inside))
                    len += unscaled<double>(pl.length());
                a += len * w_um * 0.001;
            }
            area[i] = a;
        }
    });

    for (size_t i = 0; i < area.size(); ++ i)
        if (area[i] >= min_area_mm2) {
            if (report.layers == 0)
                report.first_z = support_layers[i]->print_z;
            ++ report.layers;
            report.max_area_mm2 = std::max(report.max_area_mm2, area[i]);
        }
    return report;
}

std::string warning_text(const Report &report, const std::string &object_name)
{
    if (report.empty())
        return {};
    return Slic3r::format(_u8L("Object %1%: support overlaps the model on %2% layer(s) from a height of %3% mm. "
                               "The support prints inside the part there; please check those layers in the preview."),
                          object_name, report.layers, std::round(report.first_z * 100.) / 100.);
}

} // namespace support_overlap
} // namespace Slic3r
