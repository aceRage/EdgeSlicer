#include <catch2/catch.hpp>

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Color.hpp"
#include "libslic3r/Thread.hpp"
#include "libslic3r/Utils.hpp"
#include "libvgcode/include/ColorRange.hpp"
#include "slic3r/GUI/GUI_Colors.hpp"

#include <boost/filesystem.hpp>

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
    }
};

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
