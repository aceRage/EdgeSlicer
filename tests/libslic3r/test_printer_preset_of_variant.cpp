// OrcaSlicer #17659: picking a nozzle variant from a user printer preset used to look up by swapping
// the variant in the preset's name, so a user preset (rarely named after its variant) stayed selected.
// PresetBundle::get_printer_preset_of_variant() prefers a user preset of the picked variant for the
// same printer; printer_preset_variant() is the variant a preset stands for (its nozzle when a user
// preset changed the diameter and kept the inherited variant).
#include <catch2/catch.hpp>

#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"

#include <string>
#include <vector>

using namespace Slic3r;

TEST_CASE("Picking a nozzle variant switches a user printer preset to a preset of that variant", "[Preset][Bundle][Regression]")
{
    // A user preset read from disk has its name for an alias, one saved in this session has none.
    const bool   user_alias = GENERATE(true, false);
    PresetBundle bundle;
    // A preset without a parent is a system preset, or with `custom` a preset a custom printer is made of. It has
    // the nozzle its variant names unless `nozzles` gives others.
    const auto add_printer = [&bundle, user_alias](const std::string& model, const std::string& name, const std::string& variant,
                                                   const std::string& inherits = {}, bool custom = false,
                                                   std::vector<double> nozzles = {}) {
        DynamicPrintConfig cfg = bundle.printers.default_preset().config;
        cfg.option<ConfigOptionString>("printer_settings_id", true)->value = name;
        cfg.option<ConfigOptionString>("printer_model", true)->value       = model;
        cfg.option<ConfigOptionString>("printer_variant", true)->value     = variant;
        cfg.option<ConfigOptionString>("inherits", true)->value            = inherits;
        if (nozzles.empty() && !variant.empty())
            nozzles = {std::stod(variant)};
        if (!nozzles.empty())
            cfg.option<ConfigOptionFloats>("nozzle_diameter", true)->values = nozzles;
        Preset& printer   = bundle.printers.load_preset(std::string(), name, std::move(cfg), false);
        printer.is_system = inherits.empty() && !custom;
        printer.alias     = printer.is_system || user_alias ? name : std::string();
        printer.is_visible = true;
    };
    for (const char* variant : {"0.4", "0.6", "0.8", "1.0"})
        add_printer("Test Printer", std::string("Test Printer ") + variant + " nozzle", variant);
    // A second system preset of a variant, as the presets of a printer's left and right extruder are.
    add_printer("Test Printer", "Alt Printer 0.6 nozzle", "0.6");
    add_printer("Test Printer", "Alt Printer 1.0 nozzle", "1.0");
    add_printer("Test Printer", "Alt Draft", "0.6", "Alt Printer 0.6 nozzle");
    add_printer("Test Printer", "Alt Wide", "1.0", "Alt Printer 1.0 nozzle");
    add_printer("Test Printer", "Changed Variant", "0.5", "Test Printer 0.6 nozzle");
    add_printer("Test Printer", "Custom", "0.4", "Test Printer 0.4 nozzle");
    add_printer("Test Printer", "Draft 0.4", "0.4", "Test Printer 0.4 nozzle");
    add_printer("Test Printer", "Draft 0.6", "0.6", "Test Printer 0.6 nozzle");
    add_printer("Test Printer", "No Variant", "", "Test Printer 0.4 nozzle");
    // Copies of the 0.4 preset that changed the nozzle and kept its variant: every nozzle, and one of two.
    add_printer("Test Printer", "Big Nozzle", "0.4", "Test Printer 0.4 nozzle", false, {1.2});
    add_printer("Test Printer", "Mixed", "0.4", "Test Printer 0.4 nozzle", false, {0.6, 0.4});
    add_printer("Chain Printer", "Chain Printer 0.4 nozzle", "0.4");
    add_printer("Chain Printer", "Chain Printer 0.6 nozzle", "0.6");
    add_printer("Chain Printer", "Mine", "0.4", "Chain Printer 0.4 nozzle");
    add_printer("Chain Printer", "Tuned", "0.6", "Chain Printer 0.6 nozzle");
    add_printer("Chain Printer", "Second", "0.6", "Tuned");
    for (const char* variant : {"0.4", "0.6", "0.8"})
        add_printer("My Printer", std::string("My Printer ") + variant + " nozzle", variant, {}, true);
    add_printer("My Printer", "Tweak", "0.4", "My Printer 0.4 nozzle");
    add_printer("My Printer", "Wide", "0.6", "My Printer 0.6 nozzle");
    // "0.8 HF nozzle" is not the variant "0.8HF": no name leads from one of these presets to the other.
    add_printer("HF Printer", "HF Printer 0.4 nozzle", "0.4");
    add_printer("HF Printer", "HF Printer 0.8 HF nozzle", "0.8HF");
    add_printer("HF Printer", "AA User", "0.4", "HF Printer 0.4 nozzle");
    add_printer("HF Printer", "ZZ User", "0.8HF", "HF Printer 0.8 HF nozzle");

    // The preset a pick of the variant switches to from `selected`.
    const auto similar = [&bundle](const std::string& selected, const std::string& variant) {
        REQUIRE(bundle.printers.select_preset_by_name(selected, true));
        REQUIRE(bundle.printers.get_selected_preset_name() == selected);
        const Preset* preset = bundle.get_printer_preset_of_variant(variant);
        REQUIRE(preset != nullptr);
        return preset->name;
    };

    // A user preset named after its variant has its own counterpart.
    CHECK(similar("Draft 0.4", "0.6") == "Draft 0.6");
    CHECK(similar("Draft 0.6", "0.4") == "Draft 0.4");
    // Otherwise a user preset of the variant is selected, one based on the system preset next to its parent first.
    CHECK(similar("Custom", "0.6") == "Draft 0.6");
    CHECK(similar("No Variant", "0.6") == "Draft 0.6");
    CHECK(similar("Mine", "0.6") == "Second");
    CHECK(similar("Second", "0.4") == "Mine");
    CHECK(similar("Custom", "1.0") == "Alt Wide");
    CHECK(similar("Alt Draft", "0.4") == "Custom");
    CHECK(similar("Custom", "0.5") == "Changed Variant");
    // Without a user preset of the variant, the system preset next to its parent is selected.
    CHECK(similar("Custom", "0.8") == "Test Printer 0.8 nozzle");
    CHECK(similar("No Variant", "0.8") == "Test Printer 0.8 nozzle");
    // A system preset switches to a system preset, the one named after it.
    CHECK(similar("Test Printer 0.4 nozzle", "0.6") == "Test Printer 0.6 nozzle");
    CHECK(similar("Test Printer 0.4 nozzle", "1.0") == "Test Printer 1.0 nozzle");
    CHECK(similar("Alt Printer 0.6 nozzle", "1.0") == "Alt Printer 1.0 nozzle");
    // The preset's own variant is the preset itself.
    CHECK(similar("Custom", "0.4") == "Custom");
    CHECK(similar("Test Printer 0.4 nozzle", "0.4") == "Test Printer 0.4 nozzle");
    // The presets of a custom printer stand for its system presets.
    CHECK(similar("Tweak", "0.6") == "Wide");
    CHECK(similar("Tweak", "0.8") == "My Printer 0.8 nozzle");
    CHECK(similar("My Printer 0.4 nozzle", "0.6") == "My Printer 0.6 nozzle");
    // Presets not named after their variant are found by the variant alone, each among its kind.
    CHECK(similar("HF Printer 0.8 HF nozzle", "0.4") == "HF Printer 0.4 nozzle");
    CHECK(similar("HF Printer 0.4 nozzle", "0.8HF") == "HF Printer 0.8 HF nozzle");
    CHECK(similar("AA User", "0.8HF") == "ZZ User");
    CHECK(similar("ZZ User", "0.4") == "AA User");
    // A user preset that changed its nozzle stands for that nozzle, not for the variant it inherited.
    const auto variant_of = [&bundle](const std::string& name) {
        const Preset* preset = bundle.printers.find_preset(name);
        REQUIRE(preset != nullptr);
        return PresetBundle::printer_preset_variant(*preset);
    };
    CHECK(variant_of("Big Nozzle") == "1.2");
    CHECK(variant_of("Custom") == "0.4");
    CHECK(variant_of("ZZ User") == "0.8HF");
    CHECK(variant_of("No Variant") == "");
    // Nozzles of several diameters are no variant's, and a system preset has the nozzle it names.
    CHECK(variant_of("Mixed") == "0.4");
    Preset system_preset = *bundle.printers.find_preset("Big Nozzle");
    system_preset.is_system = true;
    CHECK(PresetBundle::printer_preset_variant(system_preset) == "0.4");
    // The sidebar asks for the preset with its unsaved changes: a nozzle changed there counts as well.
    Preset edited = *bundle.printers.find_preset("Custom");
    edited.config.option<ConfigOptionFloats>("nozzle_diameter")->values = {0.8};
    CHECK(PresetBundle::printer_preset_variant(edited) == "0.8");
    // Picking its nozzle keeps the preset, and picking the variant it inherited leaves it for a preset of that
    // variant. It is the user preset of its nozzle, and not one of the variant: "Alt Draft" above skips it.
    CHECK(similar("Big Nozzle", "1.2") == "Big Nozzle");
    CHECK(similar("Big Nozzle", "0.4") == "Custom");
    CHECK(similar("Big Nozzle", "0.6") == "Draft 0.6");
    CHECK(similar("Custom", "1.2") == "Big Nozzle");
    CHECK(similar("Test Printer 0.4 nozzle", "1.2") == "Big Nozzle");
    // A variant no preset has is left to get_similar_printer_preset(), which the device sync goes by.
    for (const char* selected : {"Custom", "Draft 0.4", "Test Printer 0.4 nozzle"}) {
        // `similar` selects the preset: it has to run before the other lookup, which goes by the selection.
        const std::string picked = similar(selected, "0.3");
        CHECK(picked == bundle.get_similar_printer_preset({}, "0.3")->name);
    }
}
