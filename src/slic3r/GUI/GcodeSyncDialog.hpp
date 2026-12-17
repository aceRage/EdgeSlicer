#pragma once

// Printer G-code sync, GUI side (tests/design_printer_gcode_sync.md, PR 1): the status of a copied
// printer's machine G-code fields, "Compare with system", the review dialog for G-code updates of
// edited fields, and the startup notice. The classification itself is libslic3r/PresetGcodeSync.
//
// Nothing here writes a preset file. "Apply update" and "Use system G-code" put the new text into
// the printer as an unsaved edit (the normal dirty-preset flow); "Keep mine" is remembered in the
// app config per printer, field and system text, so the notice does not come back until the
// system text changes again.
//
// PR 3: copied filaments get the same for their filament G-code (Filament settings > Advanced), and
// a printer with no system parent (detached, Create Printer) is offered a link to the closest system
// printer (offer_link). Linking is an unsaved edit too.

#include "GUI_Utils.hpp"

#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetGcodeSync.hpp"

#include <string>
#include <utility>
#include <vector>

class wxChoice;
class wxWindow;

namespace Slic3r {
namespace GUI {

namespace GcodeSyncUi {

using GcodeSync::FieldStatus;

// The shipped history the preset bundle uses.
const GcodeSync::History &history();

// The field's name as Printer settings > Machine G-code shows it.
wxString field_label(const std::string &key);
// One short line for the field's state, "Word: detail.", e.g. "Update available: merges cleanly."
wxString state_text(const FieldStatus &st, bool kept);
// A longer explanation for the review dialog (empty for most states).
wxString state_detail(const FieldStatus &st);

// "Keep mine" for this printer and field, for the system text it is compared with now.
bool is_kept(const std::string &printer, const FieldStatus &st);
void set_kept(const std::string &printer, const FieldStatus &st);

// The fields of a user printer (or filament) that do not follow the parent: of the edited config when
// the preset is the selected one, else of the saved preset. Empty for a system preset or one without
// a system parent.
std::vector<FieldStatus> preset_fields(Preset::Type type, const std::string &name);
inline std::vector<FieldStatus> printer_fields(const std::string &printer) { return preset_fields(Preset::TYPE_PRINTER, printer); }

// User printers (or filaments) with at least one field that does not follow the parent, with those fields.
std::vector<std::pair<std::string, std::vector<FieldStatus>>> scan_all(Preset::Type type = Preset::TYPE_PRINTER);

// After the main window is up: one notice when Edge changed the G-code of printers whose G-code
// the user edited (and when clean merges were applied automatically). Once per system text.
void notify_at_startup();

// After a 3MF project is loaded (PR 2, D7: warning only): one notice when the project's printer G-code
// is an earlier system text or an edit of one with an update, with "Compare". Nothing is changed;
// fields the user chose to keep are left out.
void notify_loaded_project();

// Side by side: the field as it is against the parent's current text.
void compare_with_system(wxWindow *parent, const std::string &printer, const FieldStatus &st);

// The review dialog for one printer (or filament); applies the choices. A printer with no system
// parent is offered the link instead (offer_link).
void review(wxWindow *parent, const std::string &name, Preset::Type type = Preset::TYPE_PRINTER);

// PR 3 (D8): a printer with no system parent. One line for the G-code tab: the closest system printer.
wxString link_text(const std::vector<GcodeSync::AttachCandidate> &candidates);
// Asks which system printer to link to (when several tie) and whether to link; on yes, links the
// printer as an unsaved edit (GcodeSync::link_to_system). Nothing happens without the click.
void offer_link(wxWindow *parent, const std::string &printer);

} // namespace GcodeSyncUi

class GcodeSyncDialog : public DPIDialog
{
public:
    enum class Choice { Leave, Apply, KeepMine, UseSystem };

    GcodeSyncDialog(wxWindow *parent, const std::string &printer, const std::vector<GcodeSync::FieldStatus> &fields,
                    Preset::Type type = Preset::TYPE_PRINTER);

    // One per field, in the order given.
    std::vector<Choice> choices() const;

protected:
    void on_dpi_changed(const wxRect &suggested_rect) override;

private:
    std::string                          m_printer;
    std::vector<GcodeSync::FieldStatus>  m_fields;
    std::vector<std::vector<Choice>>     m_options; // per field: what each entry of its wxChoice means
    std::vector<wxChoice *>              m_choices;
};

} // namespace GUI
} // namespace Slic3r
