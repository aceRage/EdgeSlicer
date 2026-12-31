#include "CalibPresetSave.hpp"

#include "GUI_App.hpp"
#include "I18N.hpp"
#include "MainFrame.hpp"
#include "MsgDialog.hpp"
#include "Plater.hpp"
#include "SavePresetDialog.hpp"
#include "Tab.hpp"
#include "Widgets/TextInput.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "slic3r/Utils/NetworkAgent.hpp"

#include <boost/algorithm/string/trim.hpp>

namespace Slic3r { namespace GUI {

namespace {

PresetCollection& collection(PresetBundle& bundle, Preset::Type type)
{
    return type == Preset::TYPE_FILAMENT ? bundle.filaments : type == Preset::TYPE_PRINT ? bundle.prints : bundle.printers;
}

} // namespace

const Preset& calibration_filament(const PresetBundle& bundle, int slot)
{
    if (slot >= 0 && size_t(slot) < bundle.filament_presets.size())
        if (const Preset* preset = bundle.filaments.find_preset(bundle.filament_presets[size_t(slot)], false))
            return *preset;
    return bundle.filaments.get_edited_preset();
}

std::string calibrated_preset_name(const Preset& stock, const std::string& suffix)
{
    const size_t at = stock.name.find('@');
    if (at == std::string::npos || at == 0)
        return stock.name + " " + suffix;
    std::string name = stock.name.substr(0, at);
    boost::trim(name);
    return name + " " + suffix + " " + stock.name.substr(at);
}

bool save_stock_preset_as(wxWindow* parent, const wxString& title, Preset::Type type, const std::string& stock_name,
                          const std::string& new_name, const PresetChange& change)
{
    PresetBundle&     bundle  = *wxGetApp().preset_bundle;
    PresetCollection& presets = collection(bundle, type);
    const Preset*     preset  = presets.find_preset(stock_name, false, true);
    if (preset == nullptr)
        return false;
    // As the other calibrations save a stock filament: a new user preset, which takes the stock one's place.
    if (const PresetNameCheck check = validate_preset_name(presets, new_name, std::string(), PresetNameUse::Rename);
        check.level != PresetNameCheck::Level::Ok) {
        MessageDialog(parent, preset_name_check_message(check, new_name), title, wxICON_WARNING | wxOK).ShowModal();
        return false;
    }
    const std::string stock   = stock_name; // the reference may point into the preset that moves below
    Preset            copy    = *preset;
    const Preset      open    = presets.get_edited_preset();
    const auto        unsaved = open.name == stock ? open.config.diff(copy.config) : t_config_option_keys();
    change(copy.config);
    presets.save_current_preset(new_name, false, false, &copy,
                                type == Preset::TYPE_FILAMENT ? &bundle.printers.get_selected_preset_base() : nullptr);
    Preset* created = presets.find_preset(new_name, false, true);
    if (created == nullptr) {
        MessageDialog(parent, _L("create new preset failed."), title, wxICON_WARNING | wxOK).ShowModal();
        return false;
    }
    created->sync_info = "create";
    if (wxGetApp().is_user_login())
        created->user_id = wxGetApp().getAgent()->get_user_id();
    created->save_info();
    bundle.update_compatible(PresetSelectCompatibleType::Never);
    wxGetApp().sidebar().update_presets_from_to(type, stock, new_name);
    // Saving opened the new preset. Unsaved edits of the one that was open stay.
    if (open.name != stock) {
        presets.select_preset_by_name(open.name, true);
        presets.get_edited_preset().config = open.config;
        // The new printer was selected above, so what suits the open one has to be worked out again.
        if (type == Preset::TYPE_PRINTER)
            bundle.update_compatible(PresetSelectCompatibleType::Never);
    } else if (!unsaved.empty()) {
        presets.get_edited_preset().config.apply_only(open.config, unsaved);
        change(presets.get_edited_preset().config);
    }
    refresh_saved_presets(type, true);
    return true;
}

void refresh_saved_presets(Preset::Type type, bool new_preset)
{
    if (Tab* tab = wxGetApp().get_tab(type)) {
        if (new_preset)
            tab->load_current_preset();
        else
            tab->reload_config();
        tab->update_dirty();
        tab->update();
    }
    wxGetApp().sidebar().update_presets(type);
    if (wxGetApp().mainframe != nullptr)
        wxGetApp().mainframe->update_side_preset_ui();
    if (wxGetApp().plater() != nullptr)
        wxGetApp().plater()->update_project_dirty_from_presets();
}

wxString trimmed_number(double value, int precision)
{
    wxString text = wxString::FromCDouble(value, precision);
    if (text.Contains(".")) {
        while (text.EndsWith("0"))
            text.RemoveLast();
        if (text.EndsWith("."))
            text.RemoveLast();
    }
    return text;
}

bool read_number(const ::TextInput* field, double& value)
{
    wxString text = const_cast<::TextInput*>(field)->GetTextCtrl()->GetValue();
    text.Replace(",", ".");
    text.Trim().Trim(false);
    return !text.empty() && text.ToCDouble(&value);
}

}} // namespace Slic3r::GUI
