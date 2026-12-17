// Support anchors and brim fins as per-object settings (owner 2026-12-12): two or three objects on one plate, each with
// its own values, the anchors and fins standing only where they are set and following that object's own count and
// radius; an override that turns them off under a print config that has them on; a change to one object's value
// re-running only that object's support step; the print-config-only plate as before; and the per-object values through
// a 3MF save and reload.

#include <catch2/catch.hpp>

#include <cmath>
#include <string>
#include <utility>
#include <vector>

#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>

#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Semver.hpp"
#include "libslic3r/Support/BrimFins.hpp"
#include "libslic3r/Support/SupportAnchors.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Utils.hpp"

using namespace Slic3r;
using Catch::Matchers::WithinAbs;

namespace {

using Settings = std::vector<std::pair<std::string, std::string>>;

struct PlatePrint
{
    Model model;
    Print print;
    const PrintObject &po(size_t i) const { return *print.objects()[i]; }
};

// A box of `size` x `size` x `height` mm, centred on (x, 100), its bottom `lift` mm above the bed (Auto-Drop off), with
// the given per-object overrides.
ModelObject *add_box(PlatePrint &p, const char *name, double x, double size, double height, double lift, const Settings &own)
{
    ModelObject *object = p.model.add_object();
    object->name        = name;
    object->add_volume(TriangleMesh(its_make_cube(size, size, height)));
    object->add_instance()->set_offset(Vec3d(x - 0.5 * size, 100. - 0.5 * size, lift));
    object->auto_drop = false;
    object->ensure_on_bed();
    if (! own.empty()) {
        DynamicPrintConfig c;
        for (const auto &kv : own)
            c.set_deserialize_strict(kv.first, kv.second);
        object->config.assign_config(std::move(c));
    }
    return object;
}

void process(PlatePrint &p, const DynamicPrintConfig &config)
{
    for (ModelObject *object : p.model.objects)
        p.print.auto_assign_extruders(object);
    p.print.apply(p.model, config);
    p.print.set_status_silent();
    p.print.process();
}

DynamicPrintConfig plate_config(const Settings &extra)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "layer_height",               "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "enable_prime_tower",         "0" },
        { "skirt_loops",                "0" },
        { "brim_type",                  "no_brim" },
        { "support_top_z_distance",     "0.2" },
        { "support_bottom_z_distance",  "0.2" },
        { "support_object_xy_distance", "0.35" },
    });
    for (const auto &kv : extra)
        config.set_deserialize_strict(kv.first, kv.second);
    return config;
}

// Anchors: supports on for the whole plate, the anchors as given.
DynamicPrintConfig anchor_plate(const char *anchors, const Settings &extra = {})
{
    Settings s = { { "enable_support", "1" }, { "support_type", "normal(auto)" }, { "support_anchors", anchors } };
    s.insert(s.end(), extra.begin(), extra.end());
    return plate_config(s);
}

// Brim fins: supports off for the whole plate, the fins as given.
DynamicPrintConfig fin_plate(const char *brim_fins, const Settings &extra = {})
{
    Settings s = { { "enable_support", "0" }, { "brim_fins", brim_fins } };
    s.insert(s.end(), extra.begin(), extra.end());
    return plate_config(s);
}

const SupportLayer *support_layer_at_z(const PrintObject &po, double z)
{
    for (const SupportLayer *sl : po.support_layers())
        if (std::abs(sl->print_z - z) < 1e-6)
            return sl;
    return nullptr;
}

void collect(const ExtrusionEntityCollection &c, std::vector<const ExtrusionEntity *> &out)
{
    for (const ExtrusionEntity *ee : c.entities) {
        if (const auto *sub = dynamic_cast<const ExtrusionEntityCollection *>(ee))
            collect(*sub, out);
        else
            out.push_back(ee);
    }
}

// The anchor tips on the gap layer under a lifted box: one interface loop or stroke per tip.
size_t tips_at(const PrintObject &po, double z)
{
    const SupportLayer *sl = support_layer_at_z(po, z);
    if (sl == nullptr)
        return 0;
    std::vector<const ExtrusionEntity *> ents;
    collect(sl->support_fills, ents);
    for (const auto &kv : sl->interface_by_extruder)
        collect(kv.second, ents);
    size_t n = 0;
    for (const ExtrusionEntity *ee : ents)
        if (ee->role() == erSupportMaterialInterface)
            ++n;
    return n;
}

const Layer *first_printing_layer(const PrintObject &po)
{
    for (const Layer *l : po.layers())
        if (! l->lslices.empty())
            return l;
    return nullptr;
}

// How far the fins' first-layer foot reaches beyond the part's first layer, mm (the largest of the four sides).
double fin_reach(const PrintObject &po)
{
    const Layer *first = first_printing_layer(po);
    REQUIRE(first != nullptr);
    const BoundingBox part = get_extents(first->lslices);
    const BoundingBox fin  = get_extents(po.brim_fin_foot());
    return unscaled(std::max({ part.min.x() - fin.min.x(), part.min.y() - fin.min.y(), fin.max.x() - part.max.x(),
                               fin.max.y() - part.max.y() }));
}

std::string support_signature(const PrintObject &po)
{
    std::string s;
    for (const SupportLayer *sl : po.support_layers()) {
        std::vector<const ExtrusionEntity *> ents;
        collect(sl->support_fills, ents);
        double len = 0.;
        for (const ExtrusionEntity *ee : ents)
            len += ee->length();
        s += std::to_string(sl->print_z) + ":" + std::to_string(ents.size()) + ":" + std::to_string(len) + ";";
    }
    return s;
}

} // namespace

// --- support anchors -------------------------------------------------------------------------------------------------

TEST_CASE("Per-object support anchors: each object's own mode and count on one plate", "[SupportMaterial][SupportAnchors][PerObjectAddons][slow]")
{
    SECTION("print config off: anchors only on the objects that turn them on, with their own count")
    {
        PlatePrint p;
        add_box(p, "two", 40., 15., 15., 5., { { "support_anchors", "auto" }, { "support_anchor_count", "2" } });
        add_box(p, "none", 100., 15., 15., 5., {});
        add_box(p, "four", 160., 15., 15., 5., { { "support_anchors", "auto" }, { "support_anchor_count", "4" } });
        process(p, anchor_plate("off"));
        REQUIRE(p.print.objects().size() == 3);
        CHECK(p.po(0).config().support_anchors.value == samAuto);
        CHECK(p.po(1).config().support_anchors.value == samOff);
        CHECK(p.po(2).config().support_anchor_count.value == 4);
        CHECK(tips_at(p.po(0), 5.0) == 2);
        CHECK(tips_at(p.po(1), 5.0) == 0);
        CHECK(tips_at(p.po(2), 5.0) == 4);
        // The planner reads each object's own values too.
        CHECK(anchors::plan_support_anchors(p.po(0)).tines.size() == 2);
        CHECK(anchors::plan_support_anchors(p.po(2)).tines.size() == 4);
    }
    SECTION("print config on: an object's Off override has none, the others follow the print config")
    {
        PlatePrint p;
        add_box(p, "follows", 40., 15., 15., 5., {});
        add_box(p, "off", 100., 15., 15., 5., { { "support_anchors", "off" } });
        add_box(p, "one", 160., 15., 15., 5., { { "support_anchor_count", "1" } });
        process(p, anchor_plate("auto", { { "support_anchor_count", "3" } }));
        REQUIRE(p.print.objects().size() == 3);
        CHECK(tips_at(p.po(0), 5.0) == 3);
        CHECK(tips_at(p.po(1), 5.0) == 0);
        CHECK(tips_at(p.po(2), 5.0) == 1);
    }
    SECTION("an object's own tip diameter: the same tips, wider")
    {
        PlatePrint p;
        add_box(p, "plain", 40., 15., 15., 5., {});
        add_box(p, "wide", 100., 15., 15., 5., { { "support_anchor_tip_diameter", "1.6" } });
        process(p, anchor_plate("auto", { { "support_anchor_count", "1" } }));
        const SupportLayer *a = support_layer_at_z(p.po(0), 5.0);
        const SupportLayer *b = support_layer_at_z(p.po(1), 5.0);
        REQUIRE(a != nullptr);
        REQUIRE(b != nullptr);
        CHECK(area(b->support_islands) > 2. * area(a->support_islands));
    }
}

TEST_CASE("Per-object support anchors: a change to one object's value re-runs only its support", "[SupportMaterial][SupportAnchors][PerObjectAddons][slow]")
{
    PlatePrint p;
    add_box(p, "changed", 40., 15., 15., 5., { { "support_anchors", "auto" }, { "support_anchor_count", "2" } });
    add_box(p, "kept", 100., 15., 15., 5., { { "support_anchors", "auto" }, { "support_anchor_count", "2" } });
    const DynamicPrintConfig config = anchor_plate("off");
    process(p, config);
    REQUIRE(tips_at(p.po(0), 5.0) == 2);
    p.model.objects[0]->config.set_key_value("support_anchor_count", new ConfigOptionInt(3));
    p.print.apply(p.model, config);
    CHECK_FALSE(p.po(0).is_step_done(posSupportMaterial));
    CHECK(p.po(1).is_step_done(posSupportMaterial));
    CHECK(p.po(0).is_step_done(posSlice));
    p.print.process();
    CHECK(tips_at(p.po(0), 5.0) == 3);
    CHECK(tips_at(p.po(1), 5.0) == 2);
}

TEST_CASE("Per-object support anchors: print config only, a single object as before", "[SupportMaterial][SupportAnchors][PerObjectAddons][slow]")
{
    // The value in the print config and the same value as the object's own override slice the same.
    PlatePrint a, b;
    add_box(a, "global", 100., 15., 15., 5., {});
    add_box(b, "own", 100., 15., 15., 5., { { "support_anchors", "auto" }, { "support_anchor_count", "3" } });
    process(a, anchor_plate("auto", { { "support_anchor_count", "3" } }));
    process(b, anchor_plate("off"));
    CHECK(tips_at(a.po(0), 5.0) == 3);
    CHECK(support_signature(a.po(0)) == support_signature(b.po(0)));
}

// --- brim fins -------------------------------------------------------------------------------------------------------

TEST_CASE("Per-object brim fins: each object's own mode, count and radius on one plate", "[SupportMaterial][BrimFins][PerObjectAddons][slow]")
{
    SECTION("print config off: fins only on the objects that turn them on, with their own count and radius")
    {
        PlatePrint p;
        add_box(p, "two_wide", 40., 20., 3., 0., { { "brim_fins", "auto" }, { "brim_fin_count", "2" }, { "brim_fin_radius", "10" } });
        add_box(p, "none", 100., 20., 3., 0., {});
        add_box(p, "four_small", 160., 20., 3., 0., { { "brim_fins", "auto" }, { "brim_fin_radius", "4" } });
        process(p, fin_plate("off"));
        REQUIRE(p.print.objects().size() == 3);
        CHECK(brimfins::settings_of(p.po(0)).radius == 10.);
        CHECK(brimfins::settings_of(p.po(2)).radius == 4.);
        CHECK(p.po(0).brim_fin_foot().size() == 2);
        CHECK(p.po(1).brim_fin_foot().empty());
        CHECK(p.po(1).support_layers().empty());
        CHECK(p.po(2).brim_fin_foot().size() == 4);
        const double wide  = fin_reach(p.po(0));
        const double small = fin_reach(p.po(2));
        CHECK(wide > 8.5);
        CHECK(wide < 11.);
        CHECK(small > 2.5);
        CHECK(small < 5.);
    }
    SECTION("print config on: an object's Off override has none, the others follow the print config")
    {
        PlatePrint p;
        add_box(p, "follows", 40., 20., 3., 0., {});
        add_box(p, "off", 100., 20., 3., 0., { { "brim_fins", "off" } });
        add_box(p, "one", 160., 20., 3., 0., { { "brim_fin_count", "1" } });
        process(p, fin_plate("auto"));
        REQUIRE(p.print.objects().size() == 3);
        CHECK(p.po(0).brim_fin_foot().size() == 4);
        CHECK(p.po(1).brim_fin_foot().empty());
        CHECK(p.po(1).support_layers().empty());
        CHECK(p.po(2).brim_fin_foot().size() == 1);
    }
    SECTION("with a plate brim: the object without fins gets its brim, the one with fins keeps it out of its foot")
    {
        PlatePrint p;
        add_box(p, "fins", 40., 20., 3., 0., { { "brim_fins", "auto" } });
        add_box(p, "plain", 100., 20., 3., 0., {});
        process(p, fin_plate("off", { { "brim_type", "outer_only" }, { "brim_width", "5" } }));
        REQUIRE(p.po(0).brim_fin_foot().size() == 4);
        REQUIRE(p.po(1).brim_fin_foot().empty());
        // Both objects have a brim (plate coordinates: the first stands at x = 40, the second at x = 100).
        bool near_fins = false, near_plain = false;
        for (auto &[id, coll] : p.print.get_brimMap()) {
            std::vector<const ExtrusionEntity *> ents;
            collect(coll, ents);
            for (const ExtrusionEntity *ee : ents)
                for (const Polyline &pl : ee->as_polylines())
                    for (const Point &pt : pl.points) {
                        const double x = unscaled(pt.x());
                        near_fins  |= x < 70.;
                        near_plain |= x > 70.;
                    }
        }
        CHECK(near_fins);
        CHECK(near_plain);
        // No brim line inside the fins' foot (plate coordinates), beyond where they meet.
        ExPolygons foot = p.po(0).brim_fin_foot();
        for (ExPolygon &e : foot)
            e.translate(p.po(0).instances().front().shift);
        const double w = p.print.brim_flow().width();
        for (auto &[id, coll] : p.print.get_brimMap()) {
            std::vector<const ExtrusionEntity *> ents;
            collect(coll, ents);
            for (const ExtrusionEntity *ee : ents)
                CHECK(intersection_pl(ee->as_polylines(), offset_ex(foot, -scaled<float>(0.5 * w))).empty());
        }
    }
}

TEST_CASE("Per-object brim fins: a change to one object's value re-runs only its support", "[SupportMaterial][BrimFins][PerObjectAddons][slow]")
{
    PlatePrint p;
    add_box(p, "changed", 40., 20., 3., 0., { { "brim_fins", "auto" } });
    add_box(p, "kept", 100., 20., 3., 0., { { "brim_fins", "auto" } });
    const DynamicPrintConfig config = fin_plate("off");
    process(p, config);
    REQUIRE(p.po(0).brim_fin_foot().size() == 4);
    p.model.objects[0]->config.set_key_value("brim_fin_count", new ConfigOptionInt(2));
    p.print.apply(p.model, config);
    CHECK_FALSE(p.po(0).is_step_done(posSupportMaterial));
    CHECK(p.po(1).is_step_done(posSupportMaterial));
    p.print.process();
    CHECK(p.po(0).brim_fin_foot().size() == 2);
    CHECK(p.po(1).brim_fin_foot().size() == 4);
}

TEST_CASE("Per-object brim fins: print config only, a single object as before", "[SupportMaterial][BrimFins][PerObjectAddons][slow]")
{
    PlatePrint a, b;
    add_box(a, "global", 100., 20., 3., 0., {});
    add_box(b, "own", 100., 20., 3., 0., { { "brim_fins", "auto" }, { "brim_fin_radius", "8" } });
    process(a, fin_plate("auto", { { "brim_fin_radius", "8" } }));
    process(b, fin_plate("off"));
    CHECK(a.po(0).brim_fin_foot().size() == 4);
    CHECK(support_signature(a.po(0)) == support_signature(b.po(0)));
    CHECK(area(a.po(0).brim_fin_foot()) == area(b.po(0).brim_fin_foot()));
}

// --- 3MF -------------------------------------------------------------------------------------------------------------

TEST_CASE("Per-object support anchors and brim fins survive a 3MF save and reload", "[SupportMaterial][PerObjectAddons][3mf]")
{
    PlatePrint p;
    add_box(p, "anchored", 40., 15., 15., 5.,
            { { "support_anchors", "auto" }, { "support_anchor_count", "2" }, { "support_anchor_tip_diameter", "1.2" },
              { "support_anchor_direction", "vertical" } });
    add_box(p, "plain", 100., 15., 15., 0., {});
    add_box(p, "finned", 160., 20., 3., 0.,
            { { "brim_fins", "auto" }, { "brim_fin_radius", "9" }, { "brim_fin_count", "3" }, { "brim_fin_web_layout", "both" } });

    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    const boost::filesystem::path tmp_root = boost::filesystem::temp_directory_path() /
        ("snorca_tests_object_addons_" + std::to_string(get_current_pid()));
    boost::filesystem::create_directories(tmp_root);
    Slic3r::set_temporary_dir(tmp_root.string());
    const std::string path = (tmp_root / "object_addons.3mf").string();

    PlateData *plate   = new PlateData();
    plate->plate_index = 0;
    for (int i = 0; i < 3; ++i)
        plate->objects_and_instances.emplace_back(i, 0);
    StoreParams sp;
    sp.path            = path.c_str();
    sp.model           = &p.model;
    sp.config          = &config;
    sp.plate_data_list = { plate };
    sp.strategy        = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
    const bool stored  = store_bbs_3mf(sp);
    delete plate;
    REQUIRE(stored);

    Model                     loaded;
    DynamicPrintConfig        loaded_config;
    ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::EnableSilent };
    PlateDataPtrs             plates;
    std::vector<Preset *>     presets;
    bool                      is_bbl = false;
    Semver                    version;
    const bool ok = load_bbs_3mf(path.c_str(), &loaded_config, &ctxt, &loaded, &plates, &presets, &is_bbl, &version, nullptr,
                                 LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::Silence);
    release_PlateData_list(plates);
    REQUIRE(ok);
    REQUIRE(loaded.objects.size() == 3);

    const ModelObject &a = *loaded.objects[0];
    REQUIRE(a.config.has("support_anchors"));
    CHECK(a.config.option("support_anchors")->getInt() == int(samAuto));
    CHECK(a.config.option("support_anchor_count")->getInt() == 2);
    CHECK_THAT(a.config.option("support_anchor_tip_diameter")->getFloat(), WithinAbs(1.2, 1e-9));
    CHECK(a.config.option("support_anchor_direction")->serialize() == "vertical");
    CHECK_FALSE(a.config.has("brim_fins"));

    const ModelObject &b = *loaded.objects[1];
    CHECK_FALSE(b.config.has("support_anchors"));
    CHECK_FALSE(b.config.has("support_anchor_count"));
    CHECK_FALSE(b.config.has("brim_fins"));
    CHECK_FALSE(b.config.has("brim_fin_radius"));

    const ModelObject &c = *loaded.objects[2];
    REQUIRE(c.config.has("brim_fins"));
    CHECK(c.config.option("brim_fins")->getInt() == int(bfmAuto));
    CHECK_THAT(c.config.option("brim_fin_radius")->getFloat(), WithinAbs(9., 1e-9));
    CHECK(c.config.option("brim_fin_count")->getInt() == 3);
    CHECK(c.config.option("brim_fin_web_layout")->serialize() == "both");
    CHECK_FALSE(c.config.has("support_anchors"));

    boost::system::error_code ec;
    boost::filesystem::remove_all(tmp_root, ec);
}
