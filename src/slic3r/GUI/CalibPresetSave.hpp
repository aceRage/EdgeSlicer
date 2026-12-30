#ifndef slic3r_GUI_CalibPresetSave_hpp_
#define slic3r_GUI_CalibPresetSave_hpp_

#include "libslic3r/Preset.hpp"

#include <functional>
#include <string>

#include <wx/string.h>

class TextInput;
class wxWindow;

namespace Slic3r {

class PresetBundle;

namespace GUI {

// Edge: what the "Save result" dialogs of the calibrations share (max flowrate, first layer).

using PresetChange = std::function<void(DynamicPrintConfig&)>;

// "Generic PLA @U1" -> "Generic PLA Max Flow @U1": the same preset on another printer needs one of its own.
std::string calibrated_preset_name(const Preset& stock, const std::string& suffix);

// Saves a changed copy of a stock (system or external) preset as a new user preset, which takes the stock one's place.
// The preset that was open stays open, with its unsaved edits. Tells the user, and returns false, when the name cannot be
// used or the preset could not be made.
bool save_stock_preset_as(wxWindow* parent, const wxString& title, Preset::Type type, const std::string& stock_name,
                          const std::string& new_name, const PresetChange& change);

// The preset of a filament slot (from 0), with its unsaved edits if the Filament tab has it open.
const Preset& calibration_filament(const PresetBundle& bundle, int slot);

// Shows the changed presets on their tab, in the sidebar and in the project's state.
void refresh_saved_presets(Preset::Type type, bool new_preset);

// "0.2" of 0.200, with a point in every language.
wxString trimmed_number(double value, int precision);
bool     read_number(const ::TextInput* field, double& value);

}} // namespace Slic3r::GUI

#endif // slic3r_GUI_CalibPresetSave_hpp_
