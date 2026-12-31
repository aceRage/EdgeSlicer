#include "ConflictChecker.hpp"

#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>

#include <algorithm>
#include <functional>
#include <iterator>
#include <unordered_map>
#include <atomic>

namespace Slic3r {

namespace RasterizationImpl {
using IndexPair = std::pair<int64_t, int64_t>;
using Grids     = std::vector<IndexPair>;

inline IndexPair point_map_grid_index(const Point &pt, int64_t xdist, int64_t ydist)
{
    auto x = pt.x() / xdist;
    auto y = pt.y() / ydist;
    return std::make_pair(x, y);
}

inline bool nearly_equal(const Point &p1, const Point &p2) { return std::abs(p1.x() - p2.x()) < SCALED_EPSILON && std::abs(p1.y() - p2.y()) < SCALED_EPSILON; }

// The grid cells the line passes through, in order, into res.
inline void line_rasterization(const Line &line, Grids &res, int64_t xdist = scale_(1), int64_t ydist = scale_(1))
{
    res.clear();
    Point     rayStart     = line.a;
    Point     rayEnd       = line.b;
    IndexPair currentVoxel = point_map_grid_index(rayStart, xdist, ydist);
    IndexPair firstVoxel   = currentVoxel;
    IndexPair lastVoxel    = point_map_grid_index(rayEnd, xdist, ydist);

    Point ray = rayEnd - rayStart;

    double stepX = ray.x() >= 0 ? 1 : -1;
    double stepY = ray.y() >= 0 ? 1 : -1;

    double nextVoxelBoundaryX = (currentVoxel.first + stepX) * xdist;
    double nextVoxelBoundaryY = (currentVoxel.second + stepY) * ydist;

    if (stepX < 0) { nextVoxelBoundaryX += xdist; }
    if (stepY < 0) { nextVoxelBoundaryY += ydist; }

    double tMaxX = ray.x() != 0 ? (nextVoxelBoundaryX - rayStart.x()) / ray.x() : DBL_MAX;
    double tMaxY = ray.y() != 0 ? (nextVoxelBoundaryY - rayStart.y()) / ray.y() : DBL_MAX;

    double tDeltaX = ray.x() != 0 ? static_cast<double>(xdist) / ray.x() * stepX : DBL_MAX;
    double tDeltaY = ray.y() != 0 ? static_cast<double>(ydist) / ray.y() * stepY : DBL_MAX;

    res.push_back(currentVoxel);

    double tx = tMaxX;
    double ty = tMaxY;

    while (lastVoxel != currentVoxel) {
        if (lastVoxel.first == currentVoxel.first) {
            for (int64_t i = currentVoxel.second; i != lastVoxel.second; i += (int64_t) stepY) {
                currentVoxel.second += (int64_t) stepY;
                res.push_back(currentVoxel);
            }
            break;
        }
        if (lastVoxel.second == currentVoxel.second) {
            for (int64_t i = currentVoxel.first; i != lastVoxel.first; i += (int64_t) stepX) {
                currentVoxel.first += (int64_t) stepX;
                res.push_back(currentVoxel);
            }
            break;
        }

        if (tx < ty) {
            currentVoxel.first += (int64_t) stepX;
            tx += tDeltaX;
        } else {
            currentVoxel.second += (int64_t) stepY;
            ty += tDeltaY;
        }
        res.push_back(currentVoxel);
        if (res.size() >= 100000) { // bug
            assert(0);
        }
    }
}

// OrcaSlicer #17335: the cells are only looked up, so a hash map serves.
struct IndexPairHash
{
    size_t operator()(const IndexPair &p) const { return std::hash<int64_t>()(p.first) ^ (std::hash<int64_t>()(p.second) * 0x9e3779b97f4a7c15ull); }
};
} // namespace RasterizationImpl

void LinesBucketQueue::emplace_back_bucket(ExtrusionLayers &&els, const void *objPtr, Point offset)
{
    auto oldSize = line_buckets.capacity();
    line_buckets.emplace_back(std::move(els), objPtr, offset);
    auto newSize = line_buckets.capacity();
    // Since line_bucket_ptr_queue is storing pointers into line_buckets,
    // we need to handle the case where the capacity changes since that makes
    // the existing pointers invalid
    if (oldSize == newSize) {
        line_bucket_ptr_queue.push(&line_buckets.back());
    }
    else { // pointers change, create a new queue from scratch
        decltype(line_bucket_ptr_queue) newQueue;
        for (LinesBucket &bucket : line_buckets) { newQueue.push(&bucket); }
        std::swap(line_bucket_ptr_queue, newQueue);
    }
}

// remove lowest and get the current bottom z
float LinesBucketQueue::getCurrBottomZ()
{
    auto lowest = line_bucket_ptr_queue.top();
    line_bucket_ptr_queue.pop();
    float                      layerBottomZ = lowest->curBottomZ();
    std::vector<LinesBucket *> lowests;
    lowests.push_back(lowest);

    while (line_bucket_ptr_queue.empty() == false && std::abs(line_bucket_ptr_queue.top()->curBottomZ() - lowest->curBottomZ()) < EPSILON) {
        lowests.push_back(line_bucket_ptr_queue.top());
        line_bucket_ptr_queue.pop();
    }

    for (LinesBucket *bp : lowests) {
        float prevZ = bp->curBottomZ();
        bp->raise();
        if (bp->curBottomZ() == prevZ) continue;
        if (bp->valid()) { line_bucket_ptr_queue.push(bp); }
    }
    return layerBottomZ;
}

LineWithIDs LinesBucketQueue::getCurLines() const
{
    LineWithIDs lines;
    for (const LinesBucket &bucket : line_buckets) {
        if (bucket.valid()) {
            LineWithIDs tmpLines = bucket.curLines();
            lines.insert(lines.end(), tmpLines.begin(), tmpLines.end());
        }
    }
    return lines;
}

void getExtrusionPathsFromEntity(const ExtrusionEntityCollection *entity, ExtrusionPaths &paths)
{
    std::function<void(const ExtrusionEntityCollection *, ExtrusionPaths &)> getExtrusionPathImpl = [&](const ExtrusionEntityCollection *entity, ExtrusionPaths &paths) {
        for (auto entityPtr : entity->entities) {
            if (const ExtrusionEntityCollection *collection = dynamic_cast<ExtrusionEntityCollection *>(entityPtr)) {
                getExtrusionPathImpl(collection, paths);
            } else if (const ExtrusionPath *path = dynamic_cast<ExtrusionPath *>(entityPtr)) {
                paths.push_back(*path);
            } else if (const ExtrusionMultiPath *multipath = dynamic_cast<ExtrusionMultiPath *>(entityPtr)) {
                for (const ExtrusionPath &path : multipath->paths) { paths.push_back(path); }
            } else if (const ExtrusionLoop *loop = dynamic_cast<ExtrusionLoop *>(entityPtr)) {
                for (const ExtrusionPath &path : loop->paths) { paths.push_back(path); }
            }
        }
    };
    getExtrusionPathImpl(entity, paths);
}

ExtrusionLayers getExtrusionPathsFromLayer(const LayerRegionPtrs layerRegionPtrs)
{
    ExtrusionLayers perimeters; // periments and infills
    perimeters.resize(layerRegionPtrs.size());
    int i = 0;
    for (LayerRegion *regionPtr : layerRegionPtrs) {
        perimeters[i].layer    = regionPtr->layer();
        perimeters[i].bottom_z = regionPtr->layer()->bottom_z();
        perimeters[i].height   = regionPtr->layer()->height;
        getExtrusionPathsFromEntity(&regionPtr->perimeters, perimeters[i].paths);
        getExtrusionPathsFromEntity(&regionPtr->fills, perimeters[i].paths);
        ++i;
    }
    return perimeters;
}

ExtrusionLayer getExtrusionPathsFromSupportLayer(SupportLayer *supportLayer)
{
    ExtrusionLayer el;
    getExtrusionPathsFromEntity(&supportLayer->support_fills, el.paths);
    el.layer    = supportLayer;
    el.bottom_z = supportLayer->bottom_z();
    el.height   = supportLayer->height;
    return el;
}

ObjectExtrusions getAllLayersExtrusionPathsFromObject(PrintObject *obj)
{
    ObjectExtrusions oe;

    for (auto layerPtr : obj->layers()) {
        auto perimeters = getExtrusionPathsFromLayer(layerPtr->regions());
        oe.perimeters.insert(oe.perimeters.end(), std::make_move_iterator(perimeters.begin()), std::make_move_iterator(perimeters.end()));
    }

    for (auto supportLayerPtr : obj->support_layers()) { oe.support.push_back(getExtrusionPathsFromSupportLayer(supportLayerPtr)); }

    return oe;
}

ConflictComputeOpt ConflictChecker::find_inter_of_lines(const LineWithIDs &lines)
{
    using namespace RasterizationImpl;
    // OrcaSlicer #17335: only looked up, never iterated, so the order of the cells does not matter. The lines of a cell
    // keep their order, so the first intersection found is the same.
    std::unordered_map<IndexPair, std::vector<int>, IndexPairHash> indexToLine;
    Grids indexes;

    for (int i = 0; i < lines.size(); ++i) {
        const LineWithID &l1 = lines[i];
        line_rasterization(l1._line, indexes);
        for (auto index : indexes) {
            auto &possibleIntersectIdxs = indexToLine[index];
            for (auto possibleIntersectIdx : possibleIntersectIdxs) {
                const LineWithID &l2 = lines[possibleIntersectIdx];
                if (auto interRes = line_intersect(l1, l2); interRes.has_value()) { return interRes; }
            }
            possibleIntersectIdxs.push_back(i);
        }
    }
    return {};
}

ConflictResultOpt ConflictChecker::find_inter_of_lines_in_diff_objs(PrintObjectPtrs                   objs,
                                                                    const std::vector<ConflictTower> &towers) // find the first intersection point of lines in different objects
{
    if (objs.empty() && towers.empty()) { return {}; }

    // Orca #12122: instances of one object can collide with each other, so count instances, not objects.
    size_t total_instances = 0;
    for (auto obj : objs) total_instances += obj->instances().size();
    if (total_instances <= 1 && towers.empty()) return {};

    LinesBucketQueue conflictQueue;

    for (const ConflictTower &tower : towers) // each its own bucket id
        conflictQueue.emplace_back_bucket(tower.walls->getTrueExtrusionLayersFromWipeTower(), tower.walls,
                                          { tower.walls->plate_origin.x(), tower.walls->plate_origin.y() });
    for (PrintObject *obj : objs) {
        auto layers = getAllLayersExtrusionPathsFromObject(obj);
        // Orca #12122: check for collisions between all instances; each one is its own bucket id.
        const auto& instances = obj->instances();
        for (size_t inst_idx = 0; inst_idx < instances.size(); ++inst_idx) {
            const PrintInstance& inst = instances[inst_idx];
            const bool is_last_instance = inst_idx + 1 == instances.size();
            if (is_last_instance) {
                conflictQueue.emplace_back_bucket(std::move(layers.perimeters), &inst, inst.shift);
                conflictQueue.emplace_back_bucket(std::move(layers.support), &inst, inst.shift);
            } else {
                conflictQueue.emplace_back_bucket(ExtrusionLayers(layers.perimeters), &inst, inst.shift);
                conflictQueue.emplace_back_bucket(ExtrusionLayers(layers.support), &inst, inst.shift);
            }
        }
    }

    std::vector<LineWithIDs> layersLines;
    std::vector<float>       bottomZs;
    while (conflictQueue.valid()) {
        LineWithIDs lines = conflictQueue.getCurLines();
        float curBottomZ = conflictQueue.getCurrBottomZ();
        bottomZs.push_back(curBottomZ);
        layersLines.push_back(std::move(lines));
    }

    // Orca #17388: each layer gets its own slot, and the lowest conflicting layer is reported, so the report doesn't
    // depend on which task finds a conflict first. A task stops at the first conflict in its range, as the rest of
    // the range is higher.
    std::vector<ConflictComputeOpt> conflicts(layersLines.size());
    tbb::parallel_for(tbb::blocked_range<size_t>(0, layersLines.size()), [&](const tbb::blocked_range<size_t> &range) {
        for (size_t i = range.begin(); i < range.end(); i++) {
            conflicts[i] = find_inter_of_lines(layersLines[i]);
            if (conflicts[i].has_value())
                break;
        }
    });

    const auto conflict = std::find_if(conflicts.begin(), conflicts.end(),
                                       [](const ConflictComputeOpt &c) { return c.has_value(); });
    if (conflict != conflicts.end()) {
        const void *ptr1           = (*conflict)->_obj1;
        const void *ptr2           = (*conflict)->_obj2;
        float       conflictPrintZ = bottomZs[conflict - conflicts.begin()];
        const auto tower_of = [&towers](const void *ptr) {
            return std::find_if(towers.begin(), towers.end(), [ptr](const ConflictTower &tower) { return tower.walls == ptr; });
        };
        if (tower_of(ptr2) != towers.end())
            std::swap(ptr1, ptr2);
        if (tower_of(ptr1) != towers.end()) {
            // ptr1 is now a tower, ptr2 a PrintInstance* or another tower, which its copy then stands for.
            const auto           other = tower_of(ptr2);
            const PrintInstance *inst2 = other != towers.end() ? other->instance : reinterpret_cast<const PrintInstance *>(ptr2);
            return std::make_optional<ConflictResult>("WipeTower", inst2 != nullptr ? inst2->print_object->model_object()->name : "WipeTower",
                                                      conflictPrintZ, nullptr, inst2);
        }
        const PrintInstance *inst1 = reinterpret_cast<const PrintInstance *>(ptr1);
        const PrintInstance *inst2 = reinterpret_cast<const PrintInstance *>(ptr2);
        const PrintObject *obj1 = inst1->print_object;
        const PrintObject *obj2 = inst2->print_object;
        return std::make_optional<ConflictResult>(obj1->model_object()->name, obj2->model_object()->name, conflictPrintZ, inst1, inst2);
    } else
        return {};
}

// The lines run along each other, printed on the same place: no farther than `threshold` (mm) apart, for more than
// `threshold`. Lines that only meet end to end don't.
static bool lines_overlap(const Line &l1, const Line &l2, double threshold)
{
    const Vec2d  v1   = l1.vector().cast<double>();
    const Vec2d  v2   = l2.vector().cast<double>();
    const double len1 = v1.norm();
    const double len2 = v2.norm();
    const double tol  = scale_(threshold);
    // Cheap way out: the longer line's direction leaves the shorter one by more than the tolerance on both ends.
    if (std::min(len1, len2) <= tol || std::abs(cross2(v1, v2)) > 2. * tol * std::max(len1, len2))
        return false;
    const Line  &base  = len1 >= len2 ? l1 : l2;
    const Line  &other = len1 >= len2 ? l2 : l1;
    const Vec2d  dir   = (len1 >= len2 ? v1 : v2) / std::max(len1, len2);
    const Vec2d  a     = (other.a - base.a).cast<double>();
    const Vec2d  b     = (other.b - base.a).cast<double>();
    if (std::abs(cross2(dir, a)) > tol || std::abs(cross2(dir, b)) > tol)
        return false;
    const double from = std::max(0., std::min(dir.dot(a), dir.dot(b)));
    const double to   = std::min(std::max(len1, len2), std::max(dir.dot(a), dir.dot(b)));
    return to - from > tol;
}

ConflictComputeOpt ConflictChecker::line_intersect(const LineWithID &l1, const LineWithID &l2)
{
    constexpr double SUPPORT_THRESHOLD = 100;  // this large almost disables conflict check of supports
    constexpr double OTHER_THRESHOLD   = 0.01;
    if (l1._id == l2._id) { return {}; } // return true if lines are from same object
    Point inter;
    bool  intersect = l1._line.intersection(l2._line, &inter);
    ExtrusionRole r1        = l1._role;
    ExtrusionRole r2        = l2._role;
    bool          both_support = r1 == ExtrusionRole::erSupportMaterial || r1 == ExtrusionRole::erSupportMaterialInterface || r1 == ExtrusionRole::erSupportTransition;
    both_support = both_support && ( r2 == ExtrusionRole::erSupportMaterial || r2 == ExtrusionRole::erSupportMaterialInterface || r2 == ExtrusionRole::erSupportTransition);

    if (intersect) {
        double dist1 = std::min(unscale(Point(l1._line.a - inter)).norm(), unscale(Point(l1._line.b - inter)).norm());
        double dist2 = std::min(unscale(Point(l2._line.a - inter)).norm(), unscale(Point(l2._line.b - inter)).norm());
        double dist  = std::min(dist1, dist2);
        if (dist > (both_support ? SUPPORT_THRESHOLD:OTHER_THRESHOLD)) {
            // the two lines intersects if dist>0.01mm for regular lines, and if dist>1mm for both supports
            return std::make_optional<ConflictComputeResult>(l1._id, l2._id);
        }
    }
    // Edge: parts pushed into each other with their sides in line cross only at the ends of their walls, which doesn't
    // count above, but print those sides over each other.
    if (! both_support && lines_overlap(l1._line, l2._line, OTHER_THRESHOLD))
        return std::make_optional<ConflictComputeResult>(l1._id, l2._id);
    return {};
}

} // namespace Slic3r