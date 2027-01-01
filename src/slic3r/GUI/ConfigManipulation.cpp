// #include "libslic3r/GCodeSender.hpp"
#include "ConfigManipulation.hpp"
#include "I18N.hpp"
#include "GUI_App.hpp"
#include "format.hpp"
#include "libslic3r/Config.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "MsgDialog.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/ConsistentLayerTime.hpp"
#include "libslic3r/ConsistentLayerTimeInfill.hpp"
#include "libslic3r/NozzleProcess.hpp"
#include "libslic3r/AdaptiveLayerMerge.hpp"
#include "Plater.hpp"
#include "PartPlate.hpp"
#include "libslic3r/GCode/AdaptivePAProcessor.hpp"
#include "libslic3r/GCode/WipeTowerEstimate.hpp"
#include "libslic3r/GCode/WipeTowerInterface.hpp"
#include "libslic3r/Support/SupportInterfaceRules.hpp"
#include "FlowVariantEdit.hpp"
#include "Plater.hpp"

#include <algorithm>
#include <wx/msgdlg.h>

namespace Slic3r {
namespace GUI {

void ConfigManipulation::apply(DynamicPrintConfig* config, DynamicPrintConfig* new_config)
{
    bool modified = false;
    m_applying_keys = config->diff(*new_config);
    for (auto opt_key : m_applying_keys) {
        config->set_key_value(opt_key, new_config->option(opt_key)->clone());
        modified = true;
    }
    if (modified && load_config != nullptr)
        load_config();
    m_applying_keys.clear();
}

bool ConfigManipulation::is_applying() const { return is_msg_dlg_already_exist; }

t_config_option_keys const &ConfigManipulation::applying_keys() const
{
    return m_applying_keys;
}

void ConfigManipulation::toggle_field(const std::string &opt_key, const bool toggle, int opt_index /* = -1*/)
{
    if (local_config) {
        if (local_config->option(opt_key) == nullptr) return;
    }
    cb_toggle_field(opt_key, toggle, opt_index);
}

void ConfigManipulation::toggle_line(const std::string& opt_key, const bool toggle)
{
    if (local_config) {
        if (local_config->option(opt_key) == nullptr)
            return;
    }
    if (cb_toggle_line)
        cb_toggle_line(opt_key, toggle);
}

void ConfigManipulation::set_option_label(const std::string& opt_key, const wxString& label)
{
    if (cb_set_option_label)
        cb_set_option_label(opt_key, label);
}

void ConfigManipulation::set_grey_note(const std::string& opt_key, const wxString& note)
{
    if (cb_set_grey_note)
        cb_set_grey_note(opt_key, note);
}

void ConfigManipulation::check_nozzle_recommended_temperature_range(DynamicPrintConfig *config) {
    if (is_msg_dlg_already_exist)
        return;

    int temperature_range_low, temperature_range_high;
    if (!get_temperature_range(config, temperature_range_low, temperature_range_high)) return;

    wxString msg_text;
    bool     need_check = false;
    if (temperature_range_low < 190 || temperature_range_high > 300) {
        msg_text += _L("The recommended minimum temperature is less than 190°C or the recommended maximum temperature is greater than 300°C.\n");
        need_check = true;
    }
    if (temperature_range_low > temperature_range_high) {
        msg_text += _L("The recommended minimum temperature cannot be higher than the recommended maximum temperature.\n");
        need_check = true;
    }
    if (need_check) {
        msg_text += _L("Please check.\n");
        MessageDialog dialog(m_msg_dlg_parent, msg_text, "", wxICON_WARNING | wxOK);
        is_msg_dlg_already_exist = true;
        dialog.ShowModal();
        is_msg_dlg_already_exist = false;
    }
}

void ConfigManipulation::check_nozzle_temperature_range(DynamicPrintConfig *config, int variant_index)
{
    if (is_msg_dlg_already_exist)
        return;

    int temperature_range_low, temperature_range_high;
    if (!get_temperature_range(config, temperature_range_low, temperature_range_high)) return;

    if (filament_nozzle_temperature_out_of_range(*config, variant_index)) {
        wxString msg_text = _(L("Nozzle may be blocked when the temperature is out of recommended range.\n"
            "Please make sure whether to use the temperature to print.\n\n"));
        msg_text += wxString::Format(_L("The recommended nozzle temperature for this filament type is [%d, %d] degrees Celsius."), temperature_range_low, temperature_range_high);
        MessageDialog dialog(m_msg_dlg_parent, msg_text, "", wxICON_WARNING | wxOK);
        is_msg_dlg_already_exist = true;
        dialog.ShowModal();
        is_msg_dlg_already_exist = false;
    }
}

void ConfigManipulation::check_nozzle_temperature_initial_layer_range(DynamicPrintConfig* config, int variant_index)
{
    if (is_msg_dlg_already_exist)
        return;

    int temperature_range_low, temperature_range_high;
    if (!get_temperature_range(config, temperature_range_low, temperature_range_high)) return;

    if (filament_nozzle_temperature_initial_layer_out_of_range(*config, variant_index)) {
        wxString msg_text = _(L("Nozzle may be blocked when the temperature is out of recommended range.\n"
            "Please make sure whether to use the temperature to print.\n\n"));
        msg_text += wxString::Format(_L("The recommended nozzle temperature for this filament type is [%d, %d] degrees Celsius."), temperature_range_low, temperature_range_high);
        MessageDialog dialog(m_msg_dlg_parent, msg_text, "", wxICON_WARNING | wxOK);
        is_msg_dlg_already_exist = true;
        dialog.ShowModal();
        is_msg_dlg_already_exist = false;
    }
}


// Orca #14198: tell the user when the adaptive pressure advance model they typed is not valid.
// Edge: each value (filament / flow variant) is checked on its own rather than joined into one text.
void ConfigManipulation::check_adaptive_pressure_advance_model(DynamicPrintConfig* config)
{
    if (is_msg_dlg_already_exist || !config->has("adaptive_pressure_advance_model"))
        return;

    const auto* model = config->option<ConfigOptionStrings>("adaptive_pressure_advance_model");
    if (model == nullptr || model->values.empty())
        return;

    std::string error;
    for (const std::string& value : model->values) {
        error = AdaptivePAProcessor::validate_adaptive_pa_model(value);
        if (!error.empty())
            break;
    }
    if (!error.empty()) {
        wxString msg_text = _L("Adaptive Pressure Advance model validation failed:\n");
        msg_text += from_u8(error);
        MessageDialog dialog(m_msg_dlg_parent, msg_text, "", wxICON_WARNING | wxOK);
        is_msg_dlg_already_exist = true;
        dialog.ShowModal();
        is_msg_dlg_already_exist = false;
    }
}

void ConfigManipulation::check_filament_max_volumetric_speed(DynamicPrintConfig *config)
{
    auto *max_speeds = config->option<ConfigOptionFloats>("filament_max_volumetric_speed");
    if (max_speeds == nullptr || max_speeds->values.empty())
        return;

    size_t variant_count = max_speeds->values.size();
    if (const auto *flow_support = config->option<ConfigOptionStrings>("filament_flow_support");
        flow_support != nullptr && !flow_support->values.empty())
        variant_count = std::max(variant_count, flow_support->values.size());

    ConfigOptionFloats corrected = *max_speeds;
    const double fallback = corrected.values.front();
    corrected.resize(variant_count);
    for (size_t idx = max_speeds->values.size(); idx < variant_count; ++idx)
        corrected.values[idx] = fallback;
    bool needs_correction = corrected.values.size() != max_speeds->values.size();
    bool has_invalid_value = false;
    for (size_t idx = 0; idx < variant_count; ++idx) {
        if (corrected.get_at(idx) < 0.5) {
            corrected.values[idx] = 0.5;
            needs_correction = true;
            has_invalid_value = true;
        }
    }

    if (needs_correction) {
        DynamicPrintConfig new_conf = *config;
        if (has_invalid_value) {
            const wxString msg_text = _(L("Too small max volumetric speed.\nReset to 0.5."));
            MessageDialog  dialog(nullptr, msg_text, "", wxICON_WARNING | wxOK);
            is_msg_dlg_already_exist = true;
            dialog.ShowModal();
        }
        new_conf.set_key_value("filament_max_volumetric_speed", corrected.clone());
        apply(config, &new_conf);
        is_msg_dlg_already_exist = false;
    }
}

void ConfigManipulation::check_chamber_temperature(DynamicPrintConfig* config)
{
    const static std::map<std::string, int>recommend_temp_map = {
        {"PLA",45},
        {"PLA-CF",45},
        {"PVA",45},
        {"TPU",50},
        {"PETG",55},
        {"PCTG",55},
        {"PETG-CF",55}
    };
   bool support_chamber_temp_control=GUI::wxGetApp().preset_bundle->printers.get_selected_preset().config.opt_bool("support_chamber_temp_control");
    if (support_chamber_temp_control&&config->has("chamber_temperature")) {
        std::string filament_type = config->option<ConfigOptionStrings>("filament_type")->get_at(0);
        auto iter = recommend_temp_map.find(filament_type);
        if (iter!=recommend_temp_map.end()) {
            if (iter->second < config->option<ConfigOptionInts>("chamber_temperature")->get_at(0)) {
                wxString msg_text = wxString::Format(_L("Current chamber temperature is higher than the material's safe temperature, this may result in material softening and clogging. "
                                                        "The maximum safe temperature for the material is %d"), iter->second);
                MessageDialog dialog(m_msg_dlg_parent, msg_text, "", wxICON_WARNING | wxOK);
                is_msg_dlg_already_exist = true;
                dialog.ShowModal();
                is_msg_dlg_already_exist = false;
            }
        }
    }
}

void ConfigManipulation::check_chamber_minimal_temperature(DynamicPrintConfig* config)
{
    // Orca: the minimal chamber temperature is a "start printing" threshold that is passed to the
    // print start macro. It must not exceed the target chamber temperature, otherwise the macro
    // could wait forever for a temperature the heater is never asked to reach.
    if (config->has("chamber_minimal_temperature") && config->has("chamber_temperature")) {
        const int chamber_min_temp    = config->option<ConfigOptionInts>("chamber_minimal_temperature")->get_at(0);
        const int chamber_target_temp = config->option<ConfigOptionInts>("chamber_temperature")->get_at(0);
        if (chamber_min_temp > chamber_target_temp) {
            wxString msg_text = wxString::Format(_L("The minimal chamber temperature (%d℃) is higher than the target chamber temperature (%d℃). "
                                                    "The minimal value is the threshold at which printing starts while the chamber keeps heating toward the target, "
                                                    "so it should not exceed it. It will be clamped to the target."),
                                                 chamber_min_temp, chamber_target_temp);
            MessageDialog dialog(m_msg_dlg_parent, msg_text, "", wxICON_WARNING | wxOK);
            DynamicPrintConfig new_conf = *config;
            is_msg_dlg_already_exist    = true;
            dialog.ShowModal();
            new_conf.set_key_value("chamber_minimal_temperature", new ConfigOptionInts({chamber_target_temp}));
            apply(config, &new_conf);
            is_msg_dlg_already_exist = false;
        }
    }
}

// Orca (#14369): the layer height limits of the edited printer preset; a multi-nozzle printer is bounded by its
// smallest minimum and its largest maximum. Per-nozzle process P2 (D9): with mixed nozzle sizes, by the limits of
// the smallest nozzle the current plate prints with (layer_height_limits_for_nozzles).
void ConfigManipulation::layer_height_limits(double& min_layer_height, double& max_layer_height, wxString* rack_nozzle) const
{
    PresetBundle*             bundle         = GUI::wxGetApp().preset_bundle;
    // Owner report 2026-12-01 (H2D 0.8 + 0.2 on a 0.4 printer preset): the nozzle sizes of this project (nozzle_diameter_override)
    // and the limits that come with them, not the printer preset's uniform 0.4. The plate is held to the finest nozzle it prints
    // with; the bigger nozzles merge whole layers into slabs inside their own ranges (Print::validate warns where they cannot).
    const DynamicPrintConfig  printer_config = bundle->printer_config_with_project_sizes();
    std::vector<size_t>       used_nozzles;
    Plater*                   plater         = GUI::wxGetApp().plater();
    PartPlate*                plate          = plater != nullptr ? plater->get_partplate_list().get_curr_plate() : nullptr;
    if (plate != nullptr && has_mixed_nozzle_diameters(printer_config)) {
        const std::vector<size_t> filament_nozzles = bundle->filament_nozzles();
        for (int filament : plate->get_extruders())
            if (filament >= 1 && size_t(filament) <= filament_nozzles.size())
                used_nozzles.push_back(filament_nozzles[size_t(filament - 1)]);
    }
    layer_height_limits_for_nozzles(printer_config, used_nozzles, min_layer_height, max_layer_height);
    if (rack_nozzle != nullptr)
        rack_nozzle->clear();
    // H3C rack (owner hand test 2026-11-16): the plate's layer height is what the finest nozzle in use prints, and a rack
    // slot of another size than the mounted nozzle has no limits in the printer preset. Held to that nozzle's window, as a
    // printer of that nozzle size is held to its preset's. Not while a nozzle's own process is shown (its own layer height).
    if (plate != nullptr && bundle->nozzle_tool_view() < 0) {
        std::vector<unsigned int> used_filaments;
        for (int filament : plate->get_extruders())
            if (filament >= 1)
                used_filaments.push_back(unsigned(filament));
        PrintConfig full;
        full.apply(bundle->full_config(), true);
        RackLayerHeightLimit limit;
        if (rack_nozzle_layer_height_limits(full, used_filaments, limit)) {
            min_layer_height = limit.min_height;
            max_layer_height = limit.max_height;
            if (rack_nozzle != nullptr)
                *rack_nozzle = wxString::Format(_L("the %g mm rack nozzle of filament %u"), limit.nozzle_diameter, limit.filament_id);
        }
    }
}

ConfigManipulation::LayerHeightCheck ConfigManipulation::classify_layer_height(double value, double min_limit, double max_limit)
{
    if (min_limit > EPSILON && value < EPSILON)
        return LayerHeightCheck::Zero;
    if (max_limit > EPSILON && value > max_limit + EPSILON)
        return LayerHeightCheck::TooHigh;
    if (min_limit > EPSILON && value < min_limit - EPSILON)
        return LayerHeightCheck::TooLow;
    return LayerHeightCheck::InRange;
}

// Returns true when the value was changed here. opt_key is "layer_height" or, for the first layer,
// "initial_layer_print_height": both are held to the same printer limits and answer "Ignore" the same way.
bool ConfigManipulation::check_layer_height(DynamicPrintConfig* config, const std::string& opt_key)
{
    double   min_layer_height = 0., max_layer_height = 0.;
    wxString rack_nozzle;
    layer_height_limits(min_layer_height, max_layer_height, &rack_nozzle);
    const bool   is_initial   = opt_key == "initial_layer_print_height";
    const double layer_height = config->opt_float(opt_key);

    switch (classify_layer_height(layer_height, min_layer_height, max_layer_height)) {
    case LayerHeightCheck::Zero: {
        const wxString msg_text = wxString::Format(is_initial ? _L("Initial layer height is too small. It will be set to the minimum (%g mm).") :
                                                                _L("Layer height is too small. It will be set to the minimum (%g mm)."),
                                                   min_layer_height);
        MessageDialog dialog(wxGetApp().plater(), msg_text, "", wxICON_WARNING | wxOK);
        dialog.SetButtonLabel(wxID_OK, _L("OK"));
        is_msg_dlg_already_exist = true;
        dialog.ShowModal();
        is_msg_dlg_already_exist = false;
        DynamicPrintConfig new_conf = *config;
        new_conf.set_key_value(opt_key, new ConfigOptionFloat(min_layer_height));
        apply(config, &new_conf);
        return true;
    }
    case LayerHeightCheck::TooHigh: return layer_height_out_of_range_dialog(config, max_layer_height, opt_key, rack_nozzle);
    case LayerHeightCheck::TooLow:  return layer_height_out_of_range_dialog(config, min_layer_height, opt_key, rack_nozzle);
    default: return false;
    }
}

// "Ignore" keeps the value as the user typed it; update_print_fff_config() no longer clamps it behind the dialog.
bool ConfigManipulation::layer_height_out_of_range_dialog(DynamicPrintConfig* config, double clamp_to, const std::string& opt_key,
                                                          const wxString& rack_nozzle)
{
    wxString msg_text;
    if (!rack_nozzle.empty())
        // H3C rack: the limit is the finest rack nozzle's, which the printer preset does not list.
        msg_text = wxString::Format(opt_key == "initial_layer_print_height" ?
                                        _L("Initial layer height is outside what %s can print, this may cause printing quality issues.") :
                                        _L("Layer height is outside what %s can print, this may cause printing quality issues."),
                                    rack_nozzle);
    else
        msg_text = opt_key == "initial_layer_print_height" ?
        _(L("Initial layer height is outside the limits set in Printer Settings -> Extruder -> Layer height limits, "
            "this may cause printing quality issues.")) :
        _(L("Layer height is outside the limits set in Printer Settings -> Extruder -> Layer height limits, "
            "this may cause printing quality issues."));
    msg_text += "\n\n" + wxString::Format(_L("Adjust it to the limit (%g mm) automatically?"), clamp_to);
    MessageDialog dialog(wxGetApp().plater(), msg_text, "", wxICON_WARNING | wxYES | wxNO);
    dialog.SetButtonLabel(wxID_YES, _L("Adjust"));
    dialog.SetButtonLabel(wxID_NO, _L("Ignore"));
    is_msg_dlg_already_exist = true;
    const bool adjust = dialog.ShowModal() == wxID_YES;
    if (adjust) {
        DynamicPrintConfig new_conf = *config;
        new_conf.set_key_value(opt_key, new ConfigOptionFloat(clamp_to));
        apply(config, &new_conf);
    }
    is_msg_dlg_already_exist = false;
    return adjust;
}

void ConfigManipulation::update_print_fff_config(DynamicPrintConfig* config, const bool is_global_config, const bool is_plate_config)
{
    // #ys_FIXME_to_delete
    //! Temporary workaround for the correct updates of the TextCtrl (like "layer_height"):
    // KillFocus() for the wxSpinCtrl use CallAfter function. So,
    // to except the duplicate call of the update() after dialog->ShowModal(),
    // let check if this process is already started.
    if (is_msg_dlg_already_exist)
        return;

    bool is_object_config = (!is_global_config && !is_plate_config);

    // layer_height shouldn't be equal to zero
    auto layer_height = config->opt_float("layer_height");
    if (layer_height < EPSILON)
    {
        const wxString msg_text = _(L("Too small layer height.\nReset to 0.2."));
        MessageDialog dialog(m_msg_dlg_parent, msg_text, "", wxICON_WARNING | wxOK);
        DynamicPrintConfig new_conf = *config;
        is_msg_dlg_already_exist = true;
        dialog.ShowModal();
        new_conf.set_key_value("layer_height", new ConfigOptionFloat(0.2));
        apply(config, &new_conf);
        is_msg_dlg_already_exist = false;
    }

    // Orca (#14369): the "layer height above the printer limit" prompt moved to check_layer_height(), which runs when the
    // layer height is edited. Clamping it here as well undid the "Ignore" answer on the next config update.

    //BBS: ironing_spacing shouldn't be too small or equal to zero
    if (config->opt_float("ironing_spacing") < IRONING_SPACING_MIN)
    {
        const wxString msg_text = _(L("Too small ironing spacing.\nReset to 0.1."));
        MessageDialog dialog(nullptr, msg_text, "", wxICON_WARNING | wxOK);
        DynamicPrintConfig new_conf = *config;
        is_msg_dlg_already_exist = true;
        dialog.ShowModal();
        new_conf.set_key_value("ironing_spacing", new ConfigOptionFloat(0.1));
        apply(config, &new_conf);
        is_msg_dlg_already_exist = false;
    }
    if (config->opt_float("support_ironing_spacing") < IRONING_SPACING_MIN)
    {
        const wxString msg_text = _(L("Too small ironing spacing.\nReset to 0.1."));
        MessageDialog dialog(nullptr, msg_text, "", wxICON_WARNING | wxOK);
        DynamicPrintConfig new_conf = *config;
        is_msg_dlg_already_exist = true;
        dialog.ShowModal();
        new_conf.set_key_value("support_ironing_spacing", new ConfigOptionFloat(0.1));
        apply(config, &new_conf);
        is_msg_dlg_already_exist = false;
    }

    if (config->option<ConfigOptionFloat>("initial_layer_print_height")->value < EPSILON)
    {
        const wxString msg_text = _(L("Zero initial layer height is invalid.\n\nThe first layer height will be reset to 0.2."));
        MessageDialog dialog(m_msg_dlg_parent, msg_text, "", wxICON_WARNING | wxOK);
        DynamicPrintConfig new_conf = *config;
        is_msg_dlg_already_exist = true;
        dialog.ShowModal();
        new_conf.set_key_value("initial_layer_print_height", new ConfigOptionFloat(0.2));
        apply(config, &new_conf);
        is_msg_dlg_already_exist = false;
    }

    if (abs(config->option<ConfigOptionFloat>("xy_hole_compensation")->value) > 2)
    {
        const wxString msg_text = _(L("This setting is only used for model size tunning with small value in some cases.\n"
                                      "For example, when model size has small error and hard to be assembled.\n"
                                      "For large size tuning, please use model scale function.\n\n"
                                      "The value will be reset to 0."));
        MessageDialog dialog(m_msg_dlg_parent, msg_text, "", wxICON_WARNING | wxOK);
        DynamicPrintConfig new_conf = *config;
        is_msg_dlg_already_exist = true;
        dialog.ShowModal();
        new_conf.set_key_value("xy_hole_compensation", new ConfigOptionFloat(0));
        apply(config, &new_conf);
        is_msg_dlg_already_exist = false;
    }

    if (abs(config->option<ConfigOptionFloat>("xy_contour_compensation")->value) > 2)
    {
        const wxString msg_text = _(L("This setting is only used for model size tunning with small value in some cases.\n"
                                      "For example, when model size has small error and hard to be assembled.\n"
                                      "For large size tuning, please use model scale function.\n\n"
                                      "The value will be reset to 0."));
        MessageDialog dialog(m_msg_dlg_parent, msg_text, "", wxICON_WARNING | wxOK);
        DynamicPrintConfig new_conf = *config;
        is_msg_dlg_already_exist = true;
        dialog.ShowModal();
        new_conf.set_key_value("xy_contour_compensation", new ConfigOptionFloat(0));
        apply(config, &new_conf);
        is_msg_dlg_already_exist = false;
    }

    // Bambu Studio 2.9.1 (ConfigManipulation.cpp:410-417): the auto circle compensation replaces the fixed
    // X-Y hole / contour compensation, so switching it on clears them.
    if (config->has("enable_circle_compensation") && config->opt_bool("enable_circle_compensation") &&
        (config->opt_float("xy_hole_compensation") != 0. || config->opt_float("xy_contour_compensation") != 0.)) {
        DynamicPrintConfig new_conf = *config;
        is_msg_dlg_already_exist    = true;
        new_conf.set_key_value("xy_contour_compensation", new ConfigOptionFloat(0));
        new_conf.set_key_value("xy_hole_compensation", new ConfigOptionFloat(0));
        apply(config, &new_conf);
        is_msg_dlg_already_exist = false;
    }

    if (config->option<ConfigOptionFloat>("elefant_foot_compensation")->value > 1)
    {
        const wxString msg_text = _(L("Too large elephant foot compensation is unreasonable.\n"
                                      "If really have serious elephant foot effect, please check other settings.\n"
                                      "For example, whether bed temperature is too high.\n\n"
                                      "The value will be reset to 0."));
        MessageDialog dialog(m_msg_dlg_parent, msg_text, "", wxICON_WARNING | wxOK);
        DynamicPrintConfig new_conf = *config;
        is_msg_dlg_already_exist = true;
        dialog.ShowModal();
        new_conf.set_key_value("elefant_foot_compensation", new ConfigOptionFloat(0));
        apply(config, &new_conf);
        is_msg_dlg_already_exist = false;
    }

    double sparse_infill_density = config->option<ConfigOptionPercent>("sparse_infill_density")->value;
    int    fill_multiline        = config->option<ConfigOptionInt>("fill_multiline")->value;
    auto timelapse_type = config->opt_enum<TimelapseType>("timelapse_type");

    if (!is_plate_config &&
        config->opt_bool("spiral_mode") &&
        ! (config->opt_int("wall_loops") == 1 &&
           config->opt_int("top_shell_layers") == 0 &&
           sparse_infill_density == 0 &&
           ! config->opt_bool("enable_support") &&
           config->opt_int("enforce_support_layers") == 0 &&
           ! config->opt_bool("detect_thin_wall") &&
           // EdgeSlicer: Fine detail detects thin walls on Classic, which open the spiral's single wall.
           (! config->has("fine_detail") || config->opt_enum<FineDetailLevel>("fine_detail") == FineDetailLevel::Off) &&
           ! config->opt_bool("overhang_reverse") &&
           // Side stabilizers are support-role layers a vase cannot carry (Print::validate rejects them).
           (! config->has("stabilizer_supports") || config->opt_enum<StabilizerMode>("stabilizer_supports") == smOff) &&
           (! config->has("support_fins") || config->opt_enum<SupportFinsMode>("support_fins") == sfmOff) &&
            config->opt_enum<WallDirection>("wall_direction") == WallDirection::Auto &&
            config->opt_enum<TimelapseType>("timelapse_type") == TimelapseType::tlTraditional))
    {
        DynamicPrintConfig new_conf = *config;
        auto answer = show_spiral_mode_settings_dialog(is_object_config);
        bool support = true;
        if (answer == wxID_YES) {
            new_conf.set_key_value("wall_loops", new ConfigOptionInt(1));
            new_conf.set_key_value("top_shell_layers", new ConfigOptionInt(0));
            new_conf.set_key_value("sparse_infill_density", new ConfigOptionPercent(0));
            new_conf.set_key_value("enable_support", new ConfigOptionBool(false));
            new_conf.set_key_value("enforce_support_layers", new ConfigOptionInt(0));
            new_conf.set_key_value("detect_thin_wall", new ConfigOptionBool(false));
            if (new_conf.has("fine_detail"))
                new_conf.set_key_value("fine_detail", new ConfigOptionEnum<FineDetailLevel>(FineDetailLevel::Off));
            new_conf.set_key_value("overhang_reverse", new ConfigOptionBool(false));
            if (new_conf.has("stabilizer_supports"))
                new_conf.set_key_value("stabilizer_supports", new ConfigOptionEnum<StabilizerMode>(smOff));
            if (new_conf.has("support_fins"))
                new_conf.set_key_value("support_fins", new ConfigOptionEnum<SupportFinsMode>(sfmOff));
            new_conf.set_key_value("wall_direction", new ConfigOptionEnum<WallDirection>(WallDirection::Auto));
            new_conf.set_key_value("timelapse_type", new ConfigOptionEnum<TimelapseType>(tlTraditional));
            sparse_infill_density = 0;
            timelapse_type = TimelapseType::tlTraditional;
            support = false;
        }
        else {
            new_conf.set_key_value("spiral_mode", new ConfigOptionBool(false));
        }
        apply(config, &new_conf);
        is_msg_dlg_already_exist = false;
    }

    if (config->opt_bool("alternate_extra_wall") &&
        (config->opt_enum<EnsureVerticalShellThickness>("ensure_vertical_shell_thickness") == evstAll)) {
        wxString msg_text = _(L("Alternate extra wall does't work well when ensure vertical shell thickness is set to All."));

        if (is_global_config)
            msg_text += "\n\n" + _(L("Change these settings automatically?\n"
                                     "Yes - Change ensure vertical shell thickness to Moderate and enable alternate extra wall\n"
                                     "No  - Don't use alternate extra wall"));

        MessageDialog dialog(m_msg_dlg_parent, msg_text, "",
                               wxICON_WARNING | (is_global_config ? wxYES | wxNO : wxOK));
        DynamicPrintConfig new_conf = *config;
        auto answer = dialog.ShowModal();
        if (!is_global_config || answer == wxID_YES) {
            new_conf.set_key_value("ensure_vertical_shell_thickness", new ConfigOptionEnum<EnsureVerticalShellThickness>(evstModerate));
            new_conf.set_key_value("alternate_extra_wall", new ConfigOptionBool(true));
        }
        else {
            new_conf.set_key_value("ensure_vertical_shell_thickness", new ConfigOptionEnum<EnsureVerticalShellThickness>(evstAll));
            new_conf.set_key_value("alternate_extra_wall", new ConfigOptionBool(false));
        }
        apply(config, &new_conf);
    }

    // BBS
    int filament_cnt = wxGetApp().preset_bundle->filament_presets.size();
#if 0
    bool has_wipe_tower = filament_cnt > 1 && config->opt_bool("enable_prime_tower");
    if (has_wipe_tower && (config->opt_bool("adaptive_layer_height") || config->opt_bool("independent_support_layer_height"))) {
        wxString msg_text;
        if (config->opt_bool("adaptive_layer_height") && config->opt_bool("independent_support_layer_height")) {
            msg_text = _(L("Prime tower does not work when Adaptive Layer Height or Independent Support Layer Height is on.\n"
                "Which do you want to keep?\n"
                "YES - Keep Prime Tower\n"
                "NO  - Keep Adaptive Layer Height and Independent Support Layer Height"));
        }
        else if (config->opt_bool("adaptive_layer_height")) {
            msg_text = _(L("Prime tower does not work when Adaptive Layer Height is on.\n"
                "Which do you want to keep?\n"
                "YES - Keep Prime Tower\n"
                "NO  - Keep Adaptive Layer Height"));
        }
        else {
            msg_text = _(L("Prime tower does not work when Independent Support Layer Height is on.\n"
                "Which do you want to keep?\n"
                "YES - Keep Prime Tower\n"
                "NO  - Keep Independent Support Layer Height"));
        }

        MessageDialog dialog(m_msg_dlg_parent, msg_text, "", wxICON_WARNING | wxYES | wxNO);
        is_msg_dlg_already_exist = true;
        auto answer = dialog.ShowModal();

        DynamicPrintConfig new_conf = *config;
        if (answer == wxID_YES) {
            if (config->opt_bool("adaptive_layer_height"))
                 new_conf.set_key_value("adaptive_layer_height", new ConfigOptionBool(false));

            if (config->opt_bool("independent_support_layer_height"))
                new_conf.set_key_value("independent_support_layer_height", new ConfigOptionBool(false));
        }
        else
            new_conf.set_key_value("enable_prime_tower", new ConfigOptionBool(false));

        apply(config, &new_conf);
        is_msg_dlg_already_exist = false;
    }

    // BBS
    if (has_wipe_tower && config->opt_bool("enable_support") && !config->opt_bool("independent_support_layer_height")) {
        double top_gap_raw = config->opt_float("support_top_z_distance");
        //double bottom_gap_raw = config->opt_float("support_bottom_z_distance");
        double top_gap = std::round(top_gap_raw / layer_height) * layer_height;
        //double bottom_gap = std::round(bottom_gap_raw / layer_height) * layer_height;
        if (top_gap != top_gap_raw /* || bottom_gap != bottom_gap_raw*/) {
            DynamicPrintConfig new_conf = *config;
            new_conf.set_key_value("support_top_z_distance", new ConfigOptionFloat(top_gap));
            //new_conf.set_key_value("support_bottom_z_distance", new ConfigOptionFloat(bottom_gap));
            apply(config, &new_conf);

            //wxMessageBox(_L("Support top/bottom Z distance is automatically changed to multiple of layer height."));
        }
    }
#endif

    // A cone wall is a WipeTower2 feature: the Bambu Lab tower generator (like Bambu Studio's) only
    // knows rectangle and rib walls and would print a cone as a rectangle. Say so instead of letting
    // the choice look honoured.
    // Orca #12781: the same holds for a non-Bambu printer set to the Type 1 tower.
    const bool wipe_tower_type1 = is_BBL_Printer ||
        (wxGetApp().preset_bundle != nullptr &&
         resolve_wipe_tower_type(wxGetApp().preset_bundle->printers.get_edited_preset().config) == WipeTowerType::Type1);
    if (wipe_tower_type1 && is_global_config && config->has("wipe_tower_wall_type") &&
        config->opt_enum<WipeTowerWallType>("wipe_tower_wall_type") == WipeTowerWallType::wtwCone) {
        const wxString msg_text = is_BBL_Printer ?
            _(L("Bambu Lab printers do not support a cone prime tower wall.\nReset to Rectangle.")) :
            _(L("The Type 1 wipe tower does not support a cone prime tower wall.\nReset to Rectangle."));
        MessageDialog dialog(m_msg_dlg_parent, msg_text, "", wxICON_WARNING | wxOK);
        DynamicPrintConfig new_conf = *config;
        is_msg_dlg_already_exist = true;
        dialog.ShowModal();
        new_conf.set_key_value("wipe_tower_wall_type", new ConfigOptionEnum<WipeTowerWallType>(WipeTowerWallType::wtwRectangle));
        apply(config, &new_conf);
        is_msg_dlg_already_exist = false;
    }

    // Check "enable_support" and "overhangs" relations only on global settings level
    if (is_global_config && config->opt_bool("enable_support")) {
        // Ask only once.
        if (!m_support_material_overhangs_queried) {
            m_support_material_overhangs_queried = true;
            if (!config->opt_bool("detect_overhang_wall")/* != 1*/) {
                //BBS: detect_overhang_wall is setting in develop mode. Enable it directly.
                DynamicPrintConfig new_conf = *config;
                new_conf.set_key_value("detect_overhang_wall", new ConfigOptionBool(true));
                apply(config, &new_conf);
            }
        }
    }
    else {
        m_support_material_overhangs_queried = false;
    }

    if (config->opt_bool("enable_support")) {
        auto   support_type = config->opt_enum<SupportType>("support_type");
        auto   support_style = config->opt_enum<SupportMaterialStyle>("support_style");
        std::set<int> enum_set_normal = { smsDefault, smsGrid, smsSnug };
        std::set<int> enum_set_tree   = { smsDefault, smsTreeSlim, smsTreeStrong, smsTreeHybrid, smsTreeOrganic };
        auto &           set             = is_tree(support_type) ? enum_set_tree : enum_set_normal;
        // Ultra: leave a style alone that the saved preset itself stores (e.g. a tree style under
        // Normal support in an older user preset). Resetting it here made the preset dirty the moment
        // it was loaded, and "revert" could never clear it: the revert wrote the stored value back and
        // this reset it again. The slicer resolves such a style exactly like Default (SupportMaterial:
        // a tree style under normal support prints grid; TreeSupport: a normal style under tree prints
        // organic), and the combo box already shows Default for it.
        const ConfigOption *reference_style = m_reference_config != nullptr ? m_reference_config->option("support_style") : nullptr;
        const bool          preset_stores_it = reference_style != nullptr && reference_style->getInt() == int(support_style);
        if (set.find(support_style) == set.end() && !preset_stores_it) {
            DynamicPrintConfig new_conf = *config;
            new_conf.set_key_value("support_style", new ConfigOptionEnum<SupportMaterialStyle>(smsDefault));
            apply(config, &new_conf);
        }
    }

    // BBS
    // Orca #17655: the brim filament is a physical tool as well; a slot above the physical count is reset.
    static const char* keys[] = { "support_filament", "support_interface_filament", "brim_filament_id", "obj_override_filament"};
    for (int i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        std::string key = std::string(keys[i]);
        auto* opt = dynamic_cast<ConfigOptionInt*>(config->option(key, false));
        if (opt != nullptr) {
            if (opt->getInt() > filament_cnt) {
                DynamicPrintConfig new_conf = *config;
                new_conf.set_key_value(key, new ConfigOptionInt(0));
                apply(config, &new_conf);
            }
        }
    }

    if (config->opt_enum<SeamScarfType>("seam_slope_type") != SeamScarfType::None &&
        config->get_abs_value("seam_slope_start_height") >= layer_height) {
        const wxString     msg_text = _(L("seam_slope_start_height need to be smaller than layer_height.\nReset to 0."));
        MessageDialog      dialog(m_msg_dlg_parent, msg_text, "", wxICON_WARNING | wxOK);
        DynamicPrintConfig new_conf = *config;
        is_msg_dlg_already_exist    = true;
        dialog.ShowModal();
        new_conf.set_key_value("seam_slope_start_height", new ConfigOptionFloatOrPercent(0, false));
        apply(config, &new_conf);
        is_msg_dlg_already_exist = false;
    }

    // layer_height shouldn't be equal to zero
    float skin_depth = config->opt_float("skin_infill_depth");
    if (config->opt_float("infill_lock_depth") > skin_depth) {
        const wxString     msg_text = _(L("Lock depth should smaller than skin depth.\nReset to 50% of skin depth."));
        MessageDialog      dialog(m_msg_dlg_parent, msg_text, "", wxICON_WARNING | wxOK);
        DynamicPrintConfig new_conf = *config;
        is_msg_dlg_already_exist    = true;
        dialog.ShowModal();
        new_conf.set_key_value("infill_lock_depth", new ConfigOptionFloat(skin_depth / 2));
        apply(config, &new_conf);
        is_msg_dlg_already_exist = false;
    }
    
    bool have_arachne = config->opt_enum<PerimeterGeneratorType>("wall_generator") == PerimeterGeneratorType::Arachne;

    // Ultra: offset layers has strict prerequisites (equal first/layer height, matching
    // top-surface/outer-wall line widths, no spiral mode). Both wall generators produce it now,
    // so the wall generator is no longer one of them.
    // docs/superpowers/specs/2026-09-06-offset-layers-classic.md
    if (!is_plate_config && config->opt_bool("offset_layers") &&
        (std::abs(config->opt_float("initial_layer_print_height") - config->opt_float("layer_height")) > EPSILON ||
         !(*config->option<ConfigOptionFloatOrPercent>("top_surface_line_width") == *config->option<ConfigOptionFloatOrPercent>("outer_wall_line_width")) ||
         config->opt_bool("spiral_mode"))) {
        wxString msg_text = _(L("Offset layers is experimental and requires: first layer height equal to layer height, "
                                "top surface line width equal to outer wall line width, and spiral mode off."));
        msg_text += "\n\n" + _(L("Change these settings automatically?\n"
                                 "Yes - Adjust the settings and enable offset layers\n"
                                 "No  - Keep the settings and disable offset layers"));
        MessageDialog dialog(m_msg_dlg_parent, msg_text, "", wxICON_WARNING | wxYES | wxNO);
        DynamicPrintConfig new_conf = *config;
        is_msg_dlg_already_exist = true;
        auto answer = dialog.ShowModal();
        if (answer == wxID_YES) {
            new_conf.set_key_value("initial_layer_print_height", config->option<ConfigOptionFloat>("layer_height")->clone());
            new_conf.set_key_value("top_surface_line_width", config->option<ConfigOptionFloatOrPercent>("outer_wall_line_width")->clone());
            new_conf.set_key_value("spiral_mode", new ConfigOptionBool(false));
        } else {
            new_conf.set_key_value("offset_layers", new ConfigOptionBool(false));
        }
        apply(config, &new_conf);
        is_msg_dlg_already_exist = false;
    }

    if (config->opt_enum<FuzzySkinMode>("fuzzy_skin_mode") != FuzzySkinMode::Displacement && !have_arachne) {
        wxString msg_text = _(L("Both [Extrusion] and [Combined] modes of Fuzzy Skin require the Arachne Wall Generator to be enabled."));
        msg_text += "\n\n" + _(L("Change these settings automatically?\n"
                                    "Yes - Enable Arachne Wall Generator\n"
                                    "No  - Disable Arachne Wall Generator and set [Displacement] mode of the Fuzzy Skin"));
        MessageDialog dialog(m_msg_dlg_parent, msg_text, "", wxICON_WARNING | wxYES | wxNO);
        DynamicPrintConfig new_conf = *config;
        is_msg_dlg_already_exist = true;
        auto answer = dialog.ShowModal();
        if (answer == wxID_YES)
            new_conf.set_key_value("wall_generator", new ConfigOptionEnum<PerimeterGeneratorType>(PerimeterGeneratorType::Arachne));
        else 
            new_conf.set_key_value("fuzzy_skin_mode", new ConfigOptionEnum<FuzzySkinMode>(FuzzySkinMode::Displacement));
        apply(config, &new_conf);
        is_msg_dlg_already_exist = false;
    }
}

void ConfigManipulation::apply_null_fff_config(DynamicPrintConfig *config, std::vector<std::string> const &keys, std::map<ObjectBase *, ModelConfig *> const &configs)
{
    for (auto &k : keys) {
        if (/*k == "adaptive_layer_height" || */ k == "independent_support_layer_height" || k == "enable_support" ||
            k == "detect_thin_wall")
            config->set_key_value(k, new ConfigOptionBool(true));
        else if (k == "wall_loops")
            config->set_key_value(k, new ConfigOptionInt(0));
        else if (k == "top_shell_layers" || k == "enforce_support_layers")
            config->set_key_value(k, new ConfigOptionInt(1));
        else if (k == "sparse_infill_density") {
            double v = config->option<ConfigOptionPercent>(k)->value;
            for (auto &c : configs) {
                auto o = c.second->get().option<ConfigOptionPercent>(k);
                if (o && o->value > v) v = o->value;
            }
            config->set_key_value(k, new ConfigOptionPercent(v)); // sparse_infill_pattern
        }
        else if (k == "detect_overhang_wall")
            config->set_key_value(k, new ConfigOptionBool(false));
        else if (k == "sparse_infill_pattern")
            config->set_key_value(k, new ConfigOptionEnum<InfillPattern>(ipGrid));
    }
}

void ConfigManipulation::toggle_consistent_layer_time_infill(const DynamicPrintConfig *config)
{
    static const char *lines_key = "consistent_layer_time_infill_lines_max", *density_key = "consistent_layer_time_infill_density_max";
    if (!config->has(lines_key) || !config->has(density_key) || !config->has("sparse_infill_pattern"))
        return;
    const bool mode = config->has("consistent_layer_time") && config->opt_bool("consistent_layer_time");
    toggle_line(lines_key, mode);
    toggle_line(density_key, mode);
    if (!mode)
        return;
    // Greyed by the slicer's own rule. An object, part or height range with another pattern keeps the field usable: the
    // fields exist on the Process page only.
    std::vector<const DynamicPrintConfig *> plates;
    Plater *plater = wxGetApp().plater();
    if (plater != nullptr)
        for (PartPlate *plate : plater->get_partplate_list().get_plate_list())
            plates.push_back(plate->config());
    const ConsistentLayerTimeInfillBlocks blocks =
        consistent_layer_time_infill_page_blocks(*config, plater != nullptr ? &plater->model() : nullptr, plates);
    const InfillPattern pattern = config->opt_enum<InfillPattern>("sparse_infill_pattern");
    toggle_field(lines_key, blocks.lines == ConsistentLayerTimeInfillBlock::None);
    toggle_field(density_key, blocks.density == ConsistentLayerTimeInfillBlock::None);
    set_grey_note(lines_key, from_u8(consistent_layer_time_infill_field_note(blocks.lines, false, pattern)));
    set_grey_note(density_key, from_u8(consistent_layer_time_infill_field_note(blocks.density, true, pattern)));
}

void ConfigManipulation::toggle_print_fff_options(DynamicPrintConfig *config, const bool is_global_config, size_t flow_variant_index)
{
    PresetBundle *preset_bundle  = wxGetApp().preset_bundle;

    const GCodeFlavor gcflavor = preset_bundle->printers.get_edited_preset().config.option<ConfigOptionEnum<GCodeFlavor>>("gcode_flavor")->value;

    // Orca: use booleans to avoid repeated comparisons with enum values
    const bool gcf_is_marlin_firmware = gcflavor == GCodeFlavor::gcfMarlinFirmware;
    const bool gcf_is_klipper = gcflavor == GCodeFlavor::gcfKlipper;
    const bool bSEMM = preset_bundle->printers.get_edited_preset().config.opt_bool("single_extruder_multi_material");

    auto process_flow_float = [config, flow_variant_index](const char *key, double fallback) {
        const auto *option = config->option<ConfigOptionFloats>(key);
        if (option == nullptr || option->values.empty())
            return fallback;
        return option->get_at(std::min(flow_variant_index, option->values.size() - 1));
    };

    bool have_volumetric_extrusion_rate_slope = process_flow_float("max_volumetric_extrusion_rate_slope", 0) > 0;
    float have_volumetric_extrusion_rate_slope_segment_length = process_flow_float("max_volumetric_extrusion_rate_slope_segment_length", 0);
    toggle_field("enable_arc_fitting", !have_volumetric_extrusion_rate_slope);
    toggle_line("max_volumetric_extrusion_rate_slope_segment_length", have_volumetric_extrusion_rate_slope);
    toggle_line("extrusion_rate_smoothing_external_perimeter_only", have_volumetric_extrusion_rate_slope);
    if(have_volumetric_extrusion_rate_slope) config->set_key_value("enable_arc_fitting", new ConfigOptionBool(false));
    if(have_volumetric_extrusion_rate_slope_segment_length < 0.5) {
        DynamicPrintConfig new_conf = *config;
        new_conf.set_key_value("max_volumetric_extrusion_rate_slope_segment_length", new ConfigOptionFloats { 1 });
        apply(config, &new_conf);
    }

    bool have_perimeters = config->opt_int("wall_loops") > 0;
    for (auto el : { "extra_perimeters_on_overhangs", "ensure_vertical_shell_thickness", "detect_thin_wall", "detect_overhang_wall",
        "seam_position", "staggered_inner_seams", "wall_sequence", "outer_wall_line_width",
        "inner_wall_speed", "outer_wall_speed", "small_perimeter_speed", "small_perimeter_threshold" })
        toggle_field(el, have_perimeters);
    toggle_line("first_layer_infill_first", config->opt_bool("is_infill_first"));

    // Part joints only steer the Aligned family (Aligned, Aligned back, Aligned left/right).
    const SeamPosition seam_pos = config->opt_enum<SeamPosition>("seam_position");
    toggle_field("seam_prefer_part_joints", have_perimeters && (seam_pos == spAligned || seam_pos == spAlignedBack ||
                                                                seam_pos == spLeft || seam_pos == spRight ||
                                                                seam_pos == spAlignedFront));

    bool have_infill = config->option<ConfigOptionPercent>("sparse_infill_density")->value > 0;
    // sparse_infill_filament uses the same logic as in Print::extruders()
    for (auto el : { "sparse_infill_pattern", "infill_combination", "fill_multiline","infill_direction",
                     "infill_complete_top",
        "minimum_sparse_infill_area", "infill_shift_step","sparse_infill_rotate_template","symmetric_infill_y_axis"})
        toggle_line(el, have_infill);

    // Orca: the concentric patterns follow the surface outline instead of crossing it, so there is
    // nothing for an infill anchor to attach to. Hide the anchor settings for them.
    {
        const InfillPattern anchor_pattern = config->opt_enum<InfillPattern>("sparse_infill_pattern");
        const bool have_infill_anchor = have_infill && anchor_pattern != ipConcentric && anchor_pattern != ipSpiralInset;
        toggle_line("infill_anchor", have_infill_anchor);
        toggle_line("infill_anchor_max", have_infill_anchor);
    }

    bool have_combined_infill = config->opt_bool("infill_combination") && have_infill;
    toggle_line("infill_combination_max_layer_height", have_combined_infill);

    // Infill patterns that support multiline infill.
    InfillPattern pattern = config->opt_enum<InfillPattern>("sparse_infill_pattern");
    bool          have_multiline_infill_pattern = pattern == ipGyroid || pattern == ipGrid || pattern == ipRectilinear || pattern == ipTpmsD || pattern == ipTpmsFK || pattern == ipCrossHatch || pattern == ipHoneycomb || pattern == ipLateralLattice || pattern == ipLateralHoneycomb ||
                                                  pattern == ipCubic || pattern == ipStars || pattern == ipAlignedRectilinear || pattern == ipLightning || pattern == ip3DHoneycomb || pattern == ipAdaptiveCubic || pattern == ipSupportCubic;

    // The sparse infill density is the surface density of the adaptive TPMS infill; at 100% the infill is solid.
    bool have_adaptive_infill_pattern = have_infill && config->option<ConfigOptionPercent>("sparse_infill_density")->value < 100 &&
                            is_adaptive_infill_pattern(pattern);
    toggle_line("adaptive_infill_mode", have_adaptive_infill_pattern);
    bool have_adaptive_infill = have_adaptive_infill_pattern && config->opt_enum<AdaptiveInfillMode>("adaptive_infill_mode") != AdaptiveInfillMode::Disabled;
    toggle_line("adaptive_infill_interior_density", have_adaptive_infill);
    toggle_line("adaptive_infill_gradient", have_adaptive_infill);

    const bool can_reinforce = have_infill && config->option<ConfigOptionPercent>("sparse_infill_density")->value < 100 &&
                               config->opt_int("top_shell_layers") > 0 &&
                               config->option<ConfigOptionPercent>("top_surface_density")->value > 0 &&
                               supports_under_top_infill(pattern, config->opt_enum<AdaptiveInfillMode>("adaptive_infill_mode"));
    toggle_field("under_top_infill_layers", can_reinforce);
    const bool reinforce = can_reinforce && config->opt_int("under_top_infill_layers") > 0;
    toggle_line("under_top_infill_density", reinforce);
    toggle_line("under_top_infill_scope", reinforce);
    toggle_line("under_top_infill_min_width", reinforce);

    // gyroid_optimized only applies when the sparse infill pattern is gyroid without adaptive density;
    // hide the whole line otherwise.
    toggle_line("gyroid_optimized", have_infill && pattern == ipGyroid && !have_adaptive_infill);
    // Orca: the strategy of the patterns whose lines cross.
    toggle_line("sparse_infill_strategy", have_infill && has_infill_strategy(pattern));
    toggle_line("sparse_infill_smooth_factor", is_smoothable_infill_pattern(pattern, config->opt_int("fill_multiline"),
                                                                            config->opt_enum<InfillStrategy>("sparse_infill_strategy")));

    // If there is infill, enable/disable fill_multiline according to whether the pattern supports multiline infill.
    if (have_infill) {
        toggle_field("fill_multiline", have_multiline_infill_pattern);
        // If the infill pattern does not support multiline fill_multiline is changed to 1.
        // Necessary when the pattern contains params.multiline (for example, triangles because they belong to the rectilinear class)
        if (!have_multiline_infill_pattern) {
            DynamicPrintConfig new_conf = *config;
            new_conf.set_key_value("fill_multiline", new ConfigOptionInt(1));
            apply(config, &new_conf);
        }
        // Hide infill anchor max if sparse_infill_pattern is not line or if sparse_infill_pattern is line but infill_anchor_max is 0.
        bool infill_anchor = config->opt_enum<InfillPattern>("sparse_infill_pattern") != ipLine;
        toggle_field("infill_anchor_max", infill_anchor);

        // Only allow configuration of open anchors if the anchoring is enabled.
        bool has_infill_anchors = infill_anchor && config->option<ConfigOptionFloatOrPercent>("infill_anchor_max")->value > 0;
        toggle_field("infill_anchor", has_infill_anchors);
    }

    //cross zag
    bool is_cross_zag = config->option<ConfigOptionEnum<InfillPattern>>("sparse_infill_pattern")->value == InfillPattern::ipCrossZag;
    bool is_locked_zig = config->option<ConfigOptionEnum<InfillPattern>>("sparse_infill_pattern")->value == InfillPattern::ipLockedZag;

    // Edge: like the other sparse infill settings, hidden with no sparse infill (have_infill above).
    toggle_line("infill_shift_step", have_infill && (is_cross_zag || is_locked_zig));
    
    for (auto el : { "skeleton_infill_density", "skin_infill_density", "infill_lock_depth", "skin_infill_depth","skin_infill_line_width", "skeleton_infill_line_width",
                     // Locked Zag per-band patterns and the contour-hugging skin switch: only
                     // meaningful while the sparse pattern IS Locked Zag.
                     "locked_skin_infill_pattern", "locked_skeleton_infill_pattern", "infill_instead_top_bottom_surfaces" })
        toggle_line(el, is_locked_zig);

    bool is_zig_zag = config->option<ConfigOptionEnum<InfillPattern>>("sparse_infill_pattern")->value == InfillPattern::ipZigZag;

    toggle_line("symmetric_infill_y_axis", have_infill && (is_zig_zag || is_cross_zag || is_locked_zig));

    bool is_3Dhoneycomb = config->option<ConfigOptionEnum<InfillPattern>>("sparse_infill_pattern")->value == InfillPattern::ip3DHoneycomb;
    toggle_line("infill_complete_top", have_infill && is_3Dhoneycomb);

    bool has_spiral_vase         = config->opt_bool("spiral_mode");
    toggle_line("spiral_mode_smooth", has_spiral_vase);
    toggle_line("spiral_mode_max_xy_smoothing", has_spiral_vase && config->opt_bool("spiral_mode_smooth"));
    toggle_line("spiral_starting_flow_ratio", has_spiral_vase);
    toggle_line("spiral_finishing_flow_ratio", has_spiral_vase);
    bool has_top_shell_layers = config->opt_int("top_shell_layers") > 0 || (has_spiral_vase && config->opt_int("bottom_shell_layers") > 1);
    bool has_top_shell    = has_top_shell_layers && config->option<ConfigOptionPercent>("top_surface_density")->value > 0;
    bool has_bottom_shell = config->opt_int("bottom_shell_layers") > 0;
    bool has_solid_infill = has_top_shell_layers || has_bottom_shell;
    toggle_field("top_surface_pattern", has_top_shell);
    // EdgeSlicer surface filaments: only meaningful when the skin is printed.
    toggle_field("top_surface_filament", has_top_shell);
    toggle_field("bottom_surface_filament", has_bottom_shell);
    // EdgeSlicer: the undertop pattern serves top surfaces below 100% density, 0% included, so it follows the
    // top shell layers rather than has_top_shell (which, since Orca #14929, also needs a top surface density > 0).
    toggle_field("undertop_surface_pattern", has_top_shell_layers);
    // Orca: undertop infill only applies when the top surface is not 100% dense and there is a solid layer under it
    toggle_line("undertop_surface_pattern",
                config->option<ConfigOptionPercent>("top_surface_density")->value < 100 && config->opt_int("top_shell_layers") > 2);
    toggle_field("bottom_surface_pattern", has_bottom_shell);
    toggle_field("top_surface_density", has_top_shell_layers);
    {
        const ResinWellMode wells = config->opt_enum<ResinWellMode>("resin_well_mode");
        toggle_field("resin_rim_layers", wells == ResinWellMode::LowerHighest || wells == ResinWellMode::LowerBackdrop || wells == ResinWellMode::LowerAll);
        toggle_field("resin_rim_wall_loops", wells != ResinWellMode::Off);
    }
    toggle_field("bottom_surface_density", has_bottom_shell);
    toggle_field("top_layer_direction", has_top_shell);
    toggle_field("bottom_layer_direction", has_bottom_shell);

    toggle_line("top_surface_expansion", has_top_shell);
    toggle_line("top_surface_expansion_margin", has_top_shell);
    bool has_top_surface_expansion = config->opt_float("top_surface_expansion") > 0;
    toggle_field("top_surface_expansion_margin", has_top_surface_expansion);
    toggle_line("top_surface_expansion_direction", has_top_shell);
    toggle_field("top_surface_expansion_direction", has_top_surface_expansion);

    toggle_line("bottom_surface_expansion", has_bottom_shell);
    toggle_line("bottom_surface_expansion_margin", has_bottom_shell);
    bool has_bottom_surface_expansion = config->opt_float("bottom_surface_expansion") > 0;
    toggle_field("bottom_surface_expansion_margin", has_bottom_surface_expansion);
    toggle_line("bottom_surface_expansion_direction", has_bottom_shell);
    toggle_field("bottom_surface_expansion_direction", has_bottom_surface_expansion);

    // Orca: Archimedean Chords and Octagram Spiral are the centered surface patterns that the
    // pattern-centering and separated-infill features act on.
    auto is_centered_pattern = [](InfillPattern p) {
        return p == InfillPattern::ipArchimedeanChords || p == InfillPattern::ipOctagramSpiral;
    };
    bool is_top_centered    = is_centered_pattern(config->option<ConfigOptionEnum<InfillPattern>>("top_surface_pattern")->value);
    bool is_bottom_centered = is_centered_pattern(config->option<ConfigOptionEnum<InfillPattern>>("bottom_surface_pattern")->value);
    bool has_centered_surface = (has_top_shell && is_top_centered) || (has_bottom_shell && is_bottom_centered);

    // Orca: center of surface pattern
    toggle_line("center_of_surface_pattern", has_centered_surface);

    // Orca: separate infills
    toggle_line("separated_infills", is_separable_infill_pattern(pattern));

    // Fill order is only meaningful for the center-based surface fill patterns; hide it otherwise.
    auto is_centered_fill = [](InfillPattern p) { return p == ipConcentric || p == ipContourConcentric || p == ipSpiralInset || p == ipArchimedeanChords || p == ipOctagramSpiral; };
    toggle_line("top_surface_fill_order", has_top_shell && is_centered_fill(config->opt_enum<InfillPattern>("top_surface_pattern")));
    toggle_line("bottom_surface_fill_order", has_bottom_shell && is_centered_fill(config->opt_enum<InfillPattern>("bottom_surface_pattern")));

    auto can_fill_globally = [config, &is_centered_fill](const char *pattern_key, const char *order_key) {
        const InfillPattern p = config->opt_enum<InfillPattern>(pattern_key);
        // Outward and Inward already print in a single sweep.
        return is_global_fill_pattern(p) && (! is_centered_fill(p) || config->opt_enum<SurfaceFillOrder>(order_key) == SurfaceFillOrder::Default);
    };
    toggle_line("top_surface_global_fill", has_top_shell && can_fill_globally("top_surface_pattern", "top_surface_fill_order"));
    toggle_line("bottom_surface_global_fill", has_bottom_shell && can_fill_globally("bottom_surface_pattern", "bottom_surface_fill_order"));

    const InfillPattern bridge_pattern = config->opt_enum<InfillPattern>("bridge_pattern");
    InfillPattern cantilever_pattern = config->opt_enum<InfillPattern>("cantilever_bridge_pattern");
    if (bridge_pattern == ipAuto || cantilever_pattern == ipSame)
        cantilever_pattern = bridge_pattern;
    toggle_line("cantilever_bridge_pattern", bridge_pattern != ipAuto);
    toggle_line("bridge_fill_order", is_centered_fill(bridge_pattern) || is_centered_fill(cantilever_pattern));
    toggle_line("bridge_global_fill", bridge_pattern == ipAuto || bridge_pattern == ipRectilinear || cantilever_pattern == ipRectilinear);
    auto can_be_wave = [](InfillPattern p) { return p == ipAuto || is_wave_pattern(p); };
    toggle_line("wave_bridge_speed", can_be_wave(bridge_pattern) || can_be_wave(cantilever_pattern));
    toggle_line("thick_wave_bridges", can_be_wave(bridge_pattern) || can_be_wave(cantilever_pattern));

    for (auto el : { "infill_direction", "sparse_infill_line_width", "gap_fill_target","filter_out_gap_fill","infill_wall_overlap",
        "sparse_infill_speed", "bridge_speed", "internal_bridge_speed", "bridge_angle", "internal_bridge_angle", "relative_bridge_angle", "bridge_expansion_extra",
        "solid_infill_direction", "solid_infill_rotate_template", "internal_solid_infill_pattern", "solid_infill_filament",
        })
        toggle_field(el, have_infill || has_solid_infill);

    toggle_field("top_shell_thickness", ! has_spiral_vase && has_top_shell_layers);
    // A spiral vase's solid bottom follows bottom_shell_thickness as any other bottom shell does
    // (PrintObject::spiral_vase_bottom_layers), so the field stays editable in vase mode (OrcaSlicer #11496).
    toggle_field("bottom_shell_thickness", has_bottom_shell);

    toggle_field("wall_direction", !has_spiral_vase);

    // Gap fill is newly allowed in between perimeter lines even for empty infill (see GH #1476).
    toggle_field("gap_infill_speed", have_perimeters);

    for (auto el : { "top_surface_line_width", "top_surface_speed" })
        toggle_field(el, has_top_shell);

    bool have_default_acceleration = process_flow_float("default_acceleration", 0) > 0;

    for (auto el : {"outer_wall_acceleration", "inner_wall_acceleration", "initial_layer_acceleration",
        "first_layer_travel_acceleration", "top_surface_acceleration", "travel_acceleration", "bridge_acceleration", "overhang_ramp_acceleration", "sparse_infill_acceleration", "internal_solid_infill_acceleration"})
        toggle_field(el, have_default_acceleration);

    // Marlin 2 plans with the junction deviation once the printer's machine value is above zero: the
    // junction deviation replaces the jerk settings, which go away.
    const bool junction_deviation_enabled =
        gcf_is_marlin_firmware &&
        [&]() {
            const auto *machine_jd = preset_bundle->printers.get_edited_preset().config.option<ConfigOptionFloats>("machine_max_junction_deviation");
            return machine_jd && !machine_jd->values.empty() && machine_jd->values.front() > 0.0;
        }();

    toggle_line("default_junction_deviation", gcf_is_marlin_firmware);
    toggle_field("default_junction_deviation", junction_deviation_enabled);
    toggle_field("default_jerk", !junction_deviation_enabled);

    const std::initializer_list<const char*> jerk_options = {
        "outer_wall_jerk", "inner_wall_jerk", "initial_layer_jerk",
        "first_layer_travel_jerk", "top_surface_jerk", "travel_jerk", "infill_jerk"
    };

    if (junction_deviation_enabled) {
        for (auto el : jerk_options)
            toggle_line(el, false);
    } else {
        const bool have_default_jerk = process_flow_float("default_jerk", 0) > 0;
        for (auto el : jerk_options) {
            toggle_line(el, true);
            toggle_field(el, have_default_jerk);
        }
    }

    bool have_skirt = config->opt_int("skirt_loops") > 0;
    toggle_field("skirt_height", have_skirt && config->opt_enum<DraftShield>("draft_shield") != dsEnabled);
    toggle_line("single_loop_draft_shield", have_skirt); // ORCA: Display one wall if skirt enabled
    for (auto el : {"skirt_type", "min_skirt_length", "skirt_distance", "skirt_start_angle", "skirt_speed", "draft_shield"})
        toggle_field(el, have_skirt);

    bool have_brim = (config->opt_enum<BrimType>("brim_type") != btNoBrim);
    toggle_field("brim_object_gap", have_brim);
    toggle_field("brim_use_efc_outline", have_brim);
    toggle_field("combine_brims", have_brim);
    bool have_brim_width = (config->opt_enum<BrimType>("brim_type") != btNoBrim) && config->opt_enum<BrimType>("brim_type") != btAutoBrim &&
                           config->opt_enum<BrimType>("brim_type") != btPainted;
    toggle_field("brim_width", have_brim_width);
    toggle_field("brim_flow_ratio", have_brim);
    toggle_field("brim_filament_id", have_brim);
    // wall_filament uses the same logic as in Print::extruders()
    toggle_field("wall_filament", have_perimeters || have_brim);
    toggle_field("outer_wall_filament", have_perimeters);

    const BrimType brim_type = config->opt_enum<BrimType>("brim_type");
    const bool have_auto_brim_ear = brim_type == btEar;
    const bool have_painted_brim_ear = brim_type == btPainted;
    set_option_label("brim_width", have_auto_brim_ear ? _L("Brim ear radius") : _L("Brim width"));
    const auto brim_width = config->opt_float("brim_width");
    // Automatic brim ear settings require a non-zero brim width.
    toggle_field("brim_ears_max_angle", brim_width > 0.0f);
    toggle_field("brim_ears_detection_length", brim_width > 0.0f);
    // Painted ears carry their own radius and do not depend on brim_width.
    toggle_field("brim_ears_outer_only", have_painted_brim_ear || brim_width > 0.0f);
    toggle_line("brim_ears_max_angle", have_auto_brim_ear);
    toggle_line("brim_ears_detection_length", have_auto_brim_ear);
    toggle_line("brim_ears_outer_only", have_auto_brim_ear || have_painted_brim_ear);
    // Brim fins: their own switch, with any brim type or none; the rest shows while they are on. Not on a raft (refused),
    // and the webs need a gap to cross.
    {
        const BrimFinsMode brim_fins_mode = config->has("brim_fins") ? config->opt_enum<BrimFinsMode>("brim_fins") : bfmOff;
        const bool         brim_fins_on   = brim_fins_mode != bfmOff;
        toggle_field("brim_fins", config->opt_int("raft_layers") == 0);
        for (auto el : {"brim_fin_height", "brim_fin_gap", "brim_fin_web_gap", "brim_fin_web_width"})
            toggle_line(el, brim_fins_on);
        // The automatic fins' rows: Painted fins take each Brim Ears point's own radius and place.
        for (auto el : {"brim_fin_radius", "brim_fin_corner_angle", "brim_fin_corner_radius", "brim_fin_count"})
            toggle_line(el, brim_fins_mode == bfmAuto);
        const bool webs = brim_fins_on && config->opt_float("brim_fin_gap") > 0.;
        toggle_field("brim_fin_web_gap", webs);
        toggle_field("brim_fin_web_width", webs);
        // The web layout applies in Auto and Painted (a Brim Ears point that takes over a corner follows it); the side
        // webs' offset only shows for Side pair or Both.
        const BrimFinWebLayout web_layout = config->has("brim_fin_web_layout") ? config->opt_enum<BrimFinWebLayout>("brim_fin_web_layout") : bfwlCorner;
        toggle_line("brim_fin_web_layout", brim_fins_on);
        toggle_line("brim_fin_web_offset", brim_fins_on && web_layout != bfwlCorner);
        toggle_field("brim_fin_web_layout", webs);
        toggle_field("brim_fin_web_offset", webs);
    }

    // Hide Elephant foot compensation layers if neither elefant_foot_compensation nor the
    // elephant foot layers density (Orca #11526) is in use.
    const auto *opt_elefant_density = config->option<ConfigOptionPercent>("elefant_foot_layers_density");
    toggle_line("elefant_foot_compensation_layers", config->opt_float("elefant_foot_compensation") > 0 ||
                (opt_elefant_density != nullptr && opt_elefant_density->get_abs_value(1.0) < 1.0));

    bool have_raft = config->opt_int("raft_layers") > 0;
    bool have_support_material = config->opt_bool("enable_support") || have_raft;
    // Side stabilizers do not depend on Enable supports: they are on whenever their own mode is not Off.
    const StabilizerMode stab_mode = config->opt_enum<StabilizerMode>("stabilizer_supports");
    const bool           stab_on   = stab_mode != smOff;

    SupportType support_type = config->opt_enum<SupportType>("support_type");
    bool have_support_interface = config->opt_int("support_interface_top_layers") > 0 || config->opt_int("support_interface_bottom_layers") > 0;
    bool have_support_soluble = have_support_material && config->opt_float("support_top_z_distance") == 0;
    auto support_style = config->opt_enum<SupportMaterialStyle>("support_style");
    for (auto el : { "support_style", "support_base_pattern",
        "support_base_pattern_spacing", "support_expansion", "support_angle",
        "support_interface_pattern", "support_interface_top_layers", "support_interface_bottom_layers",
        "bridge_no_support", "max_bridge_length", "support_top_z_distance", "support_bottom_z_distance",
        "support_type", "support_on_build_plate_only", "support_critical_regions_only", "support_interface_not_for_body",
        "support_object_xy_distance", "support_object_first_layer_gap", "independent_support_layer_height",
        // EdgeSlicer: greyed out with the other support options (a raft counts as support here too).
        "top_z_overrides_xy_distance"})
        toggle_field(el, have_support_material);
    toggle_line("hollow_shell_thickness", config->opt_bool("hollow_interior"));
    // Side stabilizers print with the support filament, speed and line width, but they are their own
    // feature: the mode is always editable, supports on or off. What they borrow from the support
    // settings stays editable while stabilizers are on.
    toggle_field("stabilizer_supports", true);
    toggle_field("support_object_xy_distance", have_support_material || stab_on);
    {
        // The Rib column shape builds ribs instead of struts and pillars: the strut, pillar, bracing, column and
        // wall settings have nothing to say there, the rib tine comb does. The tip gap is the ribs' gap.
        const StabilizerColumnShape shape  = config->opt_enum<StabilizerColumnShape>("stabilizer_column_shape");
        const bool                  ribs   = stab_on && shape == scsRib;
        const bool                  struts = stab_on && shape != scsRib;
        for (auto el : {"stabilizer_ring_spacing", "stabilizer_points_per_ring", "stabilizer_tip_gap", "stabilizer_max_island_width"})
            toggle_line(el, stab_on);
        for (auto el : {"stabilizer_tip_diameter", "stabilizer_pillar_diameter"})
            toggle_line(el, struts);
        // Manual places struts at the painted points only: the ring settings have nothing to say there.
        for (auto el : {"stabilizer_ring_spacing", "stabilizer_points_per_ring", "stabilizer_max_island_width"})
            toggle_field(el, stab_on && stab_mode == smAuto);
        for (auto el : {"stabilizer_rib_tine_spacing", "stabilizer_rib_grip_from"})
            toggle_line(el, ribs);
        toggle_field("stabilizer_rib_grip_from", ribs && config->opt_float("stabilizer_rib_tine_spacing") > 0.);

        // v2: tapered pillars, bracing, columns, walls and infill.
        const bool                  bracing = struts && config->opt_bool("stabilizer_bracing");
        const bool                  columns = struts && shape != scsRound;
        const bool                  walls   = struts && config->opt_int("stabilizer_wall_loops") > 0;
        toggle_line("stabilizer_column_shape", stab_on);
        for (auto el : {"stabilizer_pillar_base_diameter", "stabilizer_bracing", "stabilizer_wall_loops"})
            toggle_line(el, struts);
        // The max unbraced height and span are what bracing works to, and what Auto columns call a long
        // unbraced or a lone pillar.
        for (auto el : {"stabilizer_brace_max_unbraced", "stabilizer_brace_max_span"})
            toggle_line(el, bracing || (stab_on && shape == scsAuto));
        for (auto el : {"stabilizer_column_width", "stabilizer_column_length"})
            toggle_line(el, columns);
        toggle_line("stabilizer_column_min_height", stab_on && shape == scsAuto);
        for (auto el : {"stabilizer_infill_density", "stabilizer_infill_pattern"})
            toggle_line(el, walls);
    }
    // Support fins: their own switch, supports on or off; the rest shows while they are on. Lean side only is
    // an Auto setting (painted fins stand where painted).
    const SupportFinsMode fins_mode = config->has("support_fins") ? config->opt_enum<SupportFinsMode>("support_fins") : sfmOff;
    const bool            fins_on   = fins_mode != sfmOff;
    const bool            walls_on  = config->has("support_fin_walls") && config->opt_enum<SupportFinWallsMode>("support_fin_walls") != sfwOff;
    {
        toggle_field("support_fins", true);
        for (auto el : {"support_fin_thickness", "support_fin_depth", "support_fin_height", "support_fin_spacing", "support_fin_gap",
                        "support_fin_tine_spacing", "support_fin_tine_depth", "support_fin_tine_base_rows", "support_fin_lean_side_only"})
            toggle_line(el, fins_on);
        for (auto el : {"support_fin_spacing", "support_fin_lean_side_only"})
            toggle_field(el, fins_mode == sfmAuto);
        // Overhang fin walls: their own switch. They share the thickness, gap and tine settings, so those show
        // while either is on (depth, height, spacing and lean side are edge-fin settings only).
        toggle_field("support_fin_walls", true);
        toggle_line("support_fin_wall_spacing", walls_on);
        // Cutouts: always shown, greyed while the walls are off.
        toggle_field("support_fin_wall_cutouts", walls_on);
        for (auto el : {"support_fin_thickness", "support_fin_gap", "support_fin_tine_spacing", "support_fin_tine_depth", "support_fin_tine_base_rows"})
            toggle_line(el, fins_on || walls_on);
    }
    // Support anchors: they stand on the support, so they need Enable supports; the rest shows while they are on.
    {
        const bool supports   = config->opt_bool("enable_support");
        const bool anchors_on = supports && config->has("support_anchors") &&
                                config->opt_enum<SupportAnchorsMode>("support_anchors") != samOff;
        toggle_field("support_anchors", supports);
        for (auto el : {"support_anchor_direction", "support_anchor_tip_diameter", "support_anchor_gap", "support_anchor_count", "support_anchor_spacing"})
            toggle_line(el, anchors_on);
    }
    // The threshold angle (and, at 0, the overlap) is what the fin walls call an overhang and what the stabilizers and
    // fins are shown against, so it stays editable while any of them is on, with Enable supports off or a manual
    // support type (owner 2026-11-28).
    const bool threshold_for_addons = stab_on || fins_on || walls_on;
    const bool threshold_on         = (have_support_material && is_auto(support_type)) || threshold_for_addons;
    toggle_field("support_threshold_angle", threshold_on);
    toggle_field("support_threshold_overlap", config->opt_int("support_threshold_angle") == 0 && threshold_on);
    //toggle_field("support_closing_radius", have_support_material && support_style == smsSnug);

    bool support_is_tree = config->opt_bool("enable_support") && is_tree(support_type);
    bool support_is_normal_tree = support_is_tree && support_style != smsTreeOrganic &&
    // Orca: use organic as default
    support_style != smsDefault;
    bool support_is_organic = support_is_tree && !support_is_normal_tree;
    // settings shared by normal and organic trees
    for (auto el : {"tree_support_branch_angle", "tree_support_branch_distance", "tree_support_branch_diameter" })
        toggle_line(el, support_is_normal_tree);
    // settings specific to normal trees
    for (auto el : {"tree_support_auto_brim", "tree_support_brim_width"})
        toggle_line(el, support_is_normal_tree);
    // settings specific to organic trees
    for (auto el : {"tree_support_branch_angle_organic", "tree_support_branch_distance_organic", "tree_support_branch_diameter_organic", "tree_support_angle_slow", "tree_support_tip_diameter", "tree_support_top_rate", "tree_support_branch_diameter_angle"})
        toggle_line(el, support_is_organic);

    toggle_field("tree_support_brim_width", support_is_tree && !config->opt_bool("tree_support_auto_brim"));
    // tree support use max_bridge_length instead of bridge_no_support
    toggle_line("max_bridge_length", support_is_tree);
    toggle_line("bridge_no_support", !support_is_tree);
    toggle_line("support_critical_regions_only", is_auto(support_type) && support_is_tree);

    for (auto el : { "support_interface_filament", "support_filament_matching",
        "support_interface_loop_pattern", "support_bottom_interface_spacing" })
        toggle_field(el, have_support_material && have_support_interface);

    // EdgeSlicer: the interface temperature needs one interface filament (not "current filament"); filament
    // matching picks the interface filament per wall, so the temperature is not used then (Print::validate says so).
    if (config->has("support_interface_nozzle_temperature")) {
        toggle_line("support_interface_nozzle_temperature", config->opt_int("support_interface_filament") != 0);
        toggle_field("support_interface_nozzle_temperature",
                     have_support_material && have_support_interface &&
                         !(config->has("support_filament_matching") && config->opt_bool("support_filament_matching")));
    }

    // Ultra (over-support surfaces): only reachable with support on and a non-zero top Z distance -
    // at a zero gap the surface is already a plain bottom shell and there is nothing to reclassify.
    bool can_over_support = have_support_material && config->opt_float("support_top_z_distance") > 0;
    toggle_field("over_support_surfaces", can_over_support);
    for (auto el : { "over_support_flow", "over_support_speed" })
        toggle_field(el, can_over_support && config->opt_bool("over_support_surfaces"));

    bool can_ironing_support = have_raft || (have_support_material && config->opt_int("support_interface_top_layers") > 0);
    toggle_field("support_ironing", can_ironing_support);
    bool has_support_ironing = can_ironing_support && config->opt_bool("support_ironing");
    for (auto el : {"support_ironing_pattern", "support_ironing_flow", "support_ironing_spacing",
                    "support_ironing_inset", "support_ironing_speed", "support_ironing_direction" })
        toggle_line(el, has_support_ironing);
    // Orca: Force solid support interface when using support ironing
    toggle_field("support_interface_spacing", have_support_material && have_support_interface && !has_support_ironing);

    bool have_skirt_height = have_skirt &&
    (config->opt_int("skirt_height") > 1 || config->opt_enum<DraftShield>("draft_shield") != dsEnabled);
    toggle_line("support_speed", have_support_material || have_skirt_height || stab_on);
    toggle_line("support_interface_speed", have_support_material && have_support_interface);
    // Orca #13459
    for (auto el : {"small_support_perimeter_speed", "small_support_perimeter_threshold"})
        toggle_line(el, have_support_material);

    // BBS
    //toggle_field("support_material_synchronize_layers", have_support_soluble);

    toggle_field("inner_wall_line_width", have_perimeters || have_skirt || have_brim);
    toggle_field("support_filament", have_support_material || have_skirt || stab_on);

    toggle_line("raft_contact_distance", have_raft && !have_support_soluble);
    // Orca:Hide raft expansion when raft is not enabled
    toggle_line("raft_expansion", have_raft);
    // Orca: Slim, Strong and Hybrid tree supports size their raft by first layer expansion only.
    toggle_field("raft_expansion", !(is_tree(support_type) && (support_style == smsTreeSlim || support_style == smsTreeStrong || support_style == smsTreeHybrid)));

    // Orca: First-layer density is available for supports broadly.
    toggle_field("raft_first_layer_density", have_support_material);
    // Orca: For regular tree (Slim/Strong) without raft, hide first-layer expansion.
    // Keep it enabled for non-tree supports, organic tree, hybrid tree, and any raft case.
    toggle_field("raft_first_layer_expansion",
                 have_support_material && ((!support_is_normal_tree || support_style == smsTreeHybrid) || have_raft));

    bool has_ironing = (config->opt_enum<IroningType>("ironing_type") != IroningType::NoIroning);
    for (auto el : { "ironing_pattern", "ironing_flow", "ironing_spacing", "ironing_angle", "ironing_inset", "ironing_angle_fixed" })
        toggle_line(el, has_ironing);
    
    toggle_line("ironing_speed", has_ironing || has_support_ironing);
    // EdgeSlicer: the ironing filament (Filament for Features) means nothing without ironing.
    toggle_field("ironing_filament", has_ironing);

    // ZAA: the three detail settings only matter once Z contouring is on.
    bool has_zaa = config->opt_bool("zaa_enabled");
    for (auto el : {"zaa_minimize_perimeter_height", "zaa_min_z", "zaa_dont_alternate_fill_direction", "zaa_speed_scaling", "zaa_max_segment_rate"})
        toggle_line(el, has_zaa);

    // EdgeSlicer: curved tops (experimental) detail settings.
    bool has_curved_tops = config->opt_bool("curved_tops_enabled");
    for (auto el : {"curved_tops_layers", "curved_tops_max_angle", "curved_tops_nozzle_tolerance", "curved_tops_pattern"})
        toggle_line(el, has_curved_tops);
    // Curved tops P3: the developer overrides (their lines are comDevelop and need Developer mode on too).
    for (auto el : { "curved_tops_dev_angle_ceiling", "curved_tops_dev_head_lowest_part", "curved_tops_dev_clearance_margin",
                     "curved_tops_dev_flank_margin", "curved_tops_dev_land_tolerance", "curved_tops_dev_reach_margin",
                     "curved_tops_dev_speed_cap", "curved_tops_dev_wipe_speed_cap", "curved_tops_dev_safe_lift",
                     "curved_tops_dev_contact_warning_only", "curved_tops_dev_allow_multiple_objects", "curved_tops_dev_allow_by_object",
                     "curved_tops_dev_allow_multi_filament", "curved_tops_dev_allow_supports_in_reach",
                     "curved_tops_dev_allow_material_beside", "curved_tops_dev_allow_z_contouring", "curved_tops_dev_allow_raft",
                     "curved_tops_dev_allow_variable_layer_height", "curved_tops_dev_allow_tall_skirt",
                     "curved_tops_dev_allow_unverified_head", "curved_tops_dev_nozzle_tolerance_unrecorded" })
        // Shown exactly when the overrides can act (GUI_App::update_mode() sets the slicer's gate the same way).
        toggle_line(el, has_curved_tops && GUI::wxGetApp().curved_tops_developer_lines_shown());

    bool have_sequential_printing = (config->opt_enum<PrintSequence>("print_sequence") == PrintSequence::ByObject);
    // for (auto el : { "extruder_clearance_radius", "extruder_clearance_height_to_rod", "extruder_clearance_height_to_lid" })
    //     toggle_field(el, have_sequential_printing);
    toggle_field("print_order", !have_sequential_printing);

    toggle_field("single_extruder_multi_material", !is_BBL_Printer);

    // Ooze prevention never acts with single extruder multi-material or on a Bambu Lab printer (the G-code generator
    // ignores it there, and the slicer refuses it on a Bambu Lab printer). A box that is already ticked (an old project or preset) stays clickable so it can be turned off.
    bool have_ooze_prevention = config->opt_bool("ooze_prevention");
    toggle_field("ooze_prevention", have_ooze_prevention || (!bSEMM && !is_BBL_Printer));
    toggle_line("standby_temperature_delta", have_ooze_prevention);
    toggle_line("preheat_time", have_ooze_prevention);
    int preheat_steps = config->opt_int("preheat_steps");
    toggle_line("preheat_steps", have_ooze_prevention && (preheat_steps > 0));

    bool have_prime_tower = config->opt_bool("enable_prime_tower");
    // Orca #12781: the WipeTower2-only options follow the printer's wipe tower type, not the vendor
    // alone. A Bambu Lab printer is always Type 1.
    const bool supports_wipe_tower_2 = !is_BBL_Printer && preset_bundle != nullptr &&
        resolve_wipe_tower_type(preset_bundle->printers.get_edited_preset().config) == WipeTowerType::Type2;
    for (auto el : { "prime_tower_width", "prime_tower_brim_width"})
        toggle_line(el, have_prime_tower);
    // Per-object prime towers only matter when printing by object (the plate's own sequence can differ from the
    // process', so the line stays visible with the tower on).
    toggle_line("prime_tower_per_object", have_prime_tower);
    // Per-object prime towers, D13: an object's own opt-out belongs to the object settings only.
    toggle_line("object_prime_tower", !is_global_config && have_prime_tower &&
                                          (!config->has("prime_tower_per_object") || config->opt_bool("prime_tower_per_object")));
    // Edge (tests/design_tower_only_flush.md): the chute flush on the Type 1 tower. Shown on Bambu Lab printers with the
    // tower on; editable only on the supported printers (X1 / X1 Carbon / X1E / P1P / P1S, and the A1 / A1 mini / H2S,
    // experimental), greyed elsewhere (the tooltip names the printers and the experimental caveat).
    if (config->has("flush_into_prime_tower")) {
        const std::string printer_model = preset_bundle != nullptr ?
                                              preset_bundle->printers.get_edited_preset().config.opt_string("printer_model") :
                                              std::string();
        toggle_line("flush_into_prime_tower", have_prime_tower && is_BBL_Printer);
        toggle_field("flush_into_prime_tower", have_prime_tower && is_BBL_Printer && flush_into_prime_tower_supported(printer_model));
    }

    // H2 preload (preload_all_filaments): dual-extruder Bambu machines (H2D/H2C/X2D) only - the same
    // DynamicPrintConfig::support_different_extruders() gate ToolOrdering uses - and only meaningful
    // with the prime tower on, which is where the layer-1 pre-changes purge.
    {
        int preload_extruder_count = 0;
        const bool is_grouping_machine = preset_bundle->printers.get_edited_preset().config.support_different_extruders(preload_extruder_count);
        toggle_line("preload_all_filaments", is_grouping_machine);
        toggle_field("preload_all_filaments", is_grouping_machine && have_prime_tower);
    }

    // "Filament for Features": shown whenever the project has more than one filament, on every printer.
    // It used to follow the printer's single_extruder_multi_material flag (Orca c719f5c95c), which every
    // Bambu machine inherits, so the group was hidden on H2D/H3C/X1C even with several filaments loaded.
    // A user may also be designing for another printer, so single-nozzle printers show it too.
    const bool have_multiple_filaments = preset_bundle->filament_presets.size() > 1;
    for (auto el : {"wall_filament", "outer_wall_filament", "sparse_infill_filament", "solid_infill_filament", "top_surface_filament",
                    "bottom_surface_filament", "ironing_filament", "brim_filament_id", "wipe_tower_filament"})
        toggle_line(el, have_multiple_filaments);

    bool purge_in_primetower = preset_bundle->printers.get_edited_preset().config.opt_bool("purge_in_prime_tower");

    // The Bambu Lab (Type1) tower generator honours the wall type (rectangle or rib, with the rib
    // options) and the max speed, like Bambu Studio's prime_tower_rib_wall and prime_tower_max_speed.
    // Cone, the extra spacing, bridging and extra flow are WipeTower2 features it does not have.
    for (auto el : {"wipe_tower_max_purge_speed", "wipe_tower_wall_type",
                    "wipe_tower_extra_rib_length","wipe_tower_rib_width","wipe_tower_fillet_wall"})
      toggle_line(el, have_prime_tower);
    for (auto el : {"wipe_tower_cone_angle", "wipe_tower_extra_spacing", "wipe_tower_bridging", "wipe_tower_extra_flow",
                    "wipe_tower_material_blocks"})
      toggle_line(el, have_prime_tower && supports_wipe_tower_2);
    // Bambu Studio 2.9.1 options only the Type 1 tower honours; the tool change wipe applies to both.
    for (auto el : {"prime_tower_acceleration", "prime_tower_line_width", "prime_tower_infill_gap", "prime_tower_enable_framework",
                    "prime_tower_flat_ironing"})
      toggle_line(el, have_prime_tower && !supports_wipe_tower_2);
    // Flat ironing irons the start of a purge behind its wall gap.
    toggle_field("prime_tower_flat_ironing", have_prime_tower && config->opt_bool("wipe_tower_wall_gap"));
    // Bambu Studio 2.9.1 (ConfigManipulation.cpp:1073-1093): line ironing and the side scrape on the Type 1 tower;
    // the feedrate factor and the tail slowdown only where hotends are handled as extruders (H3C).
    for (auto el : {"prime_tower_line_ironing", "prime_tower_ironing_speed", "prime_tower_side_scrape"})
      toggle_line(el, have_prime_tower && !supports_wipe_tower_2);
    const bool have_side_scrape = have_prime_tower && !supports_wipe_tower_2 && config->opt_bool("prime_tower_side_scrape");
    for (auto el : {"prime_tower_side_scrape_face", "prime_tower_side_scrape_length", "prime_tower_side_scrape_height",
                    "prime_tower_side_scrape_speed", "prime_tower_side_scrape_wall_gap", "prime_tower_side_scrape_point_spacing",
                    "prime_tower_side_scrape_along_length"})
      toggle_line(el, have_side_scrape);
    {
        const ConfigOptionBool *as_extruder = preset_bundle != nullptr ?
            preset_bundle->printers.get_edited_preset().config.option<ConfigOptionBool>("handle_hotend_as_extruder") : nullptr;
        const bool hotend_as_extruder = as_extruder != nullptr && as_extruder->value;
        for (auto el : {"prime_tower_feedrate_factor", "prime_tower_tail_speed_factor", "prime_tower_tail_slowdown_volume"})
          toggle_line(el, have_prime_tower && !supports_wipe_tower_2 && hotend_as_extruder);
    }
    for (auto el : {"prime_tower_wipe_speed", "prime_tower_wipe_distance"})
      toggle_line(el, have_prime_tower);
    // Rotation is a WipeTower2 feature (Orca shows it only for that generator). The Bambu Lab
    // (Type 1) tower is always printed unrotated (Print::apply clears the angle), so the line stays
    // visible but greyed out there; its tooltip says why.
    toggle_line("wipe_tower_rotation_angle", have_prime_tower);
    toggle_field("wipe_tower_rotation_angle", have_prime_tower && supports_wipe_tower_2);

    // Orca: both tower generators skip sparse layers, so this is not a wipe tower 2 exclusive.
    toggle_line("wipe_tower_no_sparse_layers", have_prime_tower);
    // Orca #15841: dropping the sparse layers outright leaves nothing to combine, so the two are exclusive.
    toggle_line("wipe_tower_sparse_layers_combination", have_prime_tower && !config->opt_bool("wipe_tower_no_sparse_layers"));

    // Tower interface options: both generators, every printer. The run-in only ever enters the tower
    // through a wall gap, so it is greyed out (and ignored by the generators) without them.
    // Bambu Studio 2.9.1's interface features: the Bambu Lab (Type 1) tower only. While on, that tower does not use the
    // three options below, so they are greyed out there.
    // Bambu Studio 2.9.1 (ConfigManipulation.cpp:1096-1102): offered on multi-extruder and hotend-as-extruder printers.
    const bool bbs_interface_supported = have_prime_tower && !supports_wipe_tower_2 && preset_bundle != nullptr &&
                                         TowerInterface::bambu_features_supported(preset_bundle->printers.get_edited_preset().config);
    toggle_line("enable_tower_interface_features", bbs_interface_supported);
    const bool bbs_interface = bbs_interface_supported && config->opt_bool("enable_tower_interface_features");
    for (auto el : {"wipe_tower_interface_temp", "wipe_tower_interface_extra_prime", "wipe_tower_interface_trigger"})
        toggle_line(el, have_prime_tower);
    for (auto el : {"wipe_tower_interface_temp", "wipe_tower_interface_extra_prime"})
        toggle_field(el, have_prime_tower && !bbs_interface);
    // Edge (design_h2d_ooze_cooldown.md Rev 2): the run-in is its own option with its own trigger. It needs the wall
    // gaps, so it is greyed out without them (its tooltip says why). On tower interfaces it is one of the interface
    // options (not used while Bambu's switch is on); on nozzle changes (Bambu Lab tower only) it works with the switch.
    const bool run_in_on = have_prime_tower && config->opt_bool("wipe_tower_wall_gap") && config->opt_bool("wipe_tower_interface_run_in");
    toggle_line("wipe_tower_interface_run_in", have_prime_tower);
    toggle_field("wipe_tower_interface_run_in", have_prime_tower && config->opt_bool("wipe_tower_wall_gap"));
    toggle_line("wipe_tower_run_in_trigger", have_prime_tower && !supports_wipe_tower_2);
    toggle_field("wipe_tower_run_in_trigger", run_in_on);
    const bool run_in_at_interfaces = run_in_on && (supports_wipe_tower_2 ||
                                                    config->opt_enum<TowerRunInTrigger>("wipe_tower_run_in_trigger") == trtInterface);
    const bool have_tower_interface = config->opt_bool("wipe_tower_interface_temp") || run_in_at_interfaces ||
                                      config->opt_bool("wipe_tower_interface_extra_prime");
    toggle_field("wipe_tower_interface_trigger", have_prime_tower && !bbs_interface && have_tower_interface);
    // Orca #12266: only where an interface heats the nozzle up.
    toggle_line("enable_tower_interface_cooldown_during_tower", have_prime_tower);
    toggle_field("enable_tower_interface_cooldown_during_tower",
                 have_prime_tower && (bbs_interface || (!bbs_interface && config->opt_bool("wipe_tower_interface_temp"))));

    const bool local_z_dithering_enabled =
        config->has("dithering_local_z_mode") && config->option("dithering_local_z_mode") != nullptr &&
        config->opt_bool("dithering_local_z_mode");
    toggle_line("dithering_local_z_whole_objects", local_z_dithering_enabled);
    toggle_line("dithering_local_z_infill", local_z_dithering_enabled);
    toggle_line("dithering_local_z_direct_multicolor", local_z_dithering_enabled);

    WipeTowerWallType wipe_tower_wall_type = config->opt_enum<WipeTowerWallType>("wipe_tower_wall_type");
    toggle_line("wipe_tower_cone_angle", have_prime_tower && supports_wipe_tower_2 && wipe_tower_wall_type == WipeTowerWallType::wtwCone);
    toggle_line("wipe_tower_extra_rib_length", have_prime_tower && wipe_tower_wall_type == WipeTowerWallType::wtwRib);
    toggle_line("wipe_tower_rib_width", have_prime_tower && wipe_tower_wall_type == WipeTowerWallType::wtwRib);
    toggle_line("wipe_tower_fillet_wall", have_prime_tower && wipe_tower_wall_type == WipeTowerWallType::wtwRib);
    
    toggle_field("prime_tower_width", have_prime_tower && wipe_tower_wall_type != WipeTowerWallType::wtwRib);

    toggle_line("single_extruder_multi_material_priming", !bSEMM && have_prime_tower && supports_wipe_tower_2);
    // Edge (R2-1): the Bambu Lab tower reads it too (the entry corner per block visit).
    toggle_line("wipe_tower_stagger_toolchange_start", have_prime_tower);

    bool use_cyclic_ordering = config->has("toolchange_ordering") &&
        config->opt_enum<ToolChangeOrderingType>("toolchange_ordering") == ToolChangeOrderingType::Cyclic;
    toggle_line("toolchange_cyclic_order", use_cyclic_ordering);
    toggle_line("toolchange_cyclic_first_layer", use_cyclic_ordering);

    // A tool changer that primes in the infill (and support) without a tower (PrimeIntoModel.hpp).
    const bool primes_in_model = !have_prime_tower && !bSEMM && have_multiple_filaments &&
                                 preset_bundle->printers.get_edited_preset().config.has("toolchange_prime_in_model") &&
                                 preset_bundle->printers.get_edited_preset().config.opt_bool("toolchange_prime_in_model");

    toggle_line("prime_volume", (have_prime_tower && (!purge_in_primetower || !bSEMM)) || primes_in_model);
    // Review S2 (#1052): a Bambu Lab tower primes filament_prime_volume instead (Print::_make_wipe_tower and
    // WipeTower::bambu_prime_volume() on the same is_bbl_vendor() flag); the field stays visible, greyed out.
    toggle_field("prime_volume", (have_prime_tower && !is_BBL_Printer) || primes_in_model);
    // Bambu Studio's purge mode (PurgeModeDialog there): Bambu Lab printers only, as the Bambu Lab prime rule above.
    // Fast also changes the filament-change flush, so the row stays without a tower too.
    toggle_line("prime_volume_mode", is_BBL_Printer);

    toggle_field("flush_into_infill", have_prime_tower || primes_in_model);
    // Without a tower, the infill option switches the priming on and support only adds to it.
    toggle_field("flush_into_support", have_prime_tower || (primes_in_model && config->opt_bool("flush_into_infill")));
    toggle_field("flush_into_objects", have_prime_tower);

    // Light wall protection only works on what is flushed into the infill: with a second filament, a prime tower and tool
    // changes that flush (light_wall_band_depths()). Greyed out otherwise; its values show once it is on.
    const bool light_wall_protection     = config->opt_bool("flush_light_wall_protection");
    const bool can_protect_light_walls   = config->opt_bool("flush_into_infill") &&
                                           (primes_in_model || (have_prime_tower && have_multiple_filaments &&
                                                                (!supports_wipe_tower_2 || (purge_in_primetower && bSEMM))));
    toggle_field("flush_light_wall_protection", can_protect_light_walls);
    for (auto el : {"flush_light_wall_depth", "flush_light_wall_brightness"}) {
        toggle_line(el, light_wall_protection);
        toggle_field(el, light_wall_protection && can_protect_light_walls);
    }

    bool have_avoid_crossing_perimeters = config->opt_bool("reduce_crossing_wall");
    toggle_line("max_travel_detour_distance", have_avoid_crossing_perimeters);

    bool has_overhang_speed = config->opt_bool("enable_overhang_speed", 0);
    for (auto el : {"overhang_1_4_speed", "overhang_2_4_speed", "overhang_3_4_speed", "overhang_4_4_speed", "overhang_totally_speed"})
        toggle_line(el, has_overhang_speed);

    toggle_line("slowdown_for_curled_perimeters", has_overhang_speed);

    // Bambu Studio 02.09.01.70 ConfigManipulation.cpp:1121-1123, for the flow variant on show.
    bool has_height_slowdown = false;
    if (const auto *opt = config->option<ConfigOptionBools>("enable_height_slowdown"); opt != nullptr && !opt->values.empty())
        has_height_slowdown = opt->get_at(std::min(flow_variant_index, opt->values.size() - 1)) != 0;
    for (auto el : { "slowdown_start_height", "slowdown_start_speed", "slowdown_start_acc", "slowdown_end_height", "slowdown_end_speed", "slowdown_end_acc" })
        toggle_line(el, has_height_slowdown);
    toggle_line("overhang_shadow_inner_wall", has_overhang_speed);
    const bool has_overhang_shadow = has_overhang_speed && config->opt_bool("overhang_shadow_inner_wall");
    toggle_line("overhang_shadow_speed_ratio", has_overhang_shadow);
    toggle_line("overhang_shadow_distance", has_overhang_shadow);

    // Edge: layer-time speed smoothing. A/B fields when mode is a speed-up; C fields when Slow down.
    // Max variation is shared by every non-Off mode.
    // Edge: consistent layer time. Its fields show only when it is on, and layer time speed smoothing, which it
    // replaces, is greyed while it is (design D13).
    const bool consistent_layer_time = config->has("consistent_layer_time") && config->opt_bool("consistent_layer_time");
    for (auto el : { "consistent_layer_time_target", "consistent_layer_time_auto_percentile", "consistent_layer_time_max_time_increase",
                     "consistent_layer_time_tolerance", "consistent_layer_time_start_layer",
                     "consistent_layer_time_max_speedup", "consistent_layer_time_max_slowdown", "consistent_layer_time_wait",
                     "consistent_layer_time_wait_retract", "consistent_layer_time_tower", "consistent_layer_time_tower_loops",
                     "consistent_layer_time_tower_min_speed" })
        toggle_line(el, consistent_layer_time);
    toggle_consistent_layer_time_infill(config);
    // Edge (consistent layer time PR 4): the time tower's loops and slowest speed only with the tower on.
    if (config->has("consistent_layer_time_tower")) {
        const bool time_tower = consistent_layer_time && config->opt_bool("consistent_layer_time_tower");
        toggle_field("consistent_layer_time_tower_loops", time_tower);
        toggle_field("consistent_layer_time_tower_min_speed", time_tower);
    }
    // Edge (consistent layer time PR 7): the automatic target's share and time budget only with the automatic target.
    if (config->has("consistent_layer_time_target")) {
        const bool automatic = consistent_layer_time && config->opt_float("consistent_layer_time_target") <= 0.;
        toggle_field("consistent_layer_time_auto_percentile", automatic);
        toggle_field("consistent_layer_time_max_time_increase", automatic);
    }
    // Edge (consistent layer time PR 3): the extra retraction only with a wait.
    if (config->has("consistent_layer_time_wait"))
        toggle_field("consistent_layer_time_wait_retract",
                     consistent_layer_time && config->opt_enum<ConsistentLayerTimeWait>("consistent_layer_time_wait") != cltwOff);
    // Edge (consistent layer time PR 8, design 7): the nozzle temperature dip, with the wait and the time tower, on a
    // printer that is not a Bambu Lab one (v1, design 8.4) and has both hotend rates (Printer > Multimaterial > Advanced).
    toggle_line("consistent_layer_time_dip", consistent_layer_time);
    toggle_line("consistent_layer_time_dip_min_wait", consistent_layer_time);
    if (config->has("consistent_layer_time_dip") && config->has("consistent_layer_time_wait") && config->has("consistent_layer_time_tower")) {
        bool rates = false;
        if (preset_bundle != nullptr) {
            const DynamicPrintConfig &printer = preset_bundle->printers.get_edited_preset().config;
            auto rate_set = [&printer](const char *key) {
                const auto *opt = printer.option<ConfigOptionFloatsNullable>(key);
                return opt != nullptr && !opt->values.empty() && std::isfinite(opt->values.front()) && opt->values.front() > 0.;
            };
            rates = rate_set("hotend_cooling_rate") && rate_set("hotend_heating_rate");
        }
        const bool dip = consistent_layer_time && !is_BBL_Printer && rates &&
                         config->opt_enum<ConsistentLayerTimeWait>("consistent_layer_time_wait") != cltwOff &&
                         config->opt_bool("consistent_layer_time_tower");
        toggle_field("consistent_layer_time_dip", dip);
        toggle_field("consistent_layer_time_dip_min_wait", dip && config->opt_int("consistent_layer_time_dip") > 0);
    }
    if (config->has("layer_time_speed_smoothing")) {
        // Greyed only while the mode evens out the speeds by these settings: in spiral vase, printing by object (short
        // layers only wait) or with the automatic target (0) in Low RAM mode the smoothing works as set. (A multi-filament
        // plate, where the mode only waits too, is not known here; the slicing warning says so.)
        const bool clt_acts = consistent_layer_time && config->has("consistent_layer_time_target") &&
                              !consistent_layer_time_auto_refused_low_ram(*config) &&
                              !(config->has("spiral_mode") && config->opt_bool("spiral_mode")) &&
                              !(config->has("print_sequence") &&
                                config->opt_enum<PrintSequence>("print_sequence") == PrintSequence::ByObject);
        toggle_field("layer_time_speed_smoothing", !clt_acts);
        for (auto el : { "layer_time_speed_max_variation", "layer_time_speed_max_speedup", "layer_time_speed_max_slowdown",
                         "layer_time_speed_max_time_increase", "layer_time_speed_slowdown_scope" })
            toggle_field(el, !clt_acts);
        const auto ltssm = config->opt_enum<LayerTimeSpeedSmoothMode>("layer_time_speed_smoothing");
        const bool ltssm_speed_up  = is_layer_time_speed_up(ltssm);
        const bool ltssm_slow_down = is_layer_time_slowdown(ltssm);
        toggle_line("layer_time_speed_max_variation", ltssm_speed_up || ltssm_slow_down);
        toggle_line("layer_time_speed_max_speedup", ltssm_speed_up);
        toggle_line("layer_time_speed_max_slowdown", ltssm_slow_down);
        toggle_line("layer_time_speed_max_time_increase", ltssm_slow_down);
        toggle_line("layer_time_speed_slowdown_scope", ltssm_slow_down);
    }

    toggle_line("flush_into_objects", !is_global_config);

    toggle_line("support_interface_not_for_body",config->opt_int("support_interface_filament")&&!config->opt_int("support_filament"));

    // EdgeSlicer: support interface interlock. The weave needs an interface filament that differs from
    // the support body filament (design D4); its two knobs only matter while it is on. It cannot run
    // with support filament matching (D6), but it is not greyed out for that: turning either on
    // while the other is on asks which to keep (check_support_interlock_matching).
    {
        const int  iface_filament    = config->opt_int("support_interface_filament");
        const bool separate_iface    = iface_filament != 0 && iface_filament != config->opt_int("support_filament");
        const bool interlock_visible = separate_iface && have_support_interface;
        toggle_line("support_interface_interlock", interlock_visible);
        const bool interlock_on = interlock_visible && config->opt_bool("support_interface_interlock");
        toggle_line("support_interface_interlock_layers", interlock_on);
        toggle_line("support_interface_interlock_beam_lines", interlock_on);
        const bool interlock_editable = have_support_material;
        for (auto el : { "support_interface_interlock", "support_interface_interlock_layers", "support_interface_interlock_beam_lines" })
            toggle_field(el, interlock_editable);
    }

    // Orca #10312: the fuzzy skin rows show unless fuzzy skin is Disabled. "None (allow paint)"
    // keeps them: it still gets fuzzy skin wherever it is painted on.
    const bool has_fuzzy_skin = config->opt_enum<FuzzySkinType>("fuzzy_skin") != FuzzySkinType::Disabled_fuzzy;
    for (auto el : {"fuzzy_skin_mode", "fuzzy_skin_noise_type", "fuzzy_skin_point_distance", "fuzzy_skin_thickness", "fuzzy_skin_first_layer"})
        toggle_line(el, has_fuzzy_skin);

    NoiseType fuzzy_skin_noise_type = config->opt_enum<NoiseType>("fuzzy_skin_noise_type");
    const bool is_ripple = fuzzy_skin_noise_type == NoiseType::Ripple;
    toggle_line("fuzzy_skin_scale", fuzzy_skin_noise_type != NoiseType::Classic && !is_ripple && has_fuzzy_skin);
    toggle_line("fuzzy_skin_octaves", fuzzy_skin_noise_type != NoiseType::Classic && fuzzy_skin_noise_type != NoiseType::Voronoi && !is_ripple && has_fuzzy_skin);
    toggle_line("fuzzy_skin_persistence", (fuzzy_skin_noise_type == NoiseType::Perlin || fuzzy_skin_noise_type == NoiseType::Billow) && !is_ripple && has_fuzzy_skin);
    toggle_line("fuzzy_skin_ripples_per_layer", is_ripple && has_fuzzy_skin);
    toggle_line("fuzzy_skin_ripple_offset", is_ripple && has_fuzzy_skin);
    toggle_line("fuzzy_skin_layers_between_ripple_offset", is_ripple && has_fuzzy_skin);
    // The overhang skip reuses the lower-layer polygons of overhang wall detection; without it
    // there is nothing to act on. It is NOT gated on "None": that still gets fuzzy skin wherever
    // it is painted on. Only Disabled (#10312, paint ignored too) hides it.
    toggle_line("fuzzy_skin_skip_overhangs", config->opt_bool("detect_overhang_wall") && has_fuzzy_skin);

    bool have_arachne = config->opt_enum<PerimeterGeneratorType>("wall_generator") == PerimeterGeneratorType::Arachne;
    for (auto el : { "wall_transition_length", "wall_transition_filter_deviation", "wall_transition_angle",
        "min_feature_size", "min_length_factor", "min_bead_width", "wall_distribution_count", "initial_layer_min_bead_width",
        "wall_maximum_resolution", "wall_maximum_deviation", "min_odd_wall_line_width", "min_even_wall_line_width"})
        toggle_line(el, have_arachne);
    toggle_field("detect_thin_wall", !have_arachne);
    // EdgeSlicer, Fine detail: the level works on both generators (on Classic it detects thin walls); its two floors
    // are Arachne's, and the floors and the speed only act while a level is chosen.
    if (config->has("fine_detail")) {
        const bool fine_detail_on = config->opt_enum<FineDetailLevel>("fine_detail") != FineDetailLevel::Off;
        for (auto el : { "thin_feature_line_width", "thin_feature_min_size" }) {
            toggle_line(el, have_arachne);
            toggle_field(el, fine_detail_on);
        }
        toggle_field("fine_detail_speed", fine_detail_on);
    }

    // Orca
    auto is_role_based_wipe_speed = config->opt_bool("role_based_wipe_speed");
    toggle_field("wipe_speed",!is_role_based_wipe_speed);

    const bool have_wipe_inward = config->opt_bool("wipe_inward");
    toggle_line("wipe_inward_distance", have_wipe_inward);

    for (auto el : {"accel_to_decel_enable", "accel_to_decel_factor"})
        toggle_line(el, gcf_is_klipper);
    if(gcf_is_klipper)
        toggle_field("accel_to_decel_factor", config->opt_bool("accel_to_decel_enable", 0));

    // Only Klipper's EXCLUDE_OBJECT_DEFINE carries the outline.
    toggle_line("exclude_object_tolerance", gcf_is_klipper && config->opt_bool("exclude_object"));

    bool have_make_overhang_printable = config->opt_bool("make_overhang_printable");
    toggle_line("make_overhang_printable_angle", have_make_overhang_printable);
    toggle_line("make_overhang_printable_hole_size", have_make_overhang_printable);

    // Orca: the one-wall options act on top/bottom surfaces, which exist only with a shell. An unfilled surface
    // (0% surface density) is still a surface, so these are gated on the layer counts alone.
    toggle_line("only_one_wall_first_layer", has_bottom_shell);
    toggle_line("only_one_wall_bottom", has_bottom_shell);
    toggle_line("only_one_wall_top", has_top_shell_layers);
    toggle_line("min_width_top_surface", (has_top_shell_layers && config->opt_bool("only_one_wall_top")) || (has_bottom_shell && config->opt_bool("only_one_wall_bottom")) || ((config->opt_float("min_length_factor") > 0.5f) && have_arachne)); // 0.5 is default value

    for (auto el : { "hole_to_polyhole_threshold", "hole_to_polyhole_twisted", "hole_to_polyhole_max_edges" })
        toggle_line(el, config->opt_bool("hole_to_polyhole"));

    // Bambu Studio 2.9.1 (ConfigManipulation.cpp:1169-1172).
    if (config->has("enable_circle_compensation")) {
        const bool circle_compensation = config->opt_bool("enable_circle_compensation");
        toggle_field("xy_hole_compensation", !circle_compensation);
        toggle_field("xy_contour_compensation", !circle_compensation);
        toggle_line("circle_compensation_manual_offset", circle_compensation);
        toggle_line("apply_scarf_seam_on_circles", circle_compensation);
    }

    bool has_detect_overhang_wall = config->opt_bool("detect_overhang_wall");
    toggle_line("unsupported_wall_last", has_detect_overhang_wall);
    bool has_overhang_reverse     = config->opt_bool("overhang_reverse");
    bool force_wall_direction     = config->opt_enum<WallDirection>("wall_direction") != WallDirection::Auto;
    bool allow_overhang_reverse   = !has_spiral_vase && !force_wall_direction;
    toggle_line("overhang_reverse", allow_overhang_reverse);
    toggle_line("overhang_reverse_internal_only", allow_overhang_reverse && has_overhang_reverse);
    bool has_overhang_reverse_internal_only = config->opt_bool("overhang_reverse_internal_only");
    if (has_overhang_reverse_internal_only){
        DynamicPrintConfig new_conf = *config;
        new_conf.set_key_value("overhang_reverse_threshold", new ConfigOptionFloatOrPercent(0,true));
        apply(config, &new_conf);
    }
    toggle_line("overhang_reverse_threshold", has_detect_overhang_wall && allow_overhang_reverse && has_overhang_reverse && !has_overhang_reverse_internal_only);
    toggle_line("timelapse_type", is_BBL_Printer);


    bool have_small_area_infill_flow_compensation = config->opt_bool("small_area_infill_flow_compensation");
    toggle_line("small_area_infill_flow_compensation_model", have_small_area_infill_flow_compensation);


    toggle_field("seam_slope_type", !has_spiral_vase);
    bool has_seam_slope = !has_spiral_vase && config->opt_enum<SeamScarfType>("seam_slope_type") != SeamScarfType::None;
    toggle_line("seam_slope_conditional", has_seam_slope);
    toggle_line("seam_slope_start_height", has_seam_slope);
    toggle_line("seam_slope_entire_loop", has_seam_slope);
    toggle_line("seam_slope_min_length", has_seam_slope);
    toggle_line("seam_slope_steps", has_seam_slope);
    toggle_line("seam_slope_inner_walls", has_seam_slope);
    toggle_line("scarf_joint_speed", has_seam_slope);
    toggle_line("scarf_joint_flow_ratio", has_seam_slope);
    toggle_field("seam_slope_min_length", !config->opt_bool("seam_slope_entire_loop"));
    toggle_line("scarf_angle_threshold", has_seam_slope && config->opt_bool("seam_slope_conditional"));
    toggle_line("scarf_overhang_threshold", has_seam_slope && config->opt_bool("seam_slope_conditional"));

    // Paint Depth Stage 1: the walls/mm value fields are only meaningful for their own
    // mode - grey out whichever one paint_depth_mode isn't currently using.
    auto paint_depth_mode = config->opt_enum<PaintDepthMode>("paint_depth_mode");
    toggle_line("paint_depth_walls", paint_depth_mode == PaintDepthMode::pdmWalls);
    toggle_line("paint_depth_mm", paint_depth_mode == PaintDepthMode::pdmMillimeters);
    // Paint Depth Stage 2 (Task 3 item 2): the sparse-infill override only has an effect on
    // a bounded claim (see PrintApply.cpp's generate_print_object_regions /
    // verify_update_print_object_regions), so grey it out in "Unlimited" mode.
    toggle_line("paint_infill_override", paint_depth_mode != PaintDepthMode::pdmUnlimited);
    // Follow-up (item 1, shell-setting-and-gapfill-report.md): same rationale as
    // paint_infill_override above - has_bounded_paint_depth() (Print.hpp) is false for the
    // whole object outside bounded mode, so the option has no effect there either.
    toggle_line("paint_depth_solid_interfaces", paint_depth_mode != PaintDepthMode::pdmUnlimited);

    bool use_beam_interlocking = config->opt_bool("interlocking_beam");
    toggle_line("mmu_segmented_region_interlocking_depth", !use_beam_interlocking);
    toggle_line("interlocking_beam_width", use_beam_interlocking);
    toggle_line("interlocking_orientation", use_beam_interlocking);
    toggle_line("interlocking_beam_layer_count", use_beam_interlocking);
    toggle_line("interlocking_depth", use_beam_interlocking);
    toggle_line("interlocking_boundary_avoidance", use_beam_interlocking);

    bool lattice_options = config->opt_enum<InfillPattern>("sparse_infill_pattern") == InfillPattern::ipLateralLattice;
    for (auto el : { "lateral_lattice_angle_1", "lateral_lattice_angle_2"})
        toggle_line(el, lattice_options);

    // Adaptative Cubic and support cubic infill patterns do not support infill rotation.
    bool FillAdaptive = (pattern == InfillPattern::ipAdaptiveCubic || pattern == InfillPattern::ipSupportCubic);

    //Orca: disable infill_direction/solid_infill_direction if sparse_infill_rotate_template/solid_infill_rotate_template is not empty value and adaptive cubic/support cubic infill pattern is not selected
    toggle_field("sparse_infill_rotate_template", !FillAdaptive);
    toggle_field("infill_direction", config->opt_string("sparse_infill_rotate_template") == "" && !FillAdaptive);
    toggle_field("solid_infill_direction", config->opt_string("solid_infill_rotate_template") == "");


    toggle_line("infill_overhang_angle", config->opt_enum<InfillPattern>("sparse_infill_pattern") == InfillPattern::ipLateralHoneycomb);

    bool lightning_options = config->opt_enum<InfillPattern>("sparse_infill_pattern") == InfillPattern::ipLightning && have_infill;
    for (auto el : { "lightning_overhang_angle", "lightning_prune_angle", "lightning_straightening_angle" })
        toggle_line(el, lightning_options);

    // Object filament overrides PR 6: grey out the override values that cannot act. With firmware retraction the printer
    // keeps the retraction length and speeds (D12); wipe set Off leaves the wipe values unused; z-hop 0 leaves the lift
    // type and heights unused. Greyed, not hidden, so the values stay visible.
    {
        const auto *fw = preset_bundle->printers.get_edited_preset().config.option<ConfigOptionBool>("use_firmware_retraction");
        const bool  own_retraction = fw == nullptr || !fw->value;
        for (auto el : { "obj_retraction_length", "obj_retraction_speed", "obj_deretraction_speed" })
            toggle_field(el, own_retraction);
        const ConfigOption *wipe     = config->option("obj_wipe");
        const bool          wipe_off = wipe != nullptr && wipe->getInt() == int(FilamentOverrideSwitch::Off);
        for (auto el : { "obj_wipe_distance", "obj_retract_before_wipe" })
            toggle_field(el, !wipe_off);
        const ConfigOption *z_hop     = config->option("obj_z_hop");
        const bool          z_hop_off = z_hop != nullptr && z_hop->getFloat() == 0.;
        for (auto el : { "obj_z_hop_types", "obj_retract_lift_above", "obj_retract_lift_below" })
            toggle_field(el, !z_hop_off);
    }
}

void ConfigManipulation::update_print_sla_config(DynamicPrintConfig* config, const bool is_global_config/* = false*/)
{
    double head_penetration = config->opt_float("support_head_penetration");
    double head_width = config->opt_float("support_head_width");
    if (head_penetration > head_width) {
        //wxString msg_text = _(L("Head penetration should not be greater than the head width."));
        wxString msg_text = "Head penetration should not be greater than the head width.";

        //MessageDialog dialog(m_msg_dlg_parent, msg_text, _(L("Invalid Head penetration")), wxICON_WARNING | wxOK);
        MessageDialog dialog(m_msg_dlg_parent, msg_text, "Invalid Head penetration", wxICON_WARNING | wxOK);
        DynamicPrintConfig new_conf = *config;
        if (dialog.ShowModal() == wxID_OK) {
            new_conf.set_key_value("support_head_penetration", new ConfigOptionFloat(head_width));
            apply(config, &new_conf);
        }
    }

    double pinhead_d = config->opt_float("support_head_front_diameter");
    double pillar_d = config->opt_float("support_pillar_diameter");
    if (pinhead_d > pillar_d) {
        //wxString msg_text = _(L("Pinhead diameter should be smaller than the pillar diameter."));
        wxString msg_text = "Pinhead diameter should be smaller than the pillar diameter.";

        //MessageDialog dialog(m_msg_dlg_parent, msg_text, _(L("Invalid pinhead diameter")), wxICON_WARNING | wxOK);
        MessageDialog dialog(m_msg_dlg_parent, msg_text, "Invalid pinhead diameter", wxICON_WARNING | wxOK);

        DynamicPrintConfig new_conf = *config;
        if (dialog.ShowModal() == wxID_OK) {
            new_conf.set_key_value("support_head_front_diameter", new ConfigOptionFloat(pillar_d / 2.0));
            apply(config, &new_conf);
        }
    }
}

void ConfigManipulation::toggle_print_sla_options(DynamicPrintConfig* config)
{
    bool supports_en = config->opt_bool("supports_enable");

    toggle_field("support_head_front_diameter", supports_en);
    toggle_field("support_head_penetration", supports_en);
    toggle_field("support_head_width", supports_en);
    toggle_field("support_pillar_diameter", supports_en);
    toggle_field("support_small_pillar_diameter_percent", supports_en);
    toggle_field("support_max_bridges_on_pillar", supports_en);
    toggle_field("support_pillar_connection_mode", supports_en);
    toggle_field("support_buildplate_only", supports_en);
    toggle_field("support_base_diameter", supports_en);
    toggle_field("support_base_height", supports_en);
    toggle_field("support_base_safety_distance", supports_en);
    toggle_field("support_critical_angle", supports_en);
    toggle_field("support_max_bridge_length", supports_en);
    toggle_field("support_max_pillar_link_distance", supports_en);
    toggle_field("support_points_density_relative", supports_en);
    toggle_field("support_points_minimal_distance", supports_en);

    bool pad_en = config->opt_bool("pad_enable");

    toggle_field("pad_wall_thickness", pad_en);
    toggle_field("pad_wall_height", pad_en);
    toggle_field("pad_brim_size", pad_en);
    toggle_field("pad_max_merge_distance", pad_en);
 // toggle_field("pad_edge_radius", supports_en);
    toggle_field("pad_wall_slope", pad_en);
    toggle_field("pad_around_object", pad_en);
    toggle_field("pad_around_object_everywhere", pad_en);

    bool zero_elev = config->opt_bool("pad_around_object") && pad_en;

    toggle_field("support_object_elevation", supports_en && !zero_elev);
    toggle_field("pad_object_gap", zero_elev);
    toggle_field("pad_around_object_everywhere", zero_elev);
    toggle_field("pad_object_connector_stride", zero_elev);
    toggle_field("pad_object_connector_width", zero_elev);
    toggle_field("pad_object_connector_penetration", zero_elev);
}

int ConfigManipulation::show_spiral_mode_settings_dialog(bool is_object_config)
{
    wxString msg_text = _(L("Spiral mode only works when wall loops is 1, support is disabled, top shell layers is 0, sparse infill density is 0 and timelapse type is traditional."));
    msg_text += " " + _(L("Side stabilizers and support fins must be off too."));
    auto printer_structure_opt = wxGetApp().preset_bundle->printers.get_edited_preset().config.option<ConfigOptionEnum<PrinterStructure>>("printer_structure");
    if (printer_structure_opt && printer_structure_opt->value == PrinterStructure::psI3) {
        msg_text += _(L(" But machines with I3 structure will not generate timelapse videos."));
    }
    if (!is_object_config)
        msg_text += "\n\n" + _(L("Change these settings automatically?\n"
            "Yes - Change these settings and enable spiral mode automatically\n"
            "No  - Give up using spiral mode this time"));

    MessageDialog dialog(m_msg_dlg_parent, msg_text, "",
        wxICON_WARNING | (!is_object_config ? wxYES | wxNO : wxOK));
    is_msg_dlg_already_exist = true;
    auto answer = dialog.ShowModal();
    is_msg_dlg_already_exist = false;
    if (is_object_config)
        answer = wxID_YES;
    return answer;
}

bool ConfigManipulation::get_temperature_range(DynamicPrintConfig *config, int &range_low, int &range_high)
{
    bool range_low_exist = false, range_high_exist = false;
    if (config->has("nozzle_temperature_range_low")) {
        range_low       = config->opt_int("nozzle_temperature_range_low", (unsigned int) 0);
        range_low_exist       = true;
    }
    if (config->has("nozzle_temperature_range_high")) {
        range_high       = config->opt_int("nozzle_temperature_range_high", (unsigned int) 0);
        range_high_exist       = true;
    }
    return range_low_exist && range_high_exist;
}

// EdgeSlicer: the interlock weaves the interface layers under the model-facing one, so it needs
// 1 + woven layers top interface layers. Asked only on an interactive change to the interlock
// switch or its woven layers (Tab::on_value_change), never while a preset or project loads, and
// either answer leaves values that do not ask again (raised layers, or the interlock off). Where
// the dialog never runs (a loaded project, the CLI) the slicer keeps its own fallback:
// SupportParameters leaves the weave off when the interface layers are too few.
bool ConfigManipulation::check_support_interlock_interface_layers(DynamicPrintConfig *config)
{
    if (is_msg_dlg_already_exist || config == nullptr)
        return false;
    for (const char *key : { "support_interface_interlock", "support_interface_interlock_layers", "support_interface_top_layers" })
        if (! config->has(key))
            return false;
    const int bottom = config->has("support_interface_bottom_layers") ? config->opt_int("support_interface_bottom_layers") : -1;
    const InterlockInterfaceRaise raise = interlock_interface_raise(config->opt_bool("support_interface_interlock"),
                                                                    config->opt_int("support_interface_interlock_layers"),
                                                                    config->opt_int("support_interface_top_layers"), bottom);
    if (! raise.needed)
        return false;

    wxString msg_text = format_wxstr(_L("Interlock needs %1% interface layers: the top layer that touches the model and %2% woven layers. "
                                        "Raise Top interface layers from %3% to %1%?"),
                                     raise.top_to, raise.top_to - 1, raise.top_from);
    if (raise.raise_bottom)
        msg_text += "\n" + format_wxstr(_L("Bottom interface layers are raised from %1% to %2% as well."), raise.bottom_from, raise.bottom_to);
    msg_text += "\n\n" + _L("Yes - Raise the interface layers\n"
                            "No  - Turn the interlock off");
    MessageDialog      dialog(m_msg_dlg_parent, msg_text, "", wxICON_WARNING | wxYES | wxNO);
    DynamicPrintConfig new_conf = *config;
    is_msg_dlg_already_exist    = true;
    if (dialog.ShowModal() == wxID_YES) {
        new_conf.set_key_value("support_interface_top_layers", new ConfigOptionInt(raise.top_to));
        if (raise.raise_bottom)
            new_conf.set_key_value("support_interface_bottom_layers", new ConfigOptionInt(raise.bottom_to));
    } else {
        new_conf.set_key_value("support_interface_interlock", new ConfigOptionBool(false));
    }
    apply(config, &new_conf);
    is_msg_dlg_already_exist = false;
    return true;
}

// EdgeSlicer: interlock and support filament matching both stay enabled (a greyed switch gave no
// reason); turning one on while the other is on asks which to keep. Only called from
// Tab::on_value_change for those two keys, so never during a preset or project load; a loaded
// config with both on slices with matching and the weave off (SupportParameters).
bool ConfigManipulation::check_support_interlock_matching(DynamicPrintConfig *config, const std::string &changed_key)
{
    if (is_msg_dlg_already_exist || config == nullptr ||
        ! config->has("support_interface_interlock") || ! config->has("support_filament_matching"))
        return false;
    const bool interlock_on = config->opt_bool("support_interface_interlock");
    const bool matching_on  = config->opt_bool("support_filament_matching");
    if (! resolve_interlock_matching(changed_key, interlock_on, matching_on, true).ask)
        return false;
    // The interlock row is hidden while the interface shares the body's filament (it does nothing
    // then); don't ask about a switch the user cannot see.
    if (changed_key == "support_filament_matching" && config->has("support_interface_filament") && config->has("support_filament")) {
        const int iface = config->opt_int("support_interface_filament");
        if (iface == 0 || iface == config->opt_int("support_filament"))
            return false;
    }

    const bool interlock_changed = changed_key == "support_interface_interlock";
    wxString msg_text = interlock_changed ?
        _L("Interlock and support filament matching cannot run together. Turn off matching and keep interlock?") :
        _L("Support filament matching and interlock cannot run together. Turn off interlock and keep matching?");
    msg_text += "\n\n" + (interlock_changed ?
        _L("Yes - Turn off support filament matching and keep interlock\n"
           "No  - Keep support filament matching and turn interlock off") :
        _L("Yes - Turn off interlock and keep support filament matching\n"
           "No  - Keep interlock and turn support filament matching off"));
    MessageDialog dialog(m_msg_dlg_parent, msg_text, "", wxICON_WARNING | wxYES | wxNO);
    is_msg_dlg_already_exist = true;
    const bool keep_changed = dialog.ShowModal() == wxID_YES;
    const InterlockMatchingResolution r = resolve_interlock_matching(changed_key, interlock_on, matching_on, keep_changed);
    DynamicPrintConfig new_conf = *config;
    new_conf.set_key_value("support_interface_interlock", new ConfigOptionBool(r.interlock_on));
    new_conf.set_key_value("support_filament_matching", new ConfigOptionBool(r.matching_on));
    apply(config, &new_conf);
    is_msg_dlg_already_exist = false;
    return true;
}

// EdgeSlicer: the session's "No" answers to the top-Z-0 offer, shared by every tab (process,
// plate, object, part) and cleared when a project is loaded or created (Plater::priv::reset).
static TopZZeroPromptMemory &top_z_zero_prompt_memory()
{
    static TopZZeroPromptMemory memory;
    return memory;
}

void ConfigManipulation::clear_session_prompts()
{
    top_z_zero_prompt_memory().clear();
}

// EdgeSlicer: the Bambu Studio "support material for the support interface" suggestion, minus its
// trap. Bambu Studio asked on every change of the interface filament to a support material and had
// no way to keep a top Z gap; this asks for any interface filament that differs from the print's,
// remembers a No per filament pair, and stays quiet while the distance itself is edited, during
// loads, at a distance of 0 and with supports off (rules: Support/SupportInterfaceRules.hpp).
bool ConfigManipulation::offer_support_top_z_zero(DynamicPrintConfig *config, const std::string &changed_key)
{
    if (is_msg_dlg_already_exist || config == nullptr)
        return false;
    for (const char *key : { "support_interface_filament", "support_top_z_distance", "enable_support" })
        if (! config->has(key))
            return false;

    TopZZeroPromptMemory::Inputs in;
    in.changed_key        = changed_key;
    in.supports_used      = config->opt_bool("enable_support") || (config->has("raft_layers") && config->opt_int("raft_layers") > 0);
    in.filament_matching  = config->has("support_filament_matching") && config->opt_bool("support_filament_matching");
    in.interface_filament = config->opt_int("support_interface_filament");
    in.print_filament     = support_print_filament(config->has("wall_filament") ? config->opt_int("wall_filament") : 0,
                                                   config->has("extruder") ? config->opt_int("extruder") : 0);
    in.top_z_distance     = config->opt_float("support_top_z_distance");
    if (! top_z_zero_prompt_memory().should_offer(in))
        return false;

    // A filament marked as support material gets the rest of Bambu Studio's soluble recipe too.
    const bool support_material = is_support_filament(in.interface_filament - 1);
    wxString   msg_text = _L("The support interface uses a different filament. "
                             "Set the top Z distance to 0 for a soluble/breakaway-style interface?");
    if (support_material)
        msg_text += "\n" + _L("The interface filament is a support material, so 0 interface spacing, the interlaced rectilinear "
                              "pattern and no independent support layer height are set as well.");
    msg_text += "\n\n" + _L("Yes - Set the top Z distance to 0\n"
                            "No  - Keep the current distance (not asked again for these filaments)");
    MessageDialog      dialog(m_msg_dlg_parent, msg_text, _L("Suggestion"), wxICON_WARNING | wxYES | wxNO);
    is_msg_dlg_already_exist = true;
    const bool yes = dialog.ShowModal() == wxID_YES;
    bool       changed = false;
    if (yes) {
        DynamicPrintConfig new_conf = *config;
        new_conf.set_key_value("support_top_z_distance", new ConfigOptionFloat(0));
        if (support_material) {
            if (config->has("support_interface_spacing"))
                new_conf.set_key_value("support_interface_spacing", new ConfigOptionFloat(0));
            if (config->has("support_interface_pattern"))
                new_conf.set_key_value("support_interface_pattern",
                                       new ConfigOptionEnum<SupportMaterialInterfacePattern>(SupportMaterialInterfacePattern::smipRectilinearInterlaced));
            if (config->has("independent_support_layer_height"))
                new_conf.set_key_value("independent_support_layer_height", new ConfigOptionBool(false));
        }
        apply(config, &new_conf);
        changed = true;
    } else {
        top_z_zero_prompt_memory().remember_no(in.interface_filament, in.print_filament);
    }
    is_msg_dlg_already_exist = false;
    return changed;
}


} // GUI
} // Slic3r
