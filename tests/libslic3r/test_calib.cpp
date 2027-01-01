// Temperature × retraction stringing grid: column / band / temperature schedule and geometry.
#include <catch2/catch.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <sstream>
#include <string>
#include <tuple>
#include <utility>
#include <vector>
#include <boost/filesystem/path.hpp>

#include "libslic3r/CustomGCode.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/calib.hpp"

using namespace Slic3r;

namespace {

Calib_Params grid_params()
{
    Calib_Params p;
    p.mode        = CalibMode::Calib_Temp_Retract_Grid;
    p.start       = 230.;
    p.end         = 205.;
    p.step        = 5.;
    p.band_height = 8.;
    p.retract_start = 0.2;
    p.retract_end   = 1.6;
    p.retract_step  = 0.2;
    p.wait_for_temperature = true;
    p.print_labels         = false;
    return p;
}

bool has_label_vertices(const TriangleMesh &mesh)
{
    // Raised base labels sit on z = 1..1.6 between the two pillars, y = 12.5..17.5 (the pillars cover
    // y = 3..7 and 23..27, and their fillet feet reach y = 10 and 20 at the plate).
    for (const auto &v : mesh.its.vertices)
        if (v.z() > stringing_grid_base_height + 0.05f && v.z() < stringing_grid_base_height + stringing_grid_label_height + 0.05f &&
            v.y() > 11.f && v.y() < 19.f)
            return true;
    return false;
}

// Pillar footprints of a column (in column-mesh coordinates), as add_pillar() places them.
BoundingBoxf pillar_footprint(int which)
{
    const double cx   = 0.5 * stringing_grid_base_x;
    const double cy   = 0.5 * (stringing_grid_base_y - stringing_grid_pillar_gap) + which * stringing_grid_pillar_gap;
    const double half = 0.5 * stringing_grid_pillar_xy;
    return BoundingBoxf(Vec2d(cx - half, cy - half), Vec2d(cx + half, cy + half));
}

} // namespace

TEST_CASE("Stringing grid temperature bands sit between Z boundaries and clamp at the end", "[Calib][TempRetract]")
{
    const Calib_Params params = grid_params();
    CHECK(stringing_grid_band_count(params) == 6);
    CHECK(temp_retract_band_index(params, 0.2) == 0);
    CHECK(temp_retract_band_index(params, stringing_grid_base_height) == 0);
    CHECK(temp_for_z(params, stringing_grid_base_height) == Approx(230.));

    const double boundary = stringing_grid_base_height + params.band_height;
    CHECK(temp_retract_band_index(params, boundary - 1e-6) == 0);
    CHECK(temp_for_z(params, boundary - 1e-6) == Approx(230.));
    CHECK(temp_retract_band_index(params, boundary) == 1);
    CHECK(temp_for_z(params, boundary) == Approx(225.));
    CHECK(temp_retract_band_index(params, boundary + 1e-6) == 1);

    const double last_boundary = stringing_grid_base_height + 5. * params.band_height;
    CHECK(temp_retract_band_index(params, last_boundary) == 5);
    CHECK(temp_for_z(params, last_boundary) == Approx(205.));
    CHECK(temp_retract_band_index(params, 200.) == 5);
    CHECK(temp_for_z(params, 200.) == Approx(205.));
}

TEST_CASE("Stringing grid retraction follows the column schedule", "[Calib][TempRetract]")
{
    Calib_Params params = grid_params();
    const std::vector<double> lens = stringing_grid_retract_schedule(params);
    REQUIRE(lens.size() == 8);
    CHECK(lens.front() == Approx(0.2));
    CHECK(lens.back() == Approx(1.6));
    CHECK(retract_for_column(params, 0) == Approx(0.2));
    CHECK(retract_for_column(params, 3) == Approx(0.8));
    CHECK(retract_for_column(params, 7) == Approx(1.6));
    CHECK(retract_for_column(params, 99) == Approx(1.6));

    params.retract_lengths = {0.2, 0.4, 0.6};
    CHECK(stringing_grid_retract_schedule(params).size() == 3);
    CHECK(retract_for_column(params, 1) == Approx(0.4));
    CHECK(stringing_grid_column_from_name("SG_col_03") == 3);
    CHECK(stringing_grid_column_from_name(stringing_grid_column_name(2)) == 2);
    CHECK(stringing_grid_column_from_name("SG_label") == -1);
    CHECK(stringing_grid_column_from_name("cube") == -1);
}

TEST_CASE("Stringing grid column count is limited by bed width", "[Calib][TempRetract]")
{
    CHECK(stringing_grid_max_columns(270.) == 17);
    CHECK(stringing_grid_columns_fit(17, 270.));
    CHECK_FALSE(stringing_grid_columns_fit(18, 270.));
    CHECK_FALSE(stringing_grid_columns_fit(1, 270.));
}

TEST_CASE("Stringing grid geometry is one pillar pair per column", "[Calib][TempRetract]")
{
    Calib_Params params = grid_params();
    params.retract_lengths = {0.2, 0.4, 0.6};
    params.band_count      = 2;
    params.print_labels    = false;
    params.fillet_base     = false; // the pillar-gap check below reads the pillar faces; the foot has its own test

    const TriangleMesh mesh = make_stringing_grid_column_mesh(params, 0);
    const BoundingBoxf3 bb  = mesh.bounding_box();
    CHECK(bb.size().x() == Approx(stringing_grid_base_x));
    CHECK(bb.size().y() == Approx(stringing_grid_base_y));
    CHECK(bb.size().z() == Approx(stringing_grid_base_height + 2. * params.band_height));
    CHECK_FALSE(has_label_vertices(mesh));

    double pillar_min_y = 1e9, pillar_max_y = -1e9;
    for (const auto &v : mesh.its.vertices) {
        if (v.z() > stringing_grid_base_height + 1.f) {
            pillar_min_y = std::min(pillar_min_y, double(v.y()));
            pillar_max_y = std::max(pillar_max_y, double(v.y()));
        }
    }
    // 4 mm pillars, 20 mm centre-to-centre: outer faces are 24 mm apart.
    CHECK(pillar_max_y - pillar_min_y == Approx(stringing_grid_pillar_gap + stringing_grid_pillar_xy));

    Model model;
    make_stringing_grid(model, params);
    REQUIRE(model.objects.size() == 3);
    for (int col = 0; col < 3; ++col) {
        REQUIRE(model.objects[size_t(col)]->name == stringing_grid_column_name(col));
        REQUIRE_FALSE(model.objects[size_t(col)]->instances.empty());
        CHECK(model.objects[size_t(col)]->instances.front()->get_offset().x() == Approx(col * stringing_grid_column_pitch));
    }
}

TEST_CASE("Stringing grid raised labels are optional and default off", "[Calib][TempRetract]")
{
    Calib_Params params = grid_params();
    params.retract_lengths = {0.2, 0.4};
    params.band_count      = 2;

    CHECK_FALSE(params.print_labels);
    {
        Model model;
        make_stringing_grid(model, params);
        CHECK(model.objects.size() == 2);
        for (const ModelObject *obj : model.objects)
            CHECK(obj->name != stringing_grid_label_name);
        CHECK_FALSE(has_label_vertices(make_stringing_grid_column_mesh(params, 0)));
    }

    params.print_labels = true;
    {
        Calib_Params plain_params = params;
        plain_params.print_labels = false;
        const TriangleMesh labelled = make_stringing_grid_column_mesh(params, 0);
        const TriangleMesh plain    = make_stringing_grid_column_mesh(plain_params, 0);
        CHECK(has_label_vertices(labelled));
        CHECK(labelled.its.vertices.size() > plain.its.vertices.size());

        Model model;
        make_stringing_grid(model, params);
        REQUIRE(model.objects.size() == 3);
        CHECK(model.objects.back()->name == stringing_grid_label_name);
        CHECK(model.objects.back()->instances.front()->get_offset().x() == Approx(-stringing_grid_column_pitch));
    }
}

TEST_CASE("Stringing grid band labels stand on the label tower's front face inside their band", "[Calib][TempRetract]")
{
    // Owner hand test: the digits hung off the back of the tower as horizontal slabs.
    Calib_Params params = grid_params();
    params.print_labels = true;
    const int    bands  = stringing_grid_band_count(params);
    const double band_h = params.band_height;
    const double eps    = 1e-4;
    REQUIRE(bands >= 2);
    for (int band = 0; band < bands; ++band) {
        CAPTURE(band);
        const TriangleMesh label = make_stringing_grid_band_label_mesh(params, band);
        REQUIRE_FALSE(label.empty());
        const BoundingBoxf3 bb = label.bounding_box();
        // Front face is y = 0: the label sticks out by the emboss height and reaches into the tower.
        CHECK(bb.min.y() == Approx(-stringing_grid_label_height).margin(eps));
        CHECK(bb.max.y() >= -eps);
        CHECK(bb.max.y() <= stringing_grid_label_embed + eps);
        // Inside the tower's width, and inside its band (not across a band boundary).
        CHECK(bb.min.x() >= -eps);
        CHECK(bb.max.x() <= stringing_grid_label_tower_x + eps);
        const double band_lo = stringing_grid_base_height + band * band_h;
        CHECK(bb.min.z() >= band_lo - eps);
        CHECK(bb.max.z() <= band_lo + band_h + eps);
        // Upright: as tall as a digit along Z, as thick as the emboss along Y.
        CHECK(bb.size().z() == Approx(stringing_grid_label_glyph_height).margin(eps));
    }
    // The tower with labels: nothing behind or beside the tower body, labels only in front of it.
    const BoundingBoxf3 tower = make_stringing_grid_label_tower_mesh(params).bounding_box();
    CHECK(tower.max.y() == Approx(stringing_grid_label_tower_y).margin(eps));
    CHECK(tower.min.y() == Approx(-stringing_grid_label_height).margin(eps));
    CHECK(tower.min.x() == Approx(0.).margin(eps));
    CHECK(tower.max.x() == Approx(stringing_grid_label_tower_x).margin(eps));
    // The widest temperature label fits the tower with room to spare.
    CHECK(3 * stringing_grid_label_glyph_width + 2 * 0.4 < stringing_grid_label_tower_x);
}

TEST_CASE("Stringing grid base labels sit between the pillars, clear of both footprints", "[Calib][TempRetract]")
{
    // Owner hand test: the base labels overlapped the front pillar and sliced to stray fragments.
    Calib_Params params = grid_params();
    params.print_labels    = true;
    params.retract_lengths = {0.2, 1.6, 9.8, 10.};
    const double eps    = 1e-4;
    const double margin = 1.0;
    CHECK(stringing_grid_label_stroke >= 0.9); // about two 0.45 mm lines
    CHECK(stringing_grid_label_height >= 0.6 - eps); // three layers at 0.2 mm
    CHECK(stringing_grid_retract_label(0.2) == "0.2");
    CHECK(stringing_grid_retract_label(9.8) == "9.8");
    CHECK(stringing_grid_retract_label(10.) == "10");
    for (int col = 0; col < int(params.retract_lengths.size()); ++col) {
        CAPTURE(col);
        const TriangleMesh label = make_stringing_grid_column_label_mesh(params, col);
        REQUIRE_FALSE(label.empty());
        const BoundingBoxf3 bb = label.bounding_box();
        // On the base top: reaches into the plate and rises the emboss height above it.
        CHECK(bb.min.z() == Approx(stringing_grid_base_height - stringing_grid_label_embed).margin(eps));
        CHECK(bb.max.z() == Approx(stringing_grid_base_height + stringing_grid_label_height).margin(eps));
        // Inside the plate.
        CHECK(bb.min.x() >= -eps);
        CHECK(bb.max.x() <= stringing_grid_base_x + eps);
        // Clear of both pillars by at least `margin`.
        for (int p = 0; p < 2; ++p) {
            const BoundingBoxf fp = pillar_footprint(p);
            const bool clear = bb.max.y() + margin <= fp.min.y() || bb.min.y() - margin >= fp.max.y();
            CHECK(clear);
            // ...and of the fillet foot around it (default radius, the largest that fits).
            const double r          = stringing_grid_fillet_radius(params);
            const bool   clear_foot = bb.max.y() + margin <= fp.min.y() - r || bb.min.y() - margin >= fp.max.y() + r;
            CHECK(r > 0.);
            CHECK(clear_foot);
        }
    }
}

TEST_CASE("Stringing grid pillars get a watertight fillet foot on the base plate", "[Calib][TempRetract]")
{
    // Owner (real print): the towers snapped where they meet the plate.
    const double eps = 1e-4;
    Calib_Params params = grid_params();
    CHECK(params.fillet_base);                                          // default on
    CHECK(stringing_grid_max_fillet_radius() == Approx(3.).margin(eps)); // 3 mm to the plate's edges
    CHECK(stringing_grid_fillet_radius(params) == Approx(3.).margin(eps));
    params.fillet_radius = 5.;
    CHECK(stringing_grid_fillet_radius(params) == Approx(3.).margin(eps)); // clamped: the foot stays on the plate
    params.fillet_radius = 1.5;
    CHECK(stringing_grid_fillet_radius(params) == Approx(1.5).margin(eps));
    params.fillet_base = false;
    CHECK(stringing_grid_fillet_radius(params) == 0.);

    const double       r      = 3.;
    const double       cx     = 0.5 * stringing_grid_base_x;
    const double       cy     = 0.5 * (stringing_grid_base_y - stringing_grid_pillar_gap);
    TriangleMesh       fillet = make_stringing_grid_pillar_fillet_mesh(cx, cy, r); // volume() is not const
    REQUIRE_FALSE(fillet.empty());
    // Watertight, outward facing.
    CHECK(its_num_open_edges(fillet.its) == 0);
    CHECK(fillet.volume() > 0.);
    // From inside the plate up to radius above it; pillar plus radius wide at the plate, pillar wide at the top.
    const BoundingBoxf3 bb = fillet.bounding_box();
    CHECK(bb.min.z() == Approx(stringing_grid_base_height - stringing_grid_label_embed).margin(eps));
    CHECK(bb.max.z() == Approx(stringing_grid_base_height + r).margin(eps));
    CHECK(bb.size().x() > stringing_grid_pillar_xy + 2. * r - 0.2);
    CHECK(bb.min.x() >= -eps);
    CHECK(bb.max.x() <= stringing_grid_base_x + eps);
    CHECK(bb.min.y() >= -eps);
    // Concave: half way up, the foot is much narrower than at the plate but still wider than the pillar.
    double half_way_max_x = 0.;
    for (const auto &v : fillet.its.vertices)
        if (std::abs(v.z() - (stringing_grid_base_height + 0.5 * r)) < 1e-3)
            half_way_max_x = std::max(half_way_max_x, double(v.x()) - cx);
    CHECK(half_way_max_x > 0.5 * stringing_grid_pillar_xy);
    CHECK(half_way_max_x < 0.5 * stringing_grid_pillar_xy + 0.5 * r);
    CHECK(make_stringing_grid_pillar_fillet_mesh(cx, cy, 0.).empty());

    // The column mesh carries both feet only when the option is on, and stays on its plate.
    Calib_Params on = grid_params(), off = grid_params();
    off.fillet_base = false;
    const TriangleMesh col_on  = make_stringing_grid_column_mesh(on, 0);
    const TriangleMesh col_off = make_stringing_grid_column_mesh(off, 0);
    CHECK(col_on.its.indices.size() == col_off.its.indices.size() + 2 * fillet.its.indices.size());
    CHECK(col_on.bounding_box().min.x() == Approx(col_off.bounding_box().min.x()).margin(eps));
    CHECK(col_on.bounding_box().max.x() == Approx(col_off.bounding_box().max.x()).margin(eps));
    CHECK(col_on.bounding_box().min.y() == Approx(col_off.bounding_box().min.y()).margin(eps));
    CHECK(col_on.bounding_box().max.y() == Approx(col_off.bounding_box().max.y()).margin(eps));
}

TEST_CASE("Stringing grid column names parse strictly", "[Calib][TempRetract]")
{
    // Review F5: digits only, to the end of the name.
    CHECK(stringing_grid_column_from_name("SG_col_00") == 0);
    CHECK(stringing_grid_column_from_name("SG_col_7") == 7);
    CHECK(stringing_grid_column_from_name("SG_col_16") == 16);
    CHECK(stringing_grid_column_from_name("SG_col_3abc") == -1);
    CHECK(stringing_grid_column_from_name("SG_col_") == -1);
    CHECK(stringing_grid_column_from_name("SG_col_-1") == -1);
    CHECK(stringing_grid_column_from_name("SG_col_+2") == -1);
    CHECK(stringing_grid_column_from_name("SG_col_ 3") == -1);
    CHECK(stringing_grid_column_from_name("SG_col_3 ") == -1);
    CHECK(stringing_grid_column_from_name("xSG_col_3") == -1);
}

TEST_CASE("Stringing grid band Z is relative to the first printed layer", "[Calib][TempRetract]")
{
    // F11: raft and z_offset shift absolute print_z. Band 0 still starts at the object's
    // first-layer height (1 mm base), measured from the first printed layer bottom.
    const Calib_Params params = grid_params();
    CHECK(temp_retract_relative_z(0.4, 0.) == Approx(0.4));
    CHECK(temp_retract_relative_z(1.9, 1.5) == Approx(0.4));
    CHECK(temp_retract_relative_z(0.8, 0.4) == Approx(0.4));

    const double raft_bottom = 1.5;
    CHECK(temp_retract_band_index(params, temp_retract_relative_z(raft_bottom + 0.3, raft_bottom)) == 0);
    CHECK(temp_retract_band_index(params, temp_retract_relative_z(raft_bottom + 9.0, raft_bottom)) == 1);
    CHECK(temp_for_z(params, temp_retract_relative_z(raft_bottom + 9.0, raft_bottom)) == Approx(225.));

    const double z_off_bottom = 0.4;
    CHECK(temp_retract_band_index(params, temp_retract_relative_z(z_off_bottom + 0.3, z_off_bottom)) == 0);
    CHECK(temp_retract_band_index(params, temp_retract_relative_z(z_off_bottom + 9.0, z_off_bottom)) == 1);
}

TEST_CASE("Stringing grid dialog defaults validate and 18 columns do not fit", "[Calib][TempRetract]")
{
    Calib_Params params = grid_params();
    CHECK(stringing_grid_column_count(params) == 8);
    CHECK(stringing_grid_params_valid(params, 270.));
    CHECK(calib_temp_retract_grid_mode_name == std::string("temp_retract_grid_calib_mode"));

    params.retract_end  = 3.6;
    params.retract_step = 0.2;
    CHECK(stringing_grid_column_count(params) == 18);
    std::string err;
    CHECK_FALSE(stringing_grid_params_valid(params, 270., &err));
    CHECK(err.find("max") != std::string::npos);
}

TEST_CASE("Stringing grid dialog fillet option: default on at the largest radius, radius checked only when on", "[Calib][TempRetract]")
{
    Calib_Params defaults;
    stringing_grid_default_params(defaults, 220., 190., 240., 5.);
    CHECK(defaults.fillet_base);
    CHECK(defaults.fillet_radius == Approx(stringing_grid_max_fillet_radius()));
    CHECK(stringing_grid_params_valid(defaults, 270.));

    Calib_Params p = grid_params();
    for (double r : {0.5, 1.5, 3.0}) {
        CAPTURE(r);
        p.fillet_radius = r;
        CHECK(stringing_grid_params_valid(p, 270.));
    }
    for (double r : {0., 0.4, 3.5, 5.}) {
        CAPTURE(r);
        p.fillet_radius = r;
        std::string err;
        CHECK_FALSE(stringing_grid_params_valid(p, 270., &err));
        CHECK(err.find("Fillet") != std::string::npos);
    }
    p.fillet_base   = false; // the radius field is ignored when the fillet is off
    p.fillet_radius = 99.;
    CHECK(stringing_grid_params_valid(p, 270.));
}

TEST_CASE("Stringing grid slicer config disables raft and the prime tower", "[Calib][TempRetract]")
{
    DynamicPrintConfig print    = DynamicPrintConfig::full_print_config();
    DynamicPrintConfig filament = print;
    DynamicPrintConfig printer  = print;
    apply_stringing_grid_slicer_config(print, filament, printer, 0);
    CHECK(print.opt_int("raft_layers") == 0);
    CHECK_FALSE(print.opt_bool("enable_prime_tower"));
    CHECK(print.opt_enum<PrintSequence>("print_sequence") == PrintSequence::ByLayer);
    CHECK_FALSE(printer.opt_bool("use_firmware_retraction"));
}

TEST_CASE("Stringing grid band index is stable at the layer middle", "[Calib][TempRetract]")
{
    // Review F4/F6: the G-code asks for the band at the middle of a layer and the labels at the middle of
    // a band, so a layer top at 8.9999 or 9.0 (band boundary 9.0) maps the same way.
    Calib_Params p;
    p.mode        = CalibMode::Calib_Temp_Retract_Grid;
    p.start       = 230.;
    p.end         = 225.;
    p.step        = 5.;
    p.band_height = 8.;
    p.band_count  = 2;
    CHECK(Calib_Params().mode == CalibMode::Calib_None); // F8
    const double h = 0.2;
    CHECK(temp_retract_band_index(p, 0.5 * (8.9999 + 8.9999 - h)) == 0);
    CHECK(temp_retract_band_index(p, 0.5 * (9.0 + 9.0 - h)) == 0);
    CHECK(temp_retract_band_index(p, 0.5 * (9.2 + 9.0)) == 1);
    CHECK(temp_for_z(p, stringing_grid_base_height + 0.5 * p.band_height) == Approx(230.));
    CHECK(temp_for_z(p, stringing_grid_base_height + 1.5 * p.band_height) == Approx(225.));
}

TEST_CASE("Stringing grid defaults build outward from the other-layers temperature", "[Calib][TempRetract]")
{
    // Lance 2026-11-01: center +5, -5, +10, -10, ... within the filament range, at most 10 bands.
    struct Case { double center, low, high, start, end; int bands; };
    const Case cases[] = {
        {220., 190., 240., 240., 195., 10}, // 220,225,215,...,240,200 then 195 (245 is out of range)
        {220., 210., 230., 230., 210., 5},  // both sides reach the range limits
        {235., 190., 240., 240., 195., 10}, // high side stops at 240, low side fills
        {215., 190., 240., 240., 195., 10}, // 240/190 PLA profile, nozzle 215
    };
    for (const Case &c : cases) {
        CAPTURE(c.center, c.low, c.high);
        Calib_Params p;
        stringing_grid_default_params(p, c.center, c.low, c.high, 5.);
        CHECK(p.start == Approx(c.start));
        CHECK(p.end == Approx(c.end));
        CHECK(p.step == Approx(5.));
        CHECK(stringing_grid_band_count(p) == c.bands);
        CHECK(std::fmod(p.start - p.end, p.step) == Approx(0.).margin(1e-9));
        CHECK(p.mode == CalibMode::Calib_Temp_Retract_Grid);
        CHECK_FALSE(p.print_labels);
        CHECK(p.wait_for_temperature);
        std::string err;
        CHECK(stringing_grid_params_valid(p, 270., &err));
        CHECK(err.empty());
    }
}

TEST_CASE("Stringing grid defaults never go below the filament minimum", "[Calib][TempRetract]")
{
    // F17 (Lance): bands stay in [range_low, min(range_high, printer max, 350)]. Fewer than 2 bands gives
    // one band (start = end) and the range-note flag; the validator blocks OK until a range is set.
    auto check_single = [](double center, double low, double high, double printer_max, double temp) {
        CAPTURE(center, low, high, printer_max);
        Calib_Params p;
        CHECK(stringing_grid_default_params(p, center, low, high, 5., printer_max));
        CHECK(p.start == Approx(temp));
        CHECK(p.end == Approx(temp));
        CHECK(stringing_grid_band_count(p) == 1);
        std::string err;
        CHECK_FALSE(stringing_grid_params_valid(p, 270., &err));
        CHECK_FALSE(err.empty());
    };
    SECTION("single-temperature PPS profile 300/300/300 opens on 300 with the note")
    {
        check_single(300., 300., 300., 0., 300.);
    }
    SECTION("range narrower than one step, 222 in 220-224, opens on 222 with the note")
    {
        check_single(222., 220., 224., 0., 222.);
    }
    SECTION("PEEK 420 in 380-460: the 350 cap is below the minimum, one band at the cap")
    {
        check_single(420., 380., 460., 0., 350.);
    }
    SECTION("PEEK 420 in 380-460 with a 300 C printer max: one band at 300")
    {
        check_single(420., 380., 460., 300., 300.);
    }
    SECTION("range partly above the limit stays inside it, 340 in 300-380")
    {
        Calib_Params p;
        CHECK_FALSE(stringing_grid_default_params(p, 340., 300., 380., 5.));
        CHECK(p.start == Approx(350.));
        CHECK(p.end == Approx(305.));
        CHECK(stringing_grid_params_valid(p, 270.));
    }
    SECTION("center at the minimum only builds upward, 190 in 190-240")
    {
        Calib_Params p;
        CHECK_FALSE(stringing_grid_default_params(p, 190., 190., 240., 5.));
        CHECK(p.start == Approx(235.));
        CHECK(p.end == Approx(190.));
        CHECK(stringing_grid_params_valid(p, 270.));
    }
}

TEST_CASE("Stringing grid defaults are capped at the printer's max nozzle temperature", "[Calib][TempRetract]")
{
    // F14 (Lance): upper = min(filament max, printer max, 350).
    SECTION("printer max at or above the filament max changes nothing")
    {
        for (double printer_max : {0., 240., 300.}) {
            CAPTURE(printer_max);
            Calib_Params p;
            stringing_grid_default_params(p, 220., 190., 240., 5., printer_max);
            CHECK(p.start == Approx(240.));
            CHECK(p.end == Approx(195.));
            CHECK(stringing_grid_params_valid(p, 270.));
        }
    }
    SECTION("printer max 230 caps 220 in 190-240 at 230")
    {
        Calib_Params p;
        stringing_grid_default_params(p, 220., 190., 240., 5., 230.);
        CHECK(p.start == Approx(230.));
        CHECK(p.end == Approx(190.));
        CHECK(stringing_grid_band_count(p) == 9);
        CHECK(stringing_grid_params_valid(p, 270.));
    }
    SECTION("printer max below the center clips the center")
    {
        Calib_Params p;
        stringing_grid_default_params(p, 220., 190., 240., 5., 210.);
        CHECK(p.start == Approx(210.));
        CHECK(p.end == Approx(190.));
        CHECK(stringing_grid_params_valid(p, 270.));
    }
}

TEST_CASE("Stringing grid defaults fall back to 230/205 on invalid filament temperatures", "[Calib][TempRetract]")
{
    struct Case { double center, low, high; };
    const Case cases[] = {
        {0., 190., 240.},   // missing nozzle temperature
        {220., 0., 0.},     // missing range
        {220., 240., 190.}, // low > high
        {250., 190., 240.}, // center above the range
        {180., 190., 240.}, // center below the range
    };
    for (const Case &c : cases) {
        CAPTURE(c.center, c.low, c.high);
        Calib_Params p;
        CHECK_FALSE(stringing_grid_default_params(p, c.center, c.low, c.high, 5.));
        CHECK(p.start == Approx(230.));
        CHECK(p.end == Approx(205.));
        CHECK(stringing_grid_params_valid(p, 270.));
    }
    // The raw 240/190 range is still over the cap when typed in by hand.
    Calib_Params ranged;
    stringing_grid_default_params(ranged, 220., 190., 240., 5.);
    ranged.start = 240.;
    ranged.end   = 190.;
    CHECK_FALSE(stringing_grid_params_valid(ranged, 270.));
}

TEST_CASE("Stringing grid defaults read the filament preset's temperatures", "[Calib][TempRetract]")
{
    // Owner hand test: PETG in slot 1 opened with PLA defaults. The dialog now passes slot 1's preset
    // config; the defaults must follow that config's nozzle_temperature and range.
    auto filament = [](int center, int low, int high) {
        DynamicPrintConfig cfg;
        cfg.set_key_value("nozzle_temperature", new ConfigOptionInts{center});
        cfg.set_key_value("nozzle_temperature_range_low", new ConfigOptionInts{low});
        cfg.set_key_value("nozzle_temperature_range_high", new ConfigOptionInts{high});
        return cfg;
    };
    SECTION("PETG 245 in 230-260")
    {
        Calib_Params from_cfg, direct;
        stringing_grid_default_params_from_filament(from_cfg, filament(245, 230, 260));
        stringing_grid_default_params(direct, 245., 230., 260.);
        CHECK(from_cfg.start == Approx(direct.start));
        CHECK(from_cfg.end == Approx(direct.end));
        CHECK(from_cfg.start >= 245.);
        CHECK(from_cfg.end <= 245.);
        CHECK(from_cfg.start <= 260.);
        CHECK(from_cfg.end >= 230.);
        CHECK(stringing_grid_params_valid(from_cfg, 270.));
    }
    SECTION("PLA 220 in 190-240 gives different bands from PETG")
    {
        Calib_Params pla, petg;
        stringing_grid_default_params_from_filament(pla, filament(220, 190, 240));
        stringing_grid_default_params_from_filament(petg, filament(245, 230, 260));
        CHECK(pla.start < petg.start);
        CHECK(pla.end < petg.end);
        CHECK(pla.start <= 240.);
        CHECK(pla.end >= 190.);
    }
    SECTION("only the first value of a multi-entry option is read")
    {
        DynamicPrintConfig cfg = filament(245, 230, 260);
        cfg.set_key_value("nozzle_temperature", new ConfigOptionInts{245, 210});
        Calib_Params p;
        stringing_grid_default_params_from_filament(p, cfg);
        CHECK(p.start >= 245.);
    }
    SECTION("a preset without temperatures falls back to 230/205")
    {
        Calib_Params p;
        CHECK_FALSE(stringing_grid_default_params_from_filament(p, DynamicPrintConfig()));
        CHECK(p.start == Approx(230.));
        CHECK(p.end == Approx(205.));
    }
}

TEST_CASE("Stringing grid rejects a temperature range that is not a whole number of steps", "[Calib][TempRetract]")
{
    // F5: temp_for_z must never land between steps.
    Calib_Params p = grid_params();
    p.end          = 207.;
    std::string err;
    CHECK_FALSE(stringing_grid_params_valid(p, 270., &err));
    CHECK(err.find("multiple") != std::string::npos);
    p.end = 205.;
    CHECK(stringing_grid_params_valid(p, 270.));
    for (int b = 0; b < stringing_grid_band_count(p); ++b) {
        const double t = temp_for_z(p, stringing_grid_base_height + (b + 0.5) * p.band_height);
        CHECK(std::fmod(p.start - t, p.step) == Approx(0.).margin(1e-9));
    }
}

TEST_CASE("Stringing grid slicer config keeps the user's z-hop and retraction setup by default", "[Calib][TempRetract]")
{
    // Owner (after a real print): keep my z-hop by default; only the option sets it to 0. Wipe, retract on
    // layer change, minimum travel, restart extra and resonance avoidance are never touched.
    DynamicPrintConfig base = DynamicPrintConfig::full_print_config();
    base.set_deserialize_strict({{"z_hop", "0.4"},
                                 {"wipe", "1"},
                                 {"retract_when_changing_layer", "0"},
                                 {"retraction_minimum_travel", "3"},
                                 {"retract_restart_extra", "0.1"},
                                 {"filament_z_hop", "0.6"},
                                 {"filament_wipe", "1"},
                                 {"filament_retract_when_changing_layer", "0"},
                                 {"filament_retraction_minimum_travel", "5"},
                                 {"filament_retract_restart_extra", "0.2"}});
    const std::string keys[] = {"wipe", "retract_when_changing_layer", "retraction_minimum_travel", "retract_restart_extra",
                                "resonance_avoidance", "z_hop_types", "retract_lift_above", "retract_lift_below",
                                "filament_wipe", "filament_retract_when_changing_layer", "filament_retraction_minimum_travel",
                                "filament_retract_restart_extra"};
    auto untouched = [&](const DynamicPrintConfig &after) {
        for (const std::string &key : keys) {
            CAPTURE(key);
            const ConfigOption *a = after.option(key);
            const ConfigOption *b = base.option(key);
            REQUIRE(a != nullptr);
            REQUIRE(b != nullptr);
            CHECK(a->serialize() == b->serialize());
        }
    };
    SECTION("default: z-hop kept")
    {
        DynamicPrintConfig print = base, filament = base, printer = base;
        apply_stringing_grid_slicer_config(print, filament, printer, 0);
        CHECK(printer.option<ConfigOptionFloats>("z_hop")->get_at(0) == Approx(0.4));
        CHECK(filament.option<ConfigOptionFloatsNullable>("filament_z_hop")->get_at(0) == Approx(0.6));
        untouched(printer);
        untouched(filament);
        // What the test does need.
        CHECK(print.opt_enum<PrintSequence>("print_sequence") == PrintSequence::ByLayer);
        CHECK_FALSE(printer.opt_bool("use_firmware_retraction"));
    }
    SECTION("Disable z-hop for this test: printer and filament z-hop 0, nothing else")
    {
        DynamicPrintConfig print = base, filament = base, printer = base;
        apply_stringing_grid_slicer_config(print, filament, printer, 0, true);
        CHECK(printer.option<ConfigOptionFloats>("z_hop")->get_at(0) == Approx(0.));
        CHECK(filament.option<ConfigOptionFloatsNullable>("filament_z_hop")->get_at(0) == Approx(0.));
        untouched(printer);
        untouched(filament);
    }
    SECTION("the dialog defaults keep z-hop")
    {
        Calib_Params p;
        stringing_grid_default_params(p, 220., 190., 240., 5.);
        CHECK_FALSE(p.disable_z_hop);
    }
}

TEST_CASE("Stringing grid slicer config disables a plain (non-nullable) filament z-hop", "[Calib][TempRetract]")
{
    // F12: filament_z_hop stored as the plain vector class is set too, on every entry.
    DynamicPrintConfig print   = DynamicPrintConfig::full_print_config();
    DynamicPrintConfig printer = print;
    DynamicPrintConfig filament;
    filament.set_key_value("filament_z_hop", new ConfigOptionFloats({0.6, 0.4}));
    filament.set_key_value("filament_wipe", new ConfigOptionBools({true, true}));
    REQUIRE_FALSE(filament.optptr("filament_z_hop")->nullable());
    apply_stringing_grid_slicer_config(print, filament, printer, 1, true);
    const auto *zh = filament.option<ConfigOptionFloats>("filament_z_hop");
    const auto *wp = filament.option<ConfigOptionBools>("filament_wipe");
    REQUIRE(zh != nullptr);
    REQUIRE(wp != nullptr);
    for (size_t i = 0; i < 2; ++i) {
        CHECK(zh->get_at(i) == Approx(0.));
        CHECK(wp->get_at(i)); // wipe is the user's
    }
}

// ---- Ironing flow calibration (OrcaSlicer #17026) ----


TEST_CASE("Ironing flow marks use the smallest step that keeps them 10 mm apart", "[Calib]")
{
    // min flow, max flow, band length, expected step (0 when even 20% marks are closer than 10 mm)
    const std::vector<std::tuple<double, double, double, double>> cases = {
        {10., 60., 100., 5.},
        {0., 10., 100., 1.},
        {0., 100., 100., 10.},
        {0., 100., 50., 20.},
        {0., 100., 40., 0.},
    };
    for (const auto &[min_flow, max_flow, length, step] : cases) {
        CAPTURE(min_flow, max_flow, length);
        CHECK(ironing_flow_calib_mark_step(min_flow, max_flow, length) == Approx(step));
    }
}

TEST_CASE("Ironing flow test mesh is a closed plate with two bands and side strips", "[Calib]")
{
    // The text needs the font in resources/fonts.
    const std::string previous = resources_dir();
    set_resources_dir((boost::filesystem::path(TEST_DATA_DIR) / ".." / ".." / "resources").string());

    const double length = 100.;
    const double top_z  = 0.68;
    const indexed_triangle_set its = ironing_flow_calib_mesh(10., 60., length, "Generic PLA", 0.4, 0.32, 0.56, top_z);
    set_resources_dir(previous);

    const BoundingBoxf3 bb = bounding_box(its);
    // The band plus 5 mm at each end.
    CHECK(bb.size().x() == Approx(length + 10.).margin(1e-3));
    CHECK(bb.min.z() == Approx(0.).margin(1e-6));
    CHECK(bb.max.z() == Approx(top_z).margin(1e-6));
    // The marks and the name lie in front of the band.
    CHECK(bb.min.y() < -10.);
    // Two 15 mm bands plus a 4 mm valley sit behind y = 0.
    CHECK(bb.max.y() == Approx(34.).margin(1e-3));
    CHECK(its_num_open_edges(its) == 0);
}

namespace {

DynamicPrintConfig klipper_pattern_config(double acceleration, int machine_limit, bool relative_e = true)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        {"gcode_flavor", "klipper"},
        {"default_acceleration", 0},
        {"inner_wall_acceleration", 0},
        {"outer_wall_acceleration", acceleration},
        {"emit_machine_limits_to_gcode", false},
        {"accel_to_decel_enable", false},
        {"use_relative_e_distances", relative_e},
        {"machine_max_acceleration_x", machine_limit},
        {"machine_max_acceleration_y", machine_limit},
        {"machine_max_acceleration_extruding", machine_limit},
        {"layer_height", 0.2},
        {"initial_layer_print_height", 0.2},
    });
    return config;
}

Calib_Params pa_pattern_params()
{
    Calib_Params params;
    params.mode  = CalibMode::Calib_PA_Pattern;
    params.start = 0.0;
    params.end   = 0.02;
    params.step  = 0.01;
    return params;
}

Model pattern_handle_model()
{
    Model model;
    model.add_object("pattern", "", make_cube(20, 20, 20))->add_instance();
    return model;
}

int accel_from_limit_line(const std::string &line)
{
    const std::string key = "ACCEL=";
    const auto        pos = line.find(key);
    if (pos == std::string::npos)
        return -1;
    return std::stoi(line.substr(pos + key.size()));
}

void check_pattern_acceleration(const std::string &layer, int expected)
{
    const std::string command = "SET_VELOCITY_LIMIT ACCEL=";
    const auto        last    = layer.rfind(command);
    if (expected == 0) {
        CHECK(last == std::string::npos);
        CHECK(layer.find("M204 ") == std::string::npos);
    } else {
        REQUIRE(last != std::string::npos);
        CHECK(std::stoi(layer.substr(last + command.size())) == expected);
    }
}

std::string gcode_command(std::string line)
{
    if (!line.empty() && line.back() == '\r')
        line.pop_back();
    const auto comment = line.find(';');
    if (comment != std::string::npos)
        line.resize(comment);
    return line;
}

// Pattern walls are XY extrusion moves. The "Print pattern wall" comment is written only when
// GCodeWriter::full_gcode_comment is on, which generate_custom_gcodes() does not set from gcode_comments.
bool is_xy_extrusion_move(const std::string &line)
{
    const std::string code = gcode_command(line);
    if (code.rfind("G1 ", 0) != 0 && code.rfind("G0 ", 0) != 0)
        return false;
    bool               has_xy = false;
    bool               has_e  = false;
    std::istringstream words(code);
    std::string        word;
    words >> word;
    while (words >> word) {
        if (word.empty())
            continue;
        if (word[0] == 'X' || word[0] == 'Y')
            has_xy = true;
        else if (word[0] == 'E')
            has_e = true;
    }
    return has_xy && has_e;
}

// Firmware-effective acceleration on pattern-wall extrusions, split by pattern start marker.
// On layers after the first, walls are the XY extrusions after the last SET_VELOCITY_LIMIT in the
// block: that command restores the pattern acceleration after the trick line.
std::vector<std::vector<int>> pattern_wall_accels(const std::string &layer)
{
    struct PatternScan
    {
        int                              last_accel_line = -1;
        std::vector<std::pair<int, int>> extrusions;
    };

    std::vector<PatternScan> scans(1);
    int                      current = 0;
    int                      line_no = 0;
    std::istringstream       in(layer);
    std::string              line;
    while (std::getline(in, line)) {
        ++line_no;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.find("; start pressure advance pattern for layer") != std::string::npos &&
            (scans.back().last_accel_line >= 0 || !scans.back().extrusions.empty()))
            scans.emplace_back();
        if (line.find("SET_VELOCITY_LIMIT ACCEL=") != std::string::npos) {
            current                      = accel_from_limit_line(line);
            scans.back().last_accel_line = line_no;
        }
        if (is_xy_extrusion_move(line))
            scans.back().extrusions.emplace_back(line_no, current);
    }

    std::vector<std::vector<int>> out;
    for (const PatternScan &scan : scans) {
        std::vector<int> walls;
        for (const auto &extrusion : scan.extrusions) {
            if (scan.last_accel_line < 0 || extrusion.first > scan.last_accel_line)
                walls.push_back(extrusion.second);
        }
        out.push_back(std::move(walls));
    }
    if (out.size() > 1 && out.back().empty())
        out.pop_back();
    return out;
}

CustomGCode::Info merge_pattern_layers(const CustomGCode::Info &first, const CustomGCode::Info &second)
{
    CustomGCode::Info merged = first;
    REQUIRE(merged.gcodes.size() == second.gcodes.size());
    for (size_t i = 0; i < merged.gcodes.size(); ++i)
        merged.gcodes[i].extra += second.gcodes[i].extra;
    return merged;
}

} // namespace

TEST_CASE("The PA pattern respects the requested Klipper acceleration", "[Calib][Regression]")
{
    // The writer takes whole mm/s², so 0.5 also leaves acceleration to the firmware.
    const double acceleration = GENERATE(0., 0.5, 1500.);
    CAPTURE(acceleration);
    const auto         config = klipper_pattern_config(acceleration, 3000);
    const Model        model  = pattern_handle_model();
    const ModelObject &object = *model.objects.front();
    const Vec3d        origin(0., 0., 0.);
    const Calib_Params params = pa_pattern_params();
    CalibPressureAdvancePattern pattern(params, config, false, object, origin);
    const auto info = pattern.generate_custom_gcodes(config, false, object, origin);

    REQUIRE(info.gcodes.size() > 1);
    for (size_t i = 0; i < info.gcodes.size(); ++i) {
        CAPTURE(i);
        const std::string &layer = info.gcodes[i].extra;
        REQUIRE(layer.find("SET_PRESSURE_ADVANCE ") != std::string::npos);
        if (i > 0 || acceleration < 1.)
            check_pattern_acceleration(layer, int(acceleration));
        if (i > 0 || acceleration < 1.) {
            const auto walls = pattern_wall_accels(layer);
            REQUIRE(walls.size() == 1);
            REQUIRE_FALSE(walls.front().empty());
            for (const int wall_accel : walls.front())
                CHECK(wall_accel == int(acceleration));
        }
    }
}

TEST_CASE("Regenerating a PA pattern reissues the machine-limited acceleration", "[Calib][Regression]")
{
    // The temporary 1499 and requested 1500 both clamp to the same value.
    constexpr int                limit    = 1000;
    constexpr std::array<int, 4> requests = {1500, 0, 1500, 1500};

    auto               config = klipper_pattern_config(requests[0], limit);
    const Model        model  = pattern_handle_model();
    const ModelObject &object = *model.objects.front();
    const Vec3d        origin(0., 0., 0.);
    const Calib_Params params = pa_pattern_params();
    CalibPressureAdvancePattern pattern(params, config, false, object, origin);

    for (size_t i = 0; i < requests.size(); ++i) {
        CAPTURE(i, requests[i]);
        config.opt_float("outer_wall_acceleration", 0) = requests[i];
        const auto info = pattern.generate_custom_gcodes(config, false, object, origin);
        REQUIRE(info.gcodes.size() > 1);
        for (size_t layer = 1; layer < info.gcodes.size(); ++layer) {
            CAPTURE(layer);
            check_pattern_acceleration(info.gcodes[layer].extra, std::min(requests[i], limit));
        }
    }
}

TEST_CASE("Two Klipper PA patterns keep their accelerations in both orders", "[Calib][Regression]")
{
    const bool relative_e     = GENERATE(false, true);
    const bool reverse_order  = GENERATE(false, true);
    CAPTURE(relative_e, reverse_order);

    constexpr int limit = 5000;
    auto          config = klipper_pattern_config(2000, limit, relative_e);

    Model model;
    model.add_object("pattern_a", "", make_cube(20, 20, 20))->add_instance();
    model.add_object("pattern_b", "", make_cube(20, 20, 20))->add_instance();
    model.objects[0]->instances.front()->set_offset(Vec3d(0., 0., 0.));
    model.objects[1]->instances.front()->set_offset(Vec3d(80., 0., 0.));
    model.objects[0]->config.set_key_value("outer_wall_acceleration", new ConfigOptionFloats{2000.});
    model.objects[1]->config.set_key_value("outer_wall_acceleration", new ConfigOptionFloats{8000.});

    const int first_idx  = reverse_order ? 1 : 0;
    const int second_idx = reverse_order ? 0 : 1;
    const int first_acc  = reverse_order ? 5000 : 2000;
    const int second_acc = reverse_order ? 2000 : 5000;

    const Vec3d        origin(0., 0., 0.);
    const Calib_Params params = pa_pattern_params();
    CalibPressureAdvancePattern pattern(params, config, false, *model.objects.front(), origin);
    const auto first  = pattern.generate_custom_gcodes(config, false, *model.objects[first_idx], origin);
    const auto second = pattern.generate_custom_gcodes(config, false, *model.objects[second_idx], origin);
    const auto merged = merge_pattern_layers(first, second);

    REQUIRE(merged.gcodes.size() > 1);
    for (size_t layer = 1; layer < merged.gcodes.size(); ++layer) {
        CAPTURE(layer);
        const auto walls = pattern_wall_accels(merged.gcodes[layer].extra);
        REQUIRE(walls.size() == 2);
        REQUIRE_FALSE(walls[0].empty());
        REQUIRE_FALSE(walls[1].empty());
        for (const int wall_accel : walls[0])
            CHECK(wall_accel == first_acc);
        for (const int wall_accel : walls[1])
            CHECK(wall_accel == second_acc);
    }
}

TEST_CASE("PA pattern acceleration matches for absolute and relative extrusion", "[Calib][Regression]")
{
    const bool relative_e = GENERATE(false, true);
    CAPTURE(relative_e);
    const auto         config = klipper_pattern_config(1500, 3000, relative_e);
    const Model        model  = pattern_handle_model();
    const ModelObject &object = *model.objects.front();
    const Vec3d        origin(0., 0., 0.);
    const Calib_Params params = pa_pattern_params();
    CalibPressureAdvancePattern pattern(params, config, false, object, origin);
    const auto info = pattern.generate_custom_gcodes(config, false, object, origin);

    REQUIRE(info.gcodes.size() > 1);
    for (size_t layer = 1; layer < info.gcodes.size(); ++layer) {
        CAPTURE(layer);
        check_pattern_acceleration(info.gcodes[layer].extra, 1500);
        const auto walls = pattern_wall_accels(info.gcodes[layer].extra);
        REQUIRE(walls.size() == 1);
        REQUIRE_FALSE(walls.front().empty());
        for (const int wall_accel : walls.front())
            CHECK(wall_accel == 1500);
    }
}
