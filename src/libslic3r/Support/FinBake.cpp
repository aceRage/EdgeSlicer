// The fin bake (see FinBake.hpp). The technique is Slant3D's designed-in supports, as specified by Support
// Fins (gittrahan/support-fins, printfins.com, MIT); this is an independent native implementation.

#include "FinBake.hpp"

#include "../ClipperUtils.hpp"
#include "../Flow.hpp"
#include "../I18N.hpp"
#include "../Layer.hpp"
#include "../Model.hpp"
#include "../Print.hpp"
#include "../PrintConfig.hpp"
#include "../TriangleSelector.hpp"

#include <boost/log/trivial.hpp>

#include <algorithm>
#include <cmath>

namespace Slic3r {

double fin_bake_gap(FinBakePlacement placement, double sliced_gap)
{
    const double gap = std::max(0., sliced_gap);
    return placement == FinBakePlacement::PartOfObject ? std::max(gap, FIN_BAKE_PART_MIN_GAP) : gap;
}

brimfins::BrimFinSettings brim_fin_bake_settings(const brimfins::BrimFinSettings &sliced, FinBakePlacement placement)
{
    brimfins::BrimFinSettings s = sliced;
    if (placement != FinBakePlacement::PartOfObject)
        return s;
    // Parts of one object are unioned layer by layer and slice closing welds anything closer than about 0.1 mm, so
    // a gap the bake keeps must be FIN_BAKE_PART_MIN_GAP at least. An attached fin (gap 0) is meant to be one with
    // the part and stays 0.
    if (s.gap > EPSILON)
        s.gap = std::max(s.gap, FIN_BAKE_PART_MIN_GAP);
    if (s.web_gap > EPSILON)
        s.web_gap = std::max(s.web_gap, FIN_BAKE_PART_MIN_GAP);
    else
        // Touching: run into the part, so the volumes overlap and fuse instead of meeting on a zero-width seam.
        s.web_penetration = std::max(s.web_penetration, BRIM_FIN_BAKE_WEB_OVERLAP);
    return s;
}

double fin_bake_tine_width(FinBakeTines tines, double line_width)
{
    return tines == FinBakeTines::Wide ? FIN_BAKE_WIDE_TINE_LINES * line_width : line_width;
}

std::vector<coordf_t> bake_layer_height_profile(const PrintObject &source, double top_z)
{
    std::vector<coordf_t> out;
    const auto           &layers = source.layers();
    if (layers.size() < 2 || top_z <= EPSILON)
        return out;
    const double lh = source.config().layer_height.value;
    if (std::all_of(layers.begin() + 1, layers.end(), [lh](const Layer *l) { return std::abs(l->height - lh) < EPSILON; }))
        return out;
    // The profile's Z is the object's own, before the Z shrinkage compensation generate_object_layers applies.
    const SlicingParameters &sp = source.slicing_parameters();
    const double c      = sp.object_shrinkage_compensation_z > EPSILON ? sp.object_shrinkage_compensation_z : 1.;
    const double bottom = layers.front()->print_z - layers.front()->height;
    for (const Layer *l : layers) {
        const double z0 = l->print_z - l->height - bottom;
        if (z0 >= top_z - EPSILON)
            break;
        const double z1 = std::min(l->print_z - bottom, top_z);
        out.insert(out.end(), { coordf_t(z0 / c), coordf_t(l->height), coordf_t(z1 / c), coordf_t(l->height) });
    }
    // The last entry must be the object's top exactly, or the slicer drops the profile.
    if (! out.empty())
        out[out.size() - 2] = coordf_t(top_z / c);
    return out;
}

double bake_mesh_top(const indexed_triangle_set &mesh)
{
    double top = 0.;
    for (const Vec3f &v : mesh.vertices)
        top = std::max(top, double(v.z()));
    return top;
}

FinBakeResult plan_fin_bake(const PrintObject &object, const FinBakeOptions &options)
{
    FinBakeResult            res;
    const PrintObjectConfig &cfg = object.config();
    if (object.layers().size() < 2) {
        res.error = L("the object is not sliced");
        return res;
    }
    // The fins stand on the bed, which a raft is not (the live generator refuses a raft too).
    if (object.has_raft()) {
        res.error = L("objects printed on a raft are not supported");
        return res;
    }
    const fins::FinSettings st = fins::settings_of(object);
    res.fins_on      = st.painted_fins();
    res.walls_on     = PrintObject::has_fin_walls(cfg);
    res.brim_fins_on = PrintObject::has_brim_fins(cfg);
    res.brim_type    = cfg.brim_type.value;
    if (! res.fins_on && ! res.walls_on && ! res.brim_fins_on) {
        res.error = L("support fins, fin walls and brim fins are off for this object");
        return res;
    }

    // Exactly the settings of the slice, so the bake is the fins the preview showed. The one exception is
    // a part's gap, which never goes below FIN_BAKE_PART_MIN_GAP: the fins are planned with the slice's
    // settings and only sliced with the part's gap.
    fins::FinSettings mesh_st = st;
    mesh_st.gap          = fin_bake_gap(options.placement, st.gap);
    res.sliced_gap       = st.gap;
    res.gap              = mesh_st.gap;
    res.tine_width       = fin_bake_tine_width(options.tines, st.line_width);
    res.first_layer_line_width = support_material_1st_layer_flow(&object, float(object.layers().front()->height)).width();
    res.layer_height     = cfg.layer_height.value;
    res.support_filament = cfg.support_filament.value;

    const std::vector<fins::FinLayer> layers = fins::layers_of(object);
    const size_t                      n      = layers.size();
    const bool                        regap  = std::abs(mesh_st.gap - st.gap) > EPSILON;
    // What the live fins and walls plan with too (they win the space from other support, Fins.hpp): support
    // blocker volumes in the way, and painted blockers remove the fins and walls they touch.
    std::vector<ExPolygons> obstacles, blockers;
    fins::fin_blockers(object, obstacles, blockers);

    if (res.fins_on) {
        res.plan = fins::plan_fins(layers, st, fins::painted_fin_spots(object), &res.report);
        // The planner's counts (lean, painted spots) stay; the slicer adds its own.
        if (! res.plan.fins.empty())
            res.slices = fins::slice_fins(layers, mesh_st, res.plan, &obstacles, &blockers, &res.report, {});
    }
    if (res.slices.size() != n)
        res.slices.assign(n, fins::FinSlice());

    // The walls, as the support step plans them (plan_fin_walls, called here directly so a shared object bakes too).
    std::vector<ExPolygons> wall_clip, wall_obstacles;
    if (res.walls_on) {
        const fins::WallSettings wst = fins::wall_settings_of(object);
        // The edge fins' footprint as the support step sees it: the fins sliced at the slice's gap with the blockers.
        auto footprint_of = [n](const std::vector<fins::FinSlice> &slices) {
            std::vector<ExPolygons> out(n);
            for (size_t i = 0; i < n && i < slices.size(); ++i)
                if (! slices[i].body.empty() || ! slices[i].tine_areas.empty()) {
                    ExPolygons f = slices[i].body;
                    expolygons_append(f, slices[i].tine_areas);
                    out[i] = union_ex(f);
                }
            return out;
        };
        std::vector<ExPolygons> fin_foot;
        if (! res.plan.fins.empty())
            fin_foot = footprint_of(regap ? fins::slice_fins(layers, st, res.plan, &obstacles, &blockers, nullptr, {}) : res.slices);
        // Fin spots painted on downward faces ask for walls (D8).
        std::vector<stabilizers::PaintedSpot> spots = fins::painted_fin_spots(object);
        spots.erase(std::remove_if(spots.begin(), spots.end(), [](const stabilizers::PaintedSpot &s) { return ! fins::is_downward_spot(s); }),
                    spots.end());
        fins::WallPlan wp = fins::plan_walls(layers, wst, fins::overhang_offsets(object), &obstacles, &blockers, {}, &spots,
                                             fin_foot.empty() ? nullptr : &fin_foot);
        res.wall_report = wp.report;
        // Keep out of: the blocker volumes and the baked fins.
        wall_obstacles = obstacles;
        wall_obstacles.resize(n);
        if (! res.plan.fins.empty()) {
            const std::vector<ExPolygons> baked_foot = regap ? footprint_of(res.slices) : std::move(fin_foot);
            for (size_t i = 0; i < n; ++i)
                if (! baked_foot[i].empty()) {
                    expolygons_append(wall_obstacles[i], baked_foot[i]);
                    wall_obstacles[i] = union_ex(wall_obstacles[i]);
                }
        }
        if (regap && ! wp.walls.empty()) {
            // A part's gap: the same walls, sliced again with it (planned with the slice's, as the fins).
            fins::WallSettings mwst = wst;
            mwst.fin.gap            = mesh_st.gap;
            wp.clip                 = fins::part_clearance(layers, mwst.fin.gap, true);
            if (mwst.mode == sfwFull)
                wp.standable = fins::part_tops(layers, mwst.fin.gap);
            fins::WallReport r = wp.report;
            r.walls_standing = r.tines = r.tines_skipped = r.blocked = r.on_part = r.windows = r.cut_walls = 0;
            wp.slices = fins::slice_walls(layers, mwst, wp, &wall_obstacles, &blockers, &r, {}, &wp.clip);
            // The painted spots out of reach are the plan's.
            r.painted_unreachable = wp.report.painted_unreachable;
            res.wall_report       = r;
        }
        res.walls       = std::move(wp.walls);
        res.wall_slices = std::move(wp.slices);
        wall_clip       = std::move(wp.clip);
        append_fin_bake_slices(res.slices, wall_bake_slices(res.wall_slices));
        for (const fins::WallSlice &s : res.wall_slices)
            res.wall_tines += s.tines.size();
    }

    // The brim fins (design_brim_upgrades.md 2.9): planned with the slice's settings, sliced with the bake's, from the
    // one geometry source the live brim fins print from. They keep out of what the live ones keep out of, except
    // the other support: support generated after the bake keeps its distance from model geometry, as for the fins.
    // The support fins and fin walls baked with them are in their way, as live.
    // Planned through plan_brim_fins_of, as generate_brim_fins does, so the Brim Ears points (Painted / Auto) bake
    // exactly where they print.
    bool brim_any = false;
    if (res.brim_fins_on) {
        res.brim_sliced_settings = brimfins::settings_of(object);
        res.brim_settings        = brim_fin_bake_settings(res.brim_sliced_settings, options.placement);
        res.brim_plan            = brimfins::plan_brim_fins_of(object, layers, res.brim_sliced_settings, &res.brim_report);
        if (! res.brim_plan.sites.empty()) {
            std::vector<ExPolygons> brim_obstacles(n);
            for (size_t i = 0; i < n; ++i) {
                ExPolygons o;
                if (i < obstacles.size())
                    expolygons_append(o, obstacles[i]);
                if (i < blockers.size())
                    expolygons_append(o, blockers[i]);
                const fins::FinSlice &f = res.slices[i];
                expolygons_append(o, f.body);
                expolygons_append(o, f.tine_areas);
                expolygons_append(o, f.tip_areas);
                if (! o.empty())
                    brim_obstacles[i] = union_ex(o);
            }
            res.brim_slices = brimfins::brim_fin_slices(layers, res.brim_settings, res.brim_plan, &brim_obstacles, &res.brim_report);
            res.brim_slices.resize(n);
            for (const fins::FinSlice &s : res.brim_slices) {
                res.brim_webs += s.tines.size();
                brim_any = brim_any || ! s.body.empty();
            }
            append_fin_bake_slices(res.slices, std::vector<fins::FinSlice>(res.brim_slices));
        }
    }

    if (res.plan.fins.empty() && res.walls.empty() && ! brim_any) {
        if (res.brim_fins_on && ! res.fins_on && ! res.walls_on)
            res.error = res.brim_plan.sites.empty() ? L("no brim fin fits this object with its settings (no corner sharp enough)") :
                                                      L("every brim fin was left out (support blockers, or no room beside the part)");
        else if (! res.walls_on && ! res.brim_fins_on)
            res.error = res.report.painted_without_paint ? L("no fin spots are painted on this object") : L("no fin fits this object with its settings");
        else if (! res.fins_on && ! res.brim_fins_on)
            res.error = L("no fin wall fits this object's overhangs with its settings");
        else
            res.error = L("no fin, fin wall or brim fin fits this object with its settings");
        return res;
    }

    fins::FinTineOptions tines;
    tines.width        = res.tine_width;
    tines.stop_at_part = options.placement == FinBakePlacement::SeparateObject;
    tines.first_layer_line_width = res.first_layer_line_width;
    // Wide wall tips keep the walls' clearance off the part and out of their obstacles, as the walls do.
    std::vector<ExPolygons> tip_keep_out;
    if (! res.walls.empty() && std::abs(res.tine_width - st.line_width) > EPSILON && wall_clip.size() == n) {
        tip_keep_out = fins::grown_obstacles(n, &wall_obstacles, st.line_width);
        for (size_t i = 0; i < n; ++i)
            if (! wall_clip[i].empty()) {
                expolygons_append(tip_keep_out[i], wall_clip[i]);
                tip_keep_out[i] = union_ex(tip_keep_out[i]);
            }
        tines.tip_keep_out = &tip_keep_out;
    }
    res.bands          = fins::fin_mesh_layers(layers, res.slices, mesh_st, tines);
    for (size_t i = 0; i < n; ++i) {
        if (! res.slices[i].tines.empty())
            res.tines += res.slices[i].tines.size();
        if (! res.bands[i].sections.empty())
            res.fin_top = std::max(res.fin_top, res.bands[i].top_z);
    }
    // The brim fins' webs are counted on their own.
    res.tines -= std::min(res.tines, res.brim_webs);
    if (res.fin_top <= 0.)
        res.error = res.walls.empty() ? L("every fin was removed (support blockers, or no room beside the part)") :
                                        L("every fin and fin wall was removed (support blockers, or no room beside or under the part)");
    return res;
}

void append_fin_bake_slices(std::vector<fins::FinSlice> &into, std::vector<fins::FinSlice> &&from)
{
    if (into.size() < from.size())
        into.resize(from.size());
    for (size_t i = 0; i < from.size(); ++i) {
        fins::FinSlice &a = into[i];
        fins::FinSlice &b = from[i];
        if (! b.body.empty()) {
            if (a.body.empty())
                a.body = std::move(b.body);
            else {
                expolygons_append(a.body, std::move(b.body));
                a.body = union_ex(a.body);
            }
        }
        polylines_append(a.tines, std::move(b.tines));
        expolygons_append(a.tine_areas, std::move(b.tine_areas));
        polylines_append(a.tips, std::move(b.tips));
        expolygons_append(a.tip_areas, std::move(b.tip_areas));
    }
}

std::vector<fins::FinSlice> wall_bake_slices(const std::vector<fins::WallSlice> &walls)
{
    // Not to_fin_slices: that prints the tips as tines, which the bake would rebuild as straight chords.
    std::vector<fins::FinSlice> out(walls.size());
    for (size_t i = 0; i < walls.size(); ++i) {
        const fins::WallSlice &s = walls[i];
        fins::FinSlice        &f = out[i];
        f.body       = s.body;
        f.tines      = s.tines;
        f.tine_areas = s.tine_areas;
        f.tips       = s.tips;
        f.tip_areas  = s.tip_areas;
    }
    return out;
}

FinBakeResult bake_fins(const PrintObject &object, const FinBakeOptions &options)
{
    FinBakeResult res = plan_fin_bake(object, options);
    if (! res.error.empty())
        return res;

    res.mesh = fins::fin_mesh(res.bands, {}, &res.mesh_report);
    if (res.mesh.indices.empty()) {
        res.error = L("the fin mesh came out empty");
        return res;
    }

    // The mesh is in the sliced frame: XY around the object's centre (print coordinates less the instance
    // shift), Z above the bed. The same frames as the stabilizer bake (StabilizerBake.cpp).
    if (options.placement == FinBakePlacement::SeparateObject) {
        res.layer_profile = bake_layer_height_profile(object, bake_mesh_top(res.mesh));
        const Vec2d c = unscaled(object.center_offset());
        for (Vec3f &v : res.mesh.vertices)
            v = Vec3f(v.x() + float(c.x()), v.y() + float(c.y()), v.z());
        for (const PrintInstance &pi : object.instances()) {
            const Point off(pi.shift.x() - object.center_offset().x(), pi.shift.y() - object.center_offset().y());
            const Vec2d o = unscaled(off);
            res.instance_offsets.emplace_back(o.x(), o.y(), 0.);
        }
    } else
        // The source object's own coordinates: undo trafo_centered() (instance rotation, scale and Z).
        its_transform(res.mesh, object.trafo_centered().inverse(), true);

    BOOST_LOG_TRIVIAL(info) << "Fin bake: " << res.plan.fins.size() << " fins, " << res.walls.size() << " fin walls ("
                            << res.brim_report.fins_standing << " brim fins with " << res.brim_webs << " web beads, "
                            << res.wall_report.windows << " windows), " << res.tines << " tines (" << res.wall_tines << " on walls), "
                            << res.mesh_report.prisms << " prisms, " << res.mesh_report.triangles << " triangles, "
                            << (res.mesh_report.unioned ? "unioned" : "overlapping prisms") << ", "
                            << (res.mesh_report.closed ? "closed" : "NOT closed") << ", gap " << res.gap << " mm, tine width "
                            << res.tine_width << " mm";
    return res;
}

const char *fin_bake_part_name(const FinBakeResult &result)
{
    return result.brim_fins_on && result.plan.fins.empty() && result.walls.empty() ? BRIM_FIN_BAKE_PART_NAME : FIN_BAKE_PART_NAME;
}

bool has_baked_brim_fins(const ModelObject &object)
{
    return std::any_of(object.volumes.begin(), object.volumes.end(),
                       [](const ModelVolume *v) { return v != nullptr && v->is_model_part() && v->name == BRIM_FIN_BAKE_PART_NAME; });
}

std::string fin_bake_object_name(const ModelObject &source)
{
    return (source.name.empty() ? std::string("object") : source.name) + " fins";
}

ModelObject *apply_fin_bake(Model &model, ModelObject &source, const FinBakeResult &result, const FinBakeOptions &options)
{
    if (result.mesh.indices.empty())
        return nullptr;

    ModelObject *target = nullptr;
    if (options.placement == FinBakePlacement::SeparateObject) {
        // The filament: the source's support filament when it has one, else whatever the source prints with.
        const int source_extruder = source.config.has("extruder") ? source.config.opt_int("extruder") : 0;
        const int extruder        = result.support_filament > 0 ? result.support_filament : source_extruder;

        ModelObject *obj = model.add_object();
        obj->name        = fin_bake_object_name(source);
        ModelVolume *vol = obj->add_volume(TriangleMesh(result.mesh));
        vol->name        = obj->name;
        // Settings that make it print like a support wall - and that Orca and a Bambu-compatible export
        // keep. Bambu Studio drops the EdgeSlicer-only ones; the geometry prints there on defaults.
        obj->config.set_key_value("extruder", new ConfigOptionInt(extruder));
        obj->config.set_key_value("enable_support", new ConfigOptionBool(false));
        obj->config.set_key_value("brim_type", new ConfigOptionEnum<BrimType>(btNoBrim));
        // Never fins or fin walls on the fins, nor stabilizers.
        obj->config.set_key_value("support_fins", new ConfigOptionEnum<SupportFinsMode>(sfmOff));
        obj->config.set_key_value("support_fin_walls", new ConfigOptionEnum<SupportFinWallsMode>(sfwOff));
        obj->config.set_key_value("stabilizer_supports", new ConfigOptionEnum<StabilizerMode>(smOff));
        obj->config.set_key_value("brim_fins", new ConfigOptionEnum<BrimFinsMode>(bfmOff));
        // The tines are one layer of the source: slice the fins at the same height.
        if (result.layer_height > 0.)
            obj->config.set_key_value("layer_height", new ConfigOptionFloat(result.layer_height));
        // Height ranges, a variable layer height profile: the source's own layers.
        if (! result.layer_profile.empty())
            obj->layer_height_profile.set(result.layer_profile);
        if (result.instance_offsets.empty())
            obj->add_instance();
        for (const Vec3d &offset : result.instance_offsets) {
            ModelInstance *inst = obj->add_instance();
            // Rotation and scale are in the vertices already; only the position is the instance's.
            inst->set_offset(offset);
            inst->set_rotation(Vec3d::Zero());
            inst->set_scaling_factor(Vec3d::Ones());
            inst->set_mirror(Vec3d::Ones());
        }
        obj->invalidate_bounding_box();
        target = obj;
    } else {
        // No settings of its own: the fins share the object's region, so the tines are one with the part's
        // perimeters (a part with its own walls, infill or filament would be a region of its own).
        ModelVolume *vol = source.add_volume(TriangleMesh(result.mesh), ModelVolumeType::MODEL_PART);
        vol->name        = fin_bake_part_name(result);
        source.invalidate_bounding_box();
        target = &source;
    }

    // Not twice: the source would print its live fins and walls beside the baked ones. Only the switches the
    // slice had on go; the other fin settings stay for a later bake.
    if (result.fins_on)
        source.config.set_key_value("support_fins", new ConfigOptionEnum<SupportFinsMode>(sfmOff));
    if (result.walls_on)
        source.config.set_key_value("support_fin_walls", new ConfigOptionEnum<SupportFinWallsMode>(sfwOff));
    if (result.brim_fins_on)
        source.config.set_key_value("brim_fins", new ConfigOptionEnum<BrimFinsMode>(bfmOff));
    // The baked brim fins are model geometry: ears would be planned round their feet and corners (design 2.9).
    if (options.brim_ears_off && result.brim_fins_on && is_brim_ears_type(result.brim_type))
        source.config.set_key_value("brim_type", new ConfigOptionEnum<BrimType>(btNoBrim));
    return target;
}

} // namespace Slic3r
