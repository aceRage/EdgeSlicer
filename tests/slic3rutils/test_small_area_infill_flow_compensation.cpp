#include <catch2/catch.hpp>
#include <boost/any.hpp>
#include <string>
#include <vector>
#include <wx/log.h>
#include <wx/sizer.h>

#include "libslic3r/GCode/SmallAreaInfillFlowCompensationModel.hpp"
#include "libslic3r/Config.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/OptionsGroup.hpp"
#include "slic3r/GUI/UnsavedChangesDialog.hpp"
#include "slic3r/GUI/wxExtensions.hpp"

using namespace Slic3r;
using FlowModel = Slic3r::SmallAreaInfillFlowCompensationModel;

TEST_CASE("The curve editor GUI value updates every model point and reports unsaved changes", "[SmallAreaInfillFlowCompensation][Regression]")
{
    const std::string key = "small_area_infill_flow_compensation_model";
    const std::vector<std::string> parameters = {"0,0", "\n10,1"};
    Preset saved(Preset::TYPE_PRINT, "saved");
    saved.config.set_key_value(key, new ConfigOptionStrings{"0,0", "\n10,1"});
    saved.config.set_key_value("small_area_infill_flow_compensation", new ConfigOptionBool(false));
    Preset edited = saved;
    const FlowModel::Rows rows = {{"0", "0"}, {"2,5", "0,75"}, {"10", "1"}};
    FlowModel model(parameters);
    model.accept_rows(rows);
    const auto& points = model.parameters();

    GUI::change_opt_value(edited.config, key, points);
    CHECK(model.is_modified());
    CHECK(edited.config.option<ConfigOptionStrings>(key)->values == points);
    CHECK_FALSE(edited.config.opt_bool("small_area_infill_flow_compensation"));
    CHECK(PresetCollection::dirty_options(&edited, &saved, true) == std::vector<std::string>{key});

    GUI::change_opt_value(edited.config, key, parameters);
    CHECK(edited.config.option<ConfigOptionStrings>(key)->values == parameters);
    CHECK(PresetCollection::dirty_options(&edited, &saved, true).empty());
}

TEST_CASE("Unsaved curve values include all points while indexed string options remain indexed", "[SmallAreaInfillFlowCompensation][Regression]")
{
    const std::string key = "small_area_infill_flow_compensation_model";
    DynamicPrintConfig saved, edited;
    saved.set_key_value(key, new ConfigOptionStrings{"0,0", "\n10,1"});
    edited.set_key_value(key, new ConfigOptionStrings{"0,0", "\n5,0.5", "\n10,1"});
    CHECK(GUI::get_string_value(key, saved) == "0,0;\n10,1;");
    CHECK(GUI::get_string_value(key, edited) == "0,0;\n5,0.5;\n10,1;");
    CHECK(GUI::get_string_value(key + "#0", edited) == "0,0");
    CHECK(print_config_def.get(key)->is_curve());
    CHECK_FALSE(print_config_def.get("compatible_printers")->is_curve());
}

TEST_CASE("Dirty curve options stay a single key regardless of point count", "[SmallAreaInfillFlowCompensation][Regression]")
{
    const std::string key = "small_area_infill_flow_compensation_model";
    Preset saved(Preset::TYPE_PRINT, "saved");
    saved.config.set_key_value(key, new ConfigOptionStrings{"0,0", "\n10,1"});
    Preset edited = saved;
    const int change = GENERATE(0, 1, 2);
    const FlowModel::Rows rows = change == 0 ? FlowModel::Rows{{"0", "0"}, {"11", "1"}} :
                                change == 1 ? FlowModel::Rows{{"0", "0"}, {"5", "0.5"}, {"10", "1"}} : FlowModel::Rows{};
    FlowModel model(saved.config.opt<ConfigOptionStrings>(key)->values);
    model.accept_rows(rows);
    GUI::change_opt_value(edited.config, key, model.parameters());

    const auto dirty = PresetCollection::dirty_options(&edited, &saved, true);
    REQUIRE(dirty == std::vector<std::string>{key});
    CHECK(GUI::get_string_value(dirty.front(), edited.config) != GUI::get_string_value(dirty.front(), saved.config));
}

TEST_CASE("Widget rows show undo controls only for a list kept as one value", "[SmallAreaInfillFlowCompensation][Regression]")
{
    const std::string key = GENERATE(as<std::string>{}, "small_area_infill_flow_compensation_model", "printable_area", "compatible_printers", "compatible_prints", "filament_ramming_parameters");
    GUI::Line line("", "");
    line.append_option(GUI::Option(*print_config_def.get(key), key));
    line.widget = [](wxWindow*) -> wxSizer* { return nullptr; };
    const ScalableBitmap icon;
    line.set_undo_bitmap(&icon);
    CHECK(line.has_undo_ui() == (print_config_def.get(key)->gui_flags == "serialized"));
    CHECK(line.has_undo_ui() == (key == "small_area_infill_flow_compensation_model"));
}

TEST_CASE("The curve editor GUI value clears and restores an empty model", "[SmallAreaInfillFlowCompensation][Regression]")
{
    const std::string key = "small_area_infill_flow_compensation_model";
    DynamicPrintConfig config;
    config.set_key_value(key, new ConfigOptionStrings{"0,0", "\n10,1"});
    GUI::change_opt_value(config, key, std::vector<std::string>{});
    CHECK(config.option<ConfigOptionStrings>(key)->values.empty());
    GUI::change_opt_value(config, key, std::vector<std::string>{"0,0", "\n10,1"});
    CHECK(config.option<ConfigOptionStrings>(key)->values == std::vector<std::string>{"0,0", "\n10,1"});
    GUI::change_opt_value(config, key, std::string());
    CHECK(config.option<ConfigOptionStrings>(key)->values.empty());
}

TEST_CASE("Curve entries reach the config as they are, blank ones included", "[SmallAreaInfillFlowCompensation][Regression]")
{
    const std::string key = "small_area_infill_flow_compensation_model";
    const auto parameters = GENERATE(std::vector<std::string>{""}, std::vector<std::string>{"\n"},
                                     std::vector<std::string>{"0,0", "", "\n10,1"});
    Preset saved(Preset::TYPE_PRINT, "saved");
    saved.config.set_key_value(key, new ConfigOptionStrings(parameters));
    Preset edited = saved;
    FlowModel model(parameters);
    model.accept_rows(model.rows());
    GUI::change_opt_value(edited.config, key, model.parameters());
    CHECK(edited.config.option<ConfigOptionStrings>(key)->values == parameters);
    CHECK(PresetCollection::dirty_options(&edited, &saved, true).empty());
}

// Edge: the revert arrows of the curve row. The row is a widget without a Field, so the group has
// to write the preset's entries into the edited config itself.
TEST_CASE("Reverting the curve row restores the preset's model in the edited config", "[SmallAreaInfillFlowCompensation][Regression][Edge]")
{
    const std::string key = "small_area_infill_flow_compensation_model";
    const std::vector<std::string> preset_model = {"0,0", "\n10,1"};
    const auto edited_model = GENERATE(std::vector<std::string>{"0,0", "\n5,0.5", "\n10,1"}, std::vector<std::string>{"0,0"},
                                       std::vector<std::string>{});
    DynamicPrintConfig preset, edited;
    preset.set_key_value(key, new ConfigOptionStrings(preset_model));
    edited.set_key_value(key, new ConfigOptionStrings(edited_model));

    // A value change that throws is logged through wx; without an application that must not block.
    wxLogNull no_wx_log;
    GUI::ConfigOptionsGroup group(nullptr, wxEmptyString, &edited);
    // As Tab::create_line_with_widget does: the row's option is registered, but no Field is built.
    group.get_option(key);
    REQUIRE(group.opt_map().count(key) == 1);
    int changes = 0;
    group.m_on_change = [&changes, &key](const t_config_option_key& changed, const boost::any&) {
        if (changed == key)
            ++changes;
    };

    group.back_to_config_value(preset, key);
    CHECK(edited.option<ConfigOptionStrings>(key)->values == preset_model);
    CHECK(changes == 1);
}

// Edge: post_process is the other list kept as one value. It has a text Field, so only the diff and
// the text shown for it change with the curve option.
TEST_CASE("Post-processing scripts stay one dirty key and show every script", "[SmallAreaInfillFlowCompensation][Regression][Edge]")
{
    const std::string key = "post_process";
    Preset saved(Preset::TYPE_PRINT, "saved");
    saved.config.set_key_value(key, new ConfigOptionStrings{"first.py"});
    Preset edited = saved;
    edited.config.set_key_value(key, new ConfigOptionStrings{"first.py", "second.py"});

    CHECK(PresetCollection::dirty_options(&edited, &saved, true) == std::vector<std::string>{key});
    CHECK(GUI::get_string_value(key, saved.config) == "first.py;");
    CHECK(GUI::get_string_value(key, edited.config) == "first.py;second.py;");
    CHECK(GUI::get_string_value(key + "#1", edited.config) == "second.py");

    // The text box hands the scripts back as one string.
    GUI::change_opt_value(edited.config, key, std::string("first.py;"));
    CHECK(PresetCollection::dirty_options(&edited, &saved, true).empty());
}
