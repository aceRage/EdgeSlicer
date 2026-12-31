#include <catch2/catch.hpp>

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Color.hpp"
#include "libslic3r/Thread.hpp"
#include "libslic3r/Utils.hpp"
#include "libvgcode/include/ColorRange.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "slic3r/GUI/3DBed.hpp"
#include "slic3r/GUI/3DScene.hpp"
#include "slic3r/GUI/GUI_Colors.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoBase.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp"

#include <boost/filesystem.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::GUI;

namespace {

bool same_rgba(const ColorRGBA& a, const ColorRGBA& b)
{
    return a.r() == b.r() && a.g() == b.g() && a.b() == b.b() && a.a() == b.a();
}

bool same_rgb(const ColorRGB& a, const ColorRGB& b)
{
    return a.r() == b.r() && a.g() == b.g() && a.b() == b.b();
}

struct ColorSetGuard
{
    ColorSetGuard()
    {
        set_ui_dark_mode(false);
        set_ui_color_set("default");
    }
    ~ColorSetGuard()
    {
        set_ui_dark_mode(false);
        set_ui_color_set("default");
        sync_ui_color_legacy();
    }
};

// 0xRRGGBB, from the 0..1 channels
int hex(float r, float g, float b)
{
    return int(std::lround(r * 255.f)) << 16 | int(std::lround(g * 255.f)) << 8 | int(std::lround(b * 255.f));
}
int hex(const ColorRGBA& c) { return hex(c.r(), c.g(), c.b()); }
int hex(const ColorRGB& c) { return hex(c.r(), c.g(), c.b()); }
int hex(const libvgcode::Color& c) { return int(c[0]) << 16 | int(c[1]) << 8 | int(c[2]); }

} // namespace

TEST_CASE("Default color set leaves todays colors", "[UiColorSet]")
{
    ColorSetGuard guard;
    set_ui_color_set("default");
    const UIColors& colors = ui_colors();

    CHECK(ui_color_set() == UIColorSet::Default);
    CHECK(same_rgba(colors.axes[0], ColorRGBA::X()));
    CHECK(same_rgba(colors.axes[1], ColorRGBA::Y()));
    CHECK(same_rgba(colors.axes[2], ColorRGBA::Z()));
    CHECK(same_rgba(colors.enforcer, ColorRGBA{0.5f, 1.f, 0.5f, 1.f}));
    CHECK(same_rgba(colors.blocker, ColorRGBA{1.f, 0.5f, 0.5f, 1.f}));
    CHECK(same_rgba(colors.measure_pair[0], ColorRGBA{0.25f, 0.75f, 0.75f, 1.0f}));
    CHECK(same_rgba(colors.measure_pair[1], ColorRGBA{0.75f, 0.25f, 0.75f, 1.0f}));
    CHECK(same_rgba(colors.cut_pair[0], ColorRGBA::CYAN()));
    CHECK(same_rgba(colors.cut_pair[1], ColorRGBA::MAGENTA()));
    CHECK(same_rgb(colors.overhang, ColorRGB{0.78f, 0.0f, 0.0f}));
    REQUIRE(colors.ranges.size() == libvgcode::DEFAULT_RANGES_COLORS.size());
    for (size_t i = 0; i < colors.ranges.size(); ++i)
        CHECK(colors.ranges[i] == libvgcode::DEFAULT_RANGES_COLORS[i]);
}

TEST_CASE("Unknown color set name keeps todays colors", "[UiColorSet]")
{
    ColorSetGuard guard;
    set_ui_color_set("not-a-set");
    CHECK(ui_color_set() == UIColorSet::Default);
    CHECK(same_rgba(ui_colors().axes[0], ColorRGBA::X()));
}

TEST_CASE("Deutan color set switches heatmap painting measure cut axis and grabber colors", "[UiColorSet]")
{
    ColorSetGuard guard;
    set_ui_color_set("default");
    const UIColors before = ui_colors();

    set_ui_color_set("deutan");
    const UIColors& after = ui_colors();

    CHECK(ui_color_set() == UIColorSet::Deutan);
    CHECK_FALSE(same_rgba(after.axes[0], before.axes[0]));
    CHECK_FALSE(same_rgba(after.axes[1], before.axes[1]));
    CHECK_FALSE(same_rgba(after.axes[2], before.axes[2]));
    CHECK_FALSE(same_rgba(after.enforcer, before.enforcer));
    CHECK_FALSE(same_rgba(after.blocker, before.blocker));
    CHECK_FALSE(same_rgba(after.measure_pair[0], before.measure_pair[0]));
    CHECK_FALSE(same_rgba(after.measure_pair[1], before.measure_pair[1]));
    CHECK_FALSE(same_rgba(after.cut_pair[0], before.cut_pair[0]));
    CHECK_FALSE(same_rgba(after.cut_pair[1], before.cut_pair[1]));
    CHECK_FALSE(same_rgb(after.overhang, before.overhang));
    REQUIRE(after.ranges.size() == before.ranges.size());
    bool heatmap_changed = false;
    for (size_t i = 0; i < after.ranges.size(); ++i) {
        if (after.ranges[i] != before.ranges[i])
            heatmap_changed = true;
    }
    CHECK(heatmap_changed);
}

TEST_CASE("Color set preference survives a restart", "[UiColorSet]")
{
    ColorSetGuard guard;
    save_main_thread_id();

    namespace fs = boost::filesystem;
    struct DataDirGuard {
        std::string old_dir;
        fs::path    dir;
        DataDirGuard()
        {
            old_dir = data_dir();
            dir     = fs::temp_directory_path() / fs::unique_path("ui-color-set-%%%%%%%%");
            fs::create_directories(dir);
            set_data_dir(dir.string());
        }
        ~DataDirGuard()
        {
            set_data_dir(old_dir);
            boost::system::error_code ec;
            fs::remove_all(dir, ec);
        }
    } data_dir_guard;

    {
        AppConfig cfg;
        cfg.set("ui_color_set", "deutan");
        cfg.save();
    }

    AppConfig reloaded;
    REQUIRE(reloaded.load().empty());
    CHECK(reloaded.get("ui_color_set") == "deutan");

    set_ui_color_set(reloaded.get("ui_color_set"));
    CHECK(ui_color_set() == UIColorSet::Deutan);
    CHECK_FALSE(same_rgba(ui_colors().enforcer, ColorRGBA{0.5f, 1.f, 0.5f, 1.f}));
}

TEST_CASE("Every color set name selects its own colors", "[UiColorSet]")
{
    ColorSetGuard guard;
    struct Expected { const char* name; UIColorSet set; int enforcer, blocker, overhang, x_light, first_range; };
    // A color that failed to parse would come out black, so the values are spelled out.
    const Expected expected[] = {
        { "default", UIColorSet::Default, 0x80FF80, 0xFF8080, 0xC70000, 0xFF3C5B, 0x0B2C7A },
        { "deutan",  UIColorSet::Deutan,  0x78FF00, 0xA9000A, 0x00729B, 0xFF5A87, 0x1A0684 },
        { "protan",  UIColorSet::Protan,  0x00FF00, 0xD93A15, 0x004BBC, 0xFF5A87, 0x1A0684 },
        { "tritan",  UIColorSet::Tritan,  0x009AE6, 0xFF003F, 0xAC00FF, 0xFF0200, 0x1A0684 },
    };
    for (const Expected& e : expected) {
        INFO(e.name);
        set_ui_dark_mode(false);
        set_ui_color_set(e.name);
        CHECK(ui_color_set() == e.set);
        CHECK(hex(ui_colors().enforcer) == e.enforcer);
        CHECK(hex(ui_colors().blocker) == e.blocker);
        CHECK(hex(ui_colors().overhang) == e.overhang);
        CHECK(hex(ui_colors().axes[0]) == e.x_light);
        REQUIRE(ui_colors().ranges.size() == libvgcode::DEFAULT_RANGES_COLORS.size());
        CHECK(hex(ui_colors().ranges.front()) == e.first_range);
        for (bool dark : { false, true }) {
            set_ui_dark_mode(dark);
            // the shaders read a black overhang color as "not set"
            CHECK(hex(ui_colors().overhang) != 0);
            CHECK(ui_colors().enforcer.a() == 1.f);
            CHECK(ui_colors().blocker.a() == 1.f);
        }
    }
}

TEST_CASE("Dark mode changes the axis colors of the colorblind sets only", "[UiColorSet]")
{
    ColorSetGuard guard;
    const auto y_axis = [](const char* name, bool dark) {
        set_ui_color_set(name);
        set_ui_dark_mode(dark);
        return hex(ui_colors().axes[1]);
    };
    CHECK(y_axis("default", false) == y_axis("default", true));
    CHECK(y_axis("deutan", false) == 0x5EA600);
    CHECK(y_axis("deutan", true) == 0xB6FF00);
    CHECK(y_axis("tritan", false) == 0x06AD1D);
    CHECK(y_axis("tritan", true) == 0x37FC5E);
}

TEST_CASE("Switching the color set back restores the grabber, bed axis and brush colors", "[UiColorSet]")
{
    ColorSetGuard guard;
    sync_ui_color_legacy();
    // the grabber hover colors as they were before the color sets
    const ColorRGBA hover[3] = {
        { ColorRGBA::X().r() * 1.2f, ColorRGBA::X().g() * 1.4f, ColorRGBA::X().b() * 1.4f, 1.f },
        { ColorRGBA::Y().r() * 1.2f, ColorRGBA::Y().g() * 1.2f, ColorRGBA::Y().b() * 1.2f, 1.f },
        { ColorRGBA::Z().r() * 1.2f, ColorRGBA::Z().g() * 1.2f, ColorRGBA::Z().b() * 1.2f, 1.f },
    };
    const auto check_defaults = [&hover]() {
        CHECK(same_rgba(GLGizmoBase::AXES_COLOR[0], ColorRGBA::X()));
        CHECK(same_rgba(GLGizmoBase::AXES_COLOR[1], ColorRGBA::Y()));
        CHECK(same_rgba(GLGizmoBase::AXES_COLOR[2], ColorRGBA::Z()));
        for (size_t i = 0; i < 3; ++i) {
            CHECK(same_rgba(GLGizmoBase::AXES_HOVER_COLOR[i], hover[i]));
            CHECK(same_rgba(GLGizmoBase::axis_hover_color(i), hover[i]));
        }
        CHECK(same_rgba(Bed3D::AXIS_X_COLOR, ColorRGBA::X()));
        CHECK(same_rgba(Bed3D::AXIS_Y_COLOR, ColorRGBA::Y()));
        CHECK(same_rgba(Bed3D::AXIS_Z_COLOR, ColorRGBA::Z()));
        CHECK(hex(TriangleSelectorGUI::enforcers_color) == 0x80FF80);
        CHECK(hex(TriangleSelectorGUI::blockers_color) == 0xFF8080);
    };
    check_defaults();

    set_ui_color_set("tritan");
    sync_ui_color_legacy();
    CHECK(hex(GLGizmoBase::AXES_COLOR[2]) == 0x9F00F8);
    CHECK(hex(GLGizmoBase::axis_color(2)) == 0x9F00F8);
    CHECK(hex(Bed3D::AXIS_Z_COLOR) == 0x9F00F8);
    CHECK(hex(TriangleSelectorGUI::enforcers_color) == 0x009AE6);
    CHECK(hex(TriangleSelectorGUI::blockers_color) == 0xFF003F);

    set_ui_color_set("default");
    sync_ui_color_legacy();
    check_defaults();
}

TEST_CASE("Only the brush selectors repaint in the new color set", "[UiColorSet]")
{
    ColorSetGuard guard;
    const TriangleMesh           mesh(its_make_cube(1., 1., 1.));
    const std::vector<ColorRGBA> stored = { ColorRGBA(0.1f, 0.1f, 0.1f, 1.f), ColorRGBA(0.2f, 0.2f, 0.2f, 1.f),
                                            ColorRGBA(0.3f, 0.3f, 0.3f, 1.f), ColorRGBA(0.4f, 0.4f, 0.4f, 1.f) };
    TriangleSelectorPatch brushes(mesh, stored);
    brushes.set_live_brush_colors(true);
    const TriangleSelectorPatch filaments(mesh, stored); // color painting: its slots are filament colors

    CHECK(hex(brushes.state_color(1)) == 0x80FF80);
    CHECK(hex(brushes.state_color(2)) == 0xFF8080);

    // a selector made before the switch follows it
    set_ui_color_set("deutan");
    CHECK(hex(brushes.state_color(1)) == 0x78FF00);
    CHECK(hex(brushes.state_color(2)) == 0xA9000A);
    // unpainted, and the states above blocker (stabilizer, fin, anchor), keep their own color
    CHECK(same_rgba(brushes.state_color(0), stored[0]));
    CHECK(same_rgba(brushes.state_color(3), stored[3]));
    for (size_t i = 0; i < stored.size(); ++i)
        CHECK(same_rgba(filaments.state_color(i), stored[i]));
}

namespace {

// What a color looks like to an eye without one kind of cones (Machado et al. 2009, full strength), as CIE L*a*b*.
std::array<double, 3> lab_seen(const ColorRGBA& color, UIColorSet eye)
{
    static const double see[4][3][3] = {
        { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } },
        { { 0.367322, 0.860646, -0.227968 }, { 0.280085, 0.672501, 0.047413 }, { -0.011820, 0.042940, 0.968881 } },
        { { 0.152286, 1.052583, -0.204868 }, { 0.114503, 0.786281, 0.099216 }, { -0.003882, -0.048116, 1.051998 } },
        { { 1.255528, -0.076749, -0.178779 }, { -0.078411, 0.930809, 0.147602 }, { 0.004733, 0.691367, 0.303900 } } };
    const auto linear = [](double c) { return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4); };
    const double in[3] = { linear(color.r()), linear(color.g()), linear(color.b()) };
    double       rgb[3];
    for (int i = 0; i < 3; ++i)
        rgb[i] = std::clamp(see[size_t(eye)][i][0] * in[0] + see[size_t(eye)][i][1] * in[1] + see[size_t(eye)][i][2] * in[2], 0., 1.);
    const auto   f = [](double t) { return t > 0.008856 ? std::cbrt(t) : 7.787 * t + 16. / 116.; };
    const double x = f((0.4124 * rgb[0] + 0.3576 * rgb[1] + 0.1805 * rgb[2]) / 0.9505), y = f(0.2126 * rgb[0] + 0.7152 * rgb[1] + 0.0722 * rgb[2]),
                 z = f((0.0193 * rgb[0] + 0.1192 * rgb[1] + 0.9505 * rgb[2]) / 1.089);
    return { 116. * y - 16., 500. * (x - y), 200. * (y - z) };
}

} // namespace

TEST_CASE("The depths of the Inset tool are told apart by lightness and by every eye", "[UiColorSet][InsetPaint]")
{
    ColorSetGuard guard;
    const std::array<const char*, 4> names{ "default", "deutan", "protan", "tritan" };
    for (size_t set = 0; set < names.size(); ++set) {
        set_ui_color_set(names[set]);
        const auto& slots = ui_colors().inset_slots;
        // The first depth is painted as all other tools paint.
        CHECK(same_rgba(slots[0], ui_colors().enforcer));
        for (size_t eye = 0; eye < names.size(); ++eye) {
            // The set for one kind of eye is for that one and for full sight; the default one is for all.
            if (set != 0 && eye != 0 && eye != set)
                continue;
            for (size_t a = 0; a < slots.size(); ++a)
                for (size_t b = 0; b < a; ++b) {
                    CAPTURE(names[set], names[eye], a, b);
                    const auto one = lab_seen(slots[a], UIColorSet(eye)), two = lab_seen(slots[b], UIColorSet(eye));
                    CHECK(std::hypot(one[0] - two[0], one[1] - two[1], one[2] - two[2]) > 20.);
                    if (eye == 0)
                        CHECK(std::abs(one[0] - two[0]) > 15.);
                }
            // "Show result" draws them darker: floor beside floor, wall beside wall, and the walls of a pocket around its floor.
            const auto distance = [eye](const ColorRGBA& a, const ColorRGBA& b) {
                const auto one = lab_seen(a, UIColorSet(eye)), two = lab_seen(b, UIColorSet(eye));
                return std::hypot(one[0] - two[0], one[1] - two[1], one[2] - two[2]);
            };
            for (size_t a = 0; a < slots.size(); ++a) {
                CAPTURE(names[set], names[eye], a);
                CHECK(distance(shaded(slots[a], INSET_FLOOR_SHADE), shaded(slots[a], INSET_WALL_SHADE)) > 11.);
                for (size_t b = 0; b < a; ++b) {
                    CAPTURE(b);
                    CHECK(distance(shaded(slots[a], INSET_FLOOR_SHADE), shaded(slots[b], INSET_FLOOR_SHADE)) > 15.);
                    CHECK(distance(shaded(slots[a], INSET_WALL_SHADE), shaded(slots[b], INSET_WALL_SHADE)) > 11.);
                    // The darkest one is where all of it could look black.
                    if (a == 3) {
                        CHECK(distance(shaded(slots[a], INSET_FLOOR_SHADE), shaded(slots[b], INSET_WALL_SHADE)) > 11.);
                        CHECK(distance(shaded(slots[a], INSET_WALL_SHADE), shaded(slots[b], INSET_FLOOR_SHADE)) > 11.);
                    }
                }
            }
        }
    }
}

TEST_CASE("The paint of the No top layers tool is told apart from the other paint by every eye", "[UiColorSet][NoTopLayers]")
{
    ColorSetGuard guard;
    const std::array<const char*, 4> names{ "default", "deutan", "protan", "tritan" };
    for (size_t set = 0; set < names.size(); ++set) {
        set_ui_color_set(names[set]);
        const UIColors& colors = ui_colors();
        std::vector<ColorRGBA> others(colors.inset_slots.begin(), colors.inset_slots.end());
        others.push_back(colors.enforcer);
        others.push_back(colors.blocker);
        others.push_back(GLVolume::NEUTRAL_COLOR); // the unpainted part
        for (size_t eye = 0; eye < names.size(); ++eye) {
            if (set != 0 && eye != 0 && eye != set)
                continue;
            const auto paint = lab_seen(colors.open_top, UIColorSet(eye));
            for (size_t i = 0; i < others.size(); ++i) {
                CAPTURE(names[set], names[eye], i);
                const auto other = lab_seen(others[i], UIColorSet(eye));
                CHECK(std::hypot(paint[0] - other[0], paint[1] - other[1], paint[2] - other[2]) > 20.);
            }
        }
    }
}

TEST_CASE("The No top layers paint follows the color set", "[UiColorSet][NoTopLayers]")
{
    ColorSetGuard guard;
    const TriangleMesh           mesh(its_make_cube(1., 1., 1.));
    const std::vector<ColorRGBA> stored = { ColorRGBA(0.1f, 0.1f, 0.1f, 1.f), ColorRGBA(0.2f, 0.2f, 0.2f, 1.f) };
    TriangleSelectorPatch        paint(mesh, stored);
    CHECK(same_rgba(paint.state_color(1), stored[1]));
    paint.set_live_open_top_color(true);
    for (const char* name : { "default", "deutan", "protan", "tritan" }) {
        set_ui_color_set(name);
        CAPTURE(name);
        CHECK(same_rgba(paint.state_color(1), ui_colors().open_top));
        CHECK(same_rgba(paint.state_color(0), stored[0]));
    }
}
