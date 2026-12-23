#include <catch2/catch.hpp>

#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"

using namespace Slic3r;

TEST_CASE("A preset bundle builds its full config before its presets load", "[Preset][Bundle][Regression]")
{
    PresetBundle bundle;
    REQUIRE(bundle.filament_presets.empty());
    bundle.filaments.get_edited_preset().config.set_key_value("filament_type", new ConfigOptionStrings({ "PETG" }));

    const DynamicPrintConfig config = bundle.full_config();

    REQUIRE(config.has("filament_type"));
    CHECK(config.option<ConfigOptionStrings>("filament_type")->values == std::vector<std::string>{ "PETG" });
}
