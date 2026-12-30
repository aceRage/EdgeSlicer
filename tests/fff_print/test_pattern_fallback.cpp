#include <catch2/catch.hpp>

#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include "gcode_tool_walk.hpp"
#include "test_data.hpp"

#include <algorithm>
#include <map>
#include <string>
#include <vector>

using namespace Slic3r;

// A project or preset from elsewhere can name a pattern that ironing, support ironing or the stabilizers do not offer. They
// took it as it was: the slicer crashed on patterns made from the object's own infill, others printed several times the filament.

namespace {

struct PatternUse
{
    const char                        *key;
    const char                        *role; // printed with the pattern
    std::map<std::string, std::string> settings;
    bool                               post; // a thin post, else a plate on a foot
};

const std::vector<PatternUse> &pattern_uses()
{
    static const std::vector<PatternUse> uses{
        { "ironing_pattern", "Ironing", { { "ironing_type", "top" } }, false },
        { "support_ironing_pattern", "Ironing", { { "enable_support", "1" }, { "support_type", "normal(auto)" }, { "support_ironing", "1" } }, false },
        { "stabilizer_infill_pattern", "Support",
          { { "stabilizer_supports", "auto" }, { "stabilizer_column_shape", "rounded_rect" }, { "stabilizer_column_width", "20" },
            { "stabilizer_column_length", "20" }, { "stabilizer_pillar_diameter", "14" }, { "stabilizer_column_min_height", "0" },
            { "stabilizer_wall_loops", "1" }, { "stabilizer_infill_density", "30%" } }, true },
    };
    return uses;
}

// Filament by role. `on_object`: the pattern is a setting of the object, not of the plate.
std::map<std::string, double> filament_by_role(const PatternUse &use, const std::string &pattern, bool on_object)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({ { "use_relative_e_distances", "1" }, { "layer_change_gcode", "G92 E0" }, { "skirt_loops", "0" } });
    ConfigSubstitutionContext context(ForwardCompatibilitySubstitutionRule::Enable);
    for (const auto &[key, value] : use.settings)
        config.set_deserialize_strict(key, value);

    Model        model;
    ModelObject *object = model.add_object();
    object->name        = "object";
    if (use.post)
        object->add_volume(make_cube(6., 6., 60.));
    else {
        TriangleMesh mesh  = make_cube(10., 10., 6.);
        TriangleMesh plate = make_cube(30., 30., 2.);
        plate.translate(-10.f, -10.f, 6.f);
        mesh.merge(plate);
        object->add_volume(std::move(mesh));
    }
    object->add_instance()->set_offset(Vec3d(100., 100., 0.));
    object->ensure_on_bed();
    if (on_object)
        object->config.set_deserialize(use.key, pattern, context);
    else
        config.set_deserialize(use.key, pattern, context);
    // Stops here instead of in the slicer when the name is taken as it is.
    REQUIRE((on_object ? object->config.get().opt_serialize(use.key) : config.opt_serialize(use.key)) == "rectilinear");
    CHECK(context.substitutions.size() == (pattern == "rectilinear" ? 0 : 1));

    Print print;
    print.apply(model, config);
    REQUIRE(print.validate().string == "");
    print.set_status_silent();
    std::map<std::string, double> out;
    for (const Test::ToolWalkExtrusion &e : Test::walk_tools(Test::gcode(print), 1))
        if (e.travels && e.e > 0.)
            out[e.role] += e.e;
    return out;
}

} // namespace

TEST_CASE("A pattern the setting does not offer prints as the default pattern", "[Pattern][Ironing][Stabilizers][slow]")
{
    for (const PatternUse &use : pattern_uses())
        DYNAMIC_SECTION(use.key) {
            const std::map<std::string, double> right = filament_by_role(use, "rectilinear", false);
            REQUIRE(right.count(use.role) == 1);
            CHECK(filament_by_role(use, "lightning", false) == right);
            CHECK(filament_by_role(use, "adaptivecubic", true) == right);
            CHECK(filament_by_role(use, "lateral-lattice", false) == right);
        }
}
