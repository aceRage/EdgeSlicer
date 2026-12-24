#include "ContourZ.hpp"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <initializer_list>
#include <limits>

#include "Exception.hpp"
#include "ExtrusionEntity.hpp"
#include "ExtrusionEntityCollection.hpp"
#include "Layer.hpp"
#include "Line.hpp"
#include "Point.hpp"
#include "Print.hpp"
#include "SLA/IndexedMesh.hpp"
#include "libslic3r.h"

namespace Slic3r {

// ---------------------------------------------------------------------------------------------
// ContourZSamples
// ---------------------------------------------------------------------------------------------

static inline std::pair<int64_t, int64_t> contour_key(const Point &p)
{
    return { int64_t(p.x()), int64_t(p.y()) };
}

void ContourZSamples::build_index()
{
    this->m_index.clear();
    this->m_index.reserve(this->points.size() * 2);
    for (size_t i = 0; i < this->points.size(); ++i)
        // A self-crossing path can visit the same XY twice; the first sample wins. Both samples
        // were raycast against the same mesh at the same layer, so they agree to within the
        // resampling resolution.
        this->m_index.emplace(contour_key(this->points[i]), this->z[i]);
    this->m_flow_index.clear();
    if (this->flow.size() == this->points.size())
        for (size_t i = 0; i < this->points.size(); ++i)
            this->m_flow_index.emplace(contour_key(this->points[i]), this->flow[i]);
}

float ContourZSamples::flow_at(const Point &p) const
{
    if (this->m_flow_index.empty())
        return 1.f;
    auto it = this->m_flow_index.find(contour_key(p));
    // A piece of a move gets the flow the whole move has there: the emitter takes the mean of a move's two ends, so the
    // pieces add up to the uncut move.
    return it == this->m_flow_index.end() ? this->interpolate(this->flow, p) : it->second;
}

float ContourZSamples::z_at(const Point &p) const
{
    if (this->points.empty())
        return 0.f;

    auto it = this->m_index.find(contour_key(p));
    return it == this->m_index.end() ? this->interpolate(this->z, p) : it->second;
}

float ContourZSamples::interpolate(const std::vector<float> &values, const Point &p) const
{
    // Not one of the original samples: a seam split, a clip_end or the end of an acceleration zone introduced it somewhere
    // along a sample segment. Interpolate along the nearest segment. This is rare (at most a couple of
    // points per path), so a linear scan is fine.
    const Vec2d q = p.cast<double>();
    double      best_d2 = std::numeric_limits<double>::max();
    float       best = values.front();
    for (size_t i = 0; i + 1 < this->points.size(); ++i) {
        const Vec2d a = this->points[i].cast<double>();
        const Vec2d b = this->points[i + 1].cast<double>();
        const Vec2d ab = b - a;
        const double len2 = ab.squaredNorm();
        double t = 0.0;
        if (len2 > 0.0)
            t = std::clamp((q - a).dot(ab) / len2, 0.0, 1.0);
        const Vec2d  foot = a + ab * t;
        const double d2 = (q - foot).squaredNorm();
        if (d2 < best_d2) {
            best_d2 = d2;
            best = float(values[i] + t * (double(values[i + 1]) - double(values[i])));
        }
    }
    return best;
}

// ---------------------------------------------------------------------------------------------
// The contouring pass
// ---------------------------------------------------------------------------------------------

static void contour_extrusion_entity(LayerRegion *region, const sla::IndexedMesh &mesh, ExtrusionEntity *extr);

static double follow_slope_down(double angle_rad, double dist)
{
    return -dist * std::sin(angle_rad);
}

static double slope_from_normal(const Eigen::Vector3d &normal)
{
    // Ensure the normal is normalized.
    Eigen::Vector3d n = normal.normalized();
    // Angle between the normal and the vertical.
    return std::acos(std::abs(n.z()));
}

// EdgeSlicer guard for the still-open upstream bug OrcaSlicer#13552 ("perimeter replaced by
// artifacts when minimize wall height non-zero"). Upstream applies the slope drop as a HARD STEP
// at zaa_minimize_perimeter_height: a wall whose slope crosses the threshold part-way along gets a
// half-line-width Z jump mid-path, which is what shreds the perimeter. The upstream advice is to
// set the angle to 0, i.e. to turn the feature off. Instead the adjustment fades in over
// ZAA_SLOPE_RAMP_DEGREES above the threshold, as a smoothstep so that the derivative is continuous
// too - a hard ramp is continuous in value but its corner still shows up as a change of the
// wall's per-layer bead height. Above threshold + band the result is identical to upstream.
static double slope_ramp(double degrees_above_threshold)
{
    const double t = std::clamp(degrees_above_threshold / ZAA_SLOPE_RAMP_DEGREES, 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t);
}

// The whole per-sample decision, as a pure function of numbers. Unit tested directly by
// tests/libslic3r/test_contour_z.cpp.
double contour_z_sample_delta(const ContourZSampleInput &in)
{
    // Delta from the layer's nominal top (print_z) to the mesh surface the ray hit.
    double d = in.hit_distance - (in.print_z - in.slice_z);

    double       max_up     = in.min_z;
    double       min_down   = -(in.height - in.min_z);
    const double half_width = in.half_width;
    if (in.is_ironing) {
        max_up   = in.height;
        min_down = -(in.height + 0.1);
    }

    // Upstream #13510: normalizing a zero vector is UB, so the slope rule needs the hit flag.
    if (in.is_perimeter && in.hit) {
        const double slope_rad     = slope_from_normal(in.hit_normal);
        const double slope_degrees = slope_rad * 180.0 / M_PI;

        if (d > min_down && in.minimize_perimeter_height_deg > 0 && in.minimize_perimeter_height_deg < slope_degrees) {
            double adjustment = follow_slope_down(slope_rad, half_width);
            if (adjustment > 0)
                // Cannot happen: sin() of an angle in [0, pi/2] is non-negative, so
                // follow_slope_down() is non-positive. Belt and braces, and never a throw.
                adjustment = 0;
            // EdgeSlicer guard for OrcaSlicer#13552, see slope_ramp() above.
            d += adjustment * slope_ramp(slope_degrees - in.minimize_perimeter_height_deg);
            if (d < min_down)
                d = min_down;
        }
    }

    if (!in.hit || d < -in.height)
        // This point is too far from the mesh edge, probably because this is not a top surface.
        // Do not contour it: leave the path at its own base, which means a delta of zero in the
        // path's own frame.
        return 0.0;

    if (d > max_up) {
        // Upstream pins everything in (max_up, max_up + tolerance] to exactly max_up and returns 0
        // beyond, so two samples a micron apart in mesh height are emitted a full max_up apart.
        // On a 14 degree wedge that is a 50 um ridge one bead wide along every top-surface band
        // boundary, on every layer. Fade to zero across the same tolerance instead: identical to
        // upstream at d == max_up and at d == max_up + tolerance, continuous in between.
        const double over = d - max_up;
        if (over >= ZAA_TOP_TOLERANCE_MM)
            return 0.0;
        d = max_up * (1.0 - over / ZAA_TOP_TOLERANCE_MM);
    } else if (d < min_down) {
        d = min_down;
    }

    // Shift into the path's own frame (guard 1a, offset_layers). For a flat path z_offset_mm is 0
    // and this is a no-op; for an offset_layers odd wall the whole band moves down by exactly the
    // amount the wall was raised by, so the absolute band stays [lo + min_z, print_z + min_z].
    double d_off = d - in.z_offset_mm;

    if (in.is_perimeter && d_off > 0)
        // Do not increase the height of perimeters as this may create the appearance of a seam.
        // NOTE the reference is the path's OWN base, not print_z: an offset_layers odd wall is
        // already half a layer up and must not be dragged back down to print_z, it just must not
        // go any higher than where it already is.
        d_off = 0;

    return d_off;
}

void contour_z_smooth_profile(std::vector<double> &d, int radius)
{
    if (radius < 1 || d.size() < 3)
        return;
    const int           n = int(d.size());
    std::vector<double> out(d.size());
    for (int i = 0; i < n; ++i) {
        const int lo = std::max(0, i - radius);
        const int hi = std::min(n - 1, i + radius);
        double    sum = 0.0;
        for (int j = lo; j <= hi; ++j)
            sum += d[j];
        out[i] = sum / double(hi - lo + 1);
    }
    d.swap(out);
}

void contour_z_thin_samples(std::vector<Vec2d> &xy, std::vector<double> &d, std::vector<char> &is_original, double min_len)
{
    if (min_len <= 0.0 || xy.size() < 3)
        return;
    const double min_len2 = min_len * min_len;
    size_t       out      = 1;
    for (size_t k = 1; k < xy.size(); ++k) {
        const bool keep = is_original[k] || k + 1 == xy.size() || (xy[k] - xy[out - 1]).squaredNorm() >= min_len2;
        if (!keep)
            continue;
        xy[out]          = xy[k];
        d[out]           = d[k];
        is_original[out] = is_original[k];
        ++out;
    }
    xy.resize(out);
    d.resize(out);
    is_original.resize(out);
}

// The fastest speed a contoured path of this role can run at: the role's configured speed (the
// largest over extruders). Dynamic slow-downs only lower it, so a segment-rate cap computed from it
// holds for the real feed rate too.
static double contour_z_role_max_speed(const PrintRegionConfig &config, ExtrusionRole role)
{
    const ConfigOptionFloats *opt = nullptr;
    switch (role) {
    case erTopSolidInfill: opt = &config.top_surface_speed; break;
    case erIroning: opt = &config.ironing_speed; break;
    case erExternalPerimeter: opt = &config.outer_wall_speed; break;
    case erPerimeter: opt = &config.inner_wall_speed; break;
    default: return 0.0;
    }
    double v = 0.0;
    for (double s : opt->values)
        v = std::max(v, s);
    return v;
}

double contour_z_segment_feedrate(double f_role_mm_min,
                                  double h_nominal,
                                  double h_seg,
                                  double max_vol_mm3_s,
                                  double mm3_per_mm_seg)
{
    if (f_role_mm_min <= 0.0 || h_nominal <= 1e-9 || h_seg <= 1e-9)
        return f_role_mm_min;

    // Constant volumetric flow.
    //
    // The emitter has ALREADY scaled this segment's E by (h_seg / h_nominal) - the bead really
    // is that much thinner. What the role's F was chosen for is a bead h_nominal tall: at that
    // F the extruder delivers its nominal mm3/s. Running the same F over a bead (h_seg/h_nominal)
    // as tall means the material has to be laid down over the same distance in the same time out
    // of a much smaller cross-section - the thin end starves, and the Z axis is making its
    // fastest moves exactly there. Scaling F by the same ratio restores the balance: the melt
    // rate, the volume per unit of path, and the time the Z axis has for each step all return to
    // what the role was tuned for.
    //
    //     F_seg = F_role * h_seg / h_nominal
    //
    // so a half-height segment runs at half speed and a segment at the nominal height is
    // untouched.
    double f = f_role_mm_min * (h_seg / h_nominal);

    // Never above the role's own feed rate. A contoured bead can sit up to zaa_min_z PROUD of
    // the nominal height (the top half of the band, on top surfaces), and the ratio would then
    // ask for a speed-up. The role speed is a deliberate ceiling that already carries every
    // dynamic slowdown the fork applies, so ZAA is not allowed to run past it: contoured moves
    // are only ever slowed.
    f = std::min(f, f_role_mm_min);

    // Floor. At zaa_min_z 0.05 on a 0.2 mm layer the thinnest bead asks for a quarter of the
    // role's speed, and a role already slowed by an overhang can put that under 10 mm/s, where
    // the move stops being a print move and starts being a dwell that oozes.
    const double floor_mm_min = ZAA_MIN_SPEED_MM_S * 60.0;
    f = std::max(f, std::min(floor_mm_min, f_role_mm_min));

    // The filament's volumetric cap, on the segment's OWN cross-section. The scaling itself can
    // only reduce flow, but the floor above can push F back up on a very thin bead, and the
    // never-exceed clamp leaves a thicker-than-nominal bead running at the role's full F with a
    // larger cross-section than the cap was computed for. Applied last so it always wins.
    if (max_vol_mm3_s > 0.0 && mm3_per_mm_seg > 1e-12)
        f = std::min(f, 60.0 * max_vol_mm3_s / mm3_per_mm_seg);

    return f;
}

static bool contour_extrusion_path(LayerRegion *region, const sla::IndexedMesh &mesh, ExtrusionPath &path)
{
    if (path.role() != erTopSolidInfill && path.role() != erIroning && path.role() != erExternalPerimeter &&
        path.role() != erPerimeter)
        return false;

    // Guard (1b), offset_layers: the two bonding layers (layer 1 over-extrudes by 1.5x, layer n-2
    // under-extrudes by 0.5x) have a flow that is deliberately NOT the geometric one for their
    // height. Contouring them would mean composing offset_layers' bonding factor with ZAA's height
    // ratio, i.e. exactly the double count the port must avoid, so those paths are left alone.
    if (path.extrusion_multiplier != 1.f)
        return false;

    // Guard (2), sloped entities: scarf-joint seams already own the Z of their path. Upstream
    // throws here; we skip, because this fork emits sloped loops routinely. (The scarf is made in
    // GCode::extrude_loop, after this pass, so no sloped path reaches it; extrude_loop makes no scarf
    // on a contoured loop instead.)
    if (dynamic_cast<const ExtrusionPathSloped *>(&path) != nullptr)
        return false;

    // Curved tops (CurvedTops.cpp) already own the Z of their conformal paths.
    if (path.z_contour != nullptr && path.z_contour->curved_top)
        return false;

    Layer         *layer = region->layer();
    const coordf_t mesh_slice_z = layer->slice_z + mesh.ground_level();
    const coordf_t min_z = region->region().config().zaa_min_z;
    const coordf_t height = layer->height;
    // slice_z and the mesh know no raft: take print_z without it too.
    const coordf_t object_top_z = layer->print_z - layer->object()->slicing_parameters().object_print_z_min;

    const double minimize_perimeter_height_angle = region->region().config().zaa_minimize_perimeter_height;

    // Guard (1a), offset_layers: an odd wall's base Z is print_z + z_offset * height, not print_z.
    // Everything below is expressed as a delta from THAT base, so the emitted Z is
    //     base + d      with     base = print_z + z_offset * height
    // and the absolute band is the same [lo + min_z, print_z + min_z] upstream uses.
    const double z_offset_mm = double(path.z_offset) * double(height);

    const Points &points = path.polyline.points;
    const double  resolution_mm = ZAA_SAMPLE_RESOLUTION_MM;

    if (points.size() < 2)
        // Safety check (upstream #13508). The loop below does not handle paths with fewer than two
        // points correctly.
        return false;

    // Pass 1: resample and raycast. Upstream collapses collinear samples inside this loop; here the
    // whole profile is collected first, because it has to be smoothed as a sequence before the
    // collapse decides which samples survive.
    std::vector<Vec2d>  sample_xy;
    std::vector<double> sample_d;
    std::vector<char>   sample_is_original;

    for (Points::const_iterator it = points.begin(); it != points.end() - 1; ++it) {
        const Vec2d p1d(unscale_(it->x()), unscale_(it->y()));
        const Vec2d p2d(unscale_((it + 1)->x()), unscale_((it + 1)->y()));
        const Vec2d delta = p2d - p1d;

        const double length_mm = delta.norm();
        const int    num_segments = int(std::ceil(length_mm / resolution_mm));
        if (num_segments == 0)
            continue;

        for (int i = 0; i < num_segments + 1; i++) {
            const Vec2d p = p1d + delta * i / num_segments;

            const coordf_t x = p.x();
            const coordf_t y = p.y();

            // Upstream #13510: a single ray UP from the slicing plane. Casting both ways and
            // taking the nearer hit could latch onto the bottom surface and wrongly lower the
            // layer.
            const sla::IndexedMesh::hit_result hit_up = mesh.query_ray_hit({x, y, mesh_slice_z}, {0.0, 0.0, 1.0});

            ContourZSampleInput in;
            in.is_perimeter                   = is_perimeter(path.role());
            in.is_ironing                     = path.role() == erIroning;
            in.hit                            = hit_up.is_hit();
            in.hit_distance                   = hit_up.distance();
            in.hit_normal                     = in.hit ? hit_up.normal() : Vec3d(0.0, 0.0, 1.0);
            in.print_z                        = object_top_z;
            in.slice_z                        = layer->slice_z;
            in.height                         = height;
            in.min_z                          = min_z;
            in.minimize_perimeter_height_deg  = minimize_perimeter_height_angle;
            in.half_width                     = path.width / 2.0;
            in.z_offset_mm                    = z_offset_mm;

            const double d_off = contour_z_sample_delta(in);

            if (!sample_xy.empty() && (p - sample_xy.back()).squaredNorm() < 1e-18) {
                // The last sample of one polyline segment and the first of the next are the same
                // point. Keep one, and keep the "this is a point of the original path" flag.
                if (i == 0)
                    sample_is_original.back() = 1;
                continue;
            }

            sample_xy.push_back(p);
            sample_d.push_back(d_off);
            sample_is_original.push_back(i == 0 ? 1 : 0);
        }
    }

    if (sample_xy.size() < 2)
        return false;

    // Pass 2: low-pass the profile along the path. The raycast follows the mesh exactly, and on a
    // straight ramp that is what we want and what a moving average preserves. What it removes is
    // the sample-to-sample noise: the slope term's dependence on the local facet normal, the facet
    // boundaries themselves, and the corners the clamps introduce.
    contour_z_smooth_profile(sample_d, ZAA_SMOOTH_RADIUS_SAMPLES);

    // Pass 3: the per-path deadband. A path whose entire profile is under ZAA_MIN_PATH_DELTA_MM is
    // left alone rather than contoured by a micron - it would lose arc fitting and gain a Z word on
    // every move for a contour the machine cannot express. Per path, so it cannot create a step.
    double max_abs_d = 0.0;
    for (double v : sample_d)
        max_abs_d = std::max(max_abs_d, std::abs(v));
    if (max_abs_d < ZAA_MIN_PATH_DELTA_MM)
        return false;

    // Pass 3b: zaa_max_segment_rate. Thin the added height samples so that the firmware is never
    // asked for more than the configured number of moves per second at the role's top speed.
    // Default 0: no change, the profile stays as upstream produced it.
    if (const double rate = region->region().config().zaa_max_segment_rate.value; rate > 0.0)
        contour_z_thin_samples(sample_xy, sample_d, sample_is_original,
                               contour_z_min_segment_length(contour_z_role_max_speed(region->region().config(), path.role()), rate));

    // Pass 4: collapse collinear samples, as upstream, but on the smoothed profile.
    Pointf3s contoured_points;
    contoured_points.reserve(sample_xy.size());
    for (size_t k = 0; k < sample_xy.size(); ++k) {
        const Vec3d new_point = {sample_xy[k].x(), sample_xy[k].y(), sample_d[k]};

        if (contoured_points.size() >= 2 && !sample_is_original[k]) {
            // Normally, if the new point is collinear with the last two points, we do not add it to
            // the list of contoured points; we move the last point instead, to avoid a large number
            // of very short segments. But if the new point corresponds to a point of the original
            // path we add it anyway, so that a three-point polyline cannot collapse into a
            // degenerate two-point one (upstream #13508).
            const double dist = line_alg::distance_to_infinite_squared(
                Linef3{contoured_points[contoured_points.size() - 2], contoured_points[contoured_points.size() - 1]},
                new_point);
            if (dist < ZAA_COLLAPSE_TOLERANCE_MM * ZAA_COLLAPSE_TOLERANCE_MM) {
                contoured_points[contoured_points.size() - 1] = new_point;
                continue;
            }
        }

        contoured_points.push_back(new_point);
    }

    if (contoured_points.size() < 2)
        return false;

    auto samples = std::make_shared<ContourZSamples>();
    samples->points.reserve(contoured_points.size());
    samples->z.reserve(contoured_points.size());

    Polyline polyline;
    polyline.points.reserve(contoured_points.size());
    for (const Vec3d &point : contoured_points) {
        const Point pt = Point::new_scale(point.x(), point.y());
        polyline.points.push_back(pt);
        samples->points.push_back(pt);
        samples->z.push_back(float(point.z()));
    }
    samples->build_index();

    path.polyline = std::move(polyline);
    // The resampled polyline invalidates any arc fitting the path may already carry, and contoured
    // paths must not be arc fitted at all - see ExtrusionPath::simplify_by_fitting_arc() and the
    // emitter in GCode.cpp.
    path.polyline.fitting_result.clear();
    path.z_contour = std::move(samples);
    return true;
}

static void contour_extrusion_multipath(LayerRegion *region, const sla::IndexedMesh &mesh, ExtrusionMultiPath &multipath)
{
    for (ExtrusionPath &path : multipath.paths)
        contour_extrusion_path(region, mesh, path);
}

static void contour_extrusion_loop(LayerRegion *region, const sla::IndexedMesh &mesh, ExtrusionLoop &loop)
{
    for (ExtrusionPath &path : loop.paths)
        contour_extrusion_path(region, mesh, path);
}

static void contour_extrusion_entitiy_collection(LayerRegion            *region,
                                                 const sla::IndexedMesh &mesh,
                                                 ExtrusionEntityCollection &collection)
{
    for (ExtrusionEntity *entity : collection.entities)
        contour_extrusion_entity(region, mesh, entity);
}

static void contour_extrusion_entity(LayerRegion *region, const sla::IndexedMesh &mesh, ExtrusionEntity *extr)
{
    // Guard (2). Upstream throws RuntimeError on both sloped types and on anything it does not
    // recognise. This fork routinely produces sloped loops (scarf joints) and carries extrusion
    // entity subclasses of its own, so an unrecognised entity is simply left uncontoured.
    if (dynamic_cast<const ExtrusionPathSloped *>(extr) != nullptr)
        return;
    if (dynamic_cast<const ExtrusionLoopSloped *>(extr) != nullptr)
        return;

    if (ExtrusionMultiPath *multipath = dynamic_cast<ExtrusionMultiPath *>(extr); multipath != nullptr) {
        contour_extrusion_multipath(region, mesh, *multipath);
        return;
    }
    if (ExtrusionPath *path = dynamic_cast<ExtrusionPath *>(extr); path != nullptr) {
        contour_extrusion_path(region, mesh, *path);
        return;
    }
    if (ExtrusionLoop *loop = dynamic_cast<ExtrusionLoop *>(extr); loop != nullptr) {
        contour_extrusion_loop(region, mesh, *loop);
        return;
    }
    if (ExtrusionEntityCollection *collection = dynamic_cast<ExtrusionEntityCollection *>(extr); collection != nullptr) {
        contour_extrusion_entitiy_collection(region, mesh, *collection);
        return;
    }
}

static void handle_extrusion_collection(LayerRegion                        *region,
                                        const sla::IndexedMesh             &mesh,
                                        ExtrusionEntityCollection          &collection,
                                        std::initializer_list<ExtrusionRole> roles)
{
    for (ExtrusionEntity *extr : collection.entities) {
        if (!contains(roles, extr->role()))
            continue;
        contour_extrusion_entity(region, mesh, extr);
    }
}

void Layer::make_contour_z(const sla::IndexedMesh &mesh)
{
    for (LayerRegion *region : this->regions()) {
        if (!region->region().config().zaa_enabled)
            continue;

        handle_extrusion_collection(region, mesh, region->fills,
                                    {erTopSolidInfill, erIroning, erPerimeter, erExternalPerimeter, erMixed});
        handle_extrusion_collection(region, mesh, region->perimeters, {erPerimeter, erExternalPerimeter, erMixed});
    }
}

} // namespace Slic3r
