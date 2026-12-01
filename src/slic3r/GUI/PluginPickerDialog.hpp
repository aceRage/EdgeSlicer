#pragma once

// Picker for a plugin-backed setting (GUIType::plugin_picker), after Orca 2.5's PluginPickerDialog
// (capability list only). Flag ON only (EDGE_PYTHON_PLUGINS).

#include "GUI_Utils.hpp"
#include "Widgets/ComboBox.hpp"

#include "libslic3r/Config.hpp"
#include "slic3r/plugin/PluginPickerLogic.hpp"

#include <wx/string.h>

#include <string>
#include <vector>

class wxStaticText;

namespace Slic3r { namespace GUI {

class PluginPickerDialog : public DPIDialog
{
public:
    // `choices` comes from plugin_picker::choices_for(); the dialog only shows it.
    PluginPickerDialog(wxWindow* parent, const wxString& type_label, std::vector<plugin_picker::Choice> choices);

    // The chosen entry, or an empty Choice when nothing was picked.
    plugin_picker::Choice selected() const;

    void on_dpi_changed(const wxRect& suggested_rect) override {}

private:
    void update_description(int selection);

    std::vector<plugin_picker::Choice> m_choices;
    ComboBox*                          m_choice{nullptr};
    wxStaticText*                      m_description{nullptr};
};

// Opens the picker for a plugin_picker option and returns the chosen capability name, or "" when
// the user cancelled or no installed, enabled plugin offers that capability (a message says so).
// `selected` are the values already in the field, which the list leaves out.
std::string pick_plugin_capability(wxWindow* parent, const ConfigOptionDef& opt, const std::vector<std::string>& selected);

}} // namespace Slic3r::GUI
