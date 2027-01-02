#ifndef slic3r_Plater_hpp_
#define slic3r_Plater_hpp_

#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <functional>
#include <vector>
#include <boost/filesystem/path.hpp>

#include <wx/panel.h>
// BBS
#include <wx/notebook.h>

#include "Selection.hpp"
#include "MixedColorMatchHelpers.hpp"

#include "libslic3r/enum_bitmask.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/ExtruderAreas.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/SidebarSections.hpp"
#include "Jobs/Job.hpp"
#include "Jobs/Worker.hpp"
#include "Search.hpp"
#include "PartPlate.hpp"
#include "SlicedPlateCheck.hpp"
#include "Operations/PlateProblems.hpp"
#include "GUI_App.hpp"
#include "Jobs/PrintJob.hpp"
#include "Jobs/SendJob.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PrintBase.hpp"

#include "libslic3r/calib.hpp"
#include "libslic3r/FirstLayerTest.hpp"
#include "libslic3r/CutUtils.hpp"
#include "libslic3r/FlushVolCalc.hpp"

#define FILAMENT_SYSTEM_COLORS_NUM      16

class wxButton;
class ScalableButton;
class wxScrolledWindow;
class wxString;
class ComboBox;
class Button;

namespace Slic3r {

class BuildVolume;
enum class BuildVolume_Type : unsigned char;
class Model;
class ModelObject;
class ModelInstance;
class Print;
class SLAPrint;
//BBS: add partplatelist and SlicingStatusEvent
class PartPlateList;
class SlicingStatusEvent;
enum SLAPrintObjectStep : unsigned int;
enum class ConversionType : int;
class Ams;
struct NozzleStripInput;
struct NozzleStripTile;

using ModelInstancePtrs = std::vector<ModelInstance*>;


namespace UndoRedo {
    class Stack;
    enum class SnapshotType : unsigned char;
    struct Snapshot;
}

namespace GUI {

class MainFrame;
struct FilamentData;
class ConfigOptionsGroup;
class ObjectSettings;
class ObjectLayers;
class ObjectList;
class GLCanvas3D;
class Mouse3DController;
class NotificationManager;
class DailyTipsWindow;
struct Camera;
class GLToolbar;
class PlaterPresetComboBox;
class PrintHostSendDialog;
class CompactColumn;
class SidebarColumn;
class PartPlateList;

using t_optgroups = std::vector <std::shared_ptr<ConfigOptionsGroup>>;

class Plater;
enum class ActionButtonType : int;

#define EVT_PUBLISHING_START        1
#define EVT_PUBLISHING_STOP         2

//BBS: add EVT_SLICING_UPDATE declare here
wxDECLARE_EVENT(EVT_SLICING_UPDATE, Slic3r::SlicingStatusEvent);
wxDECLARE_EVENT(EVT_PUBLISH,        wxCommandEvent);
wxDECLARE_EVENT(EVT_OPEN_PLATESETTINGSDIALOG,        wxCommandEvent);
wxDECLARE_EVENT(EVT_REPAIR_MODEL,        wxCommandEvent);
wxDECLARE_EVENT(EVT_FILAMENT_COLOR_CHANGED,        wxCommandEvent);
wxDECLARE_EVENT(EVT_INSTALL_PLUGIN_NETWORKING,        wxCommandEvent);
wxDECLARE_EVENT(EVT_INSTALL_PLUGIN_HINT,        wxCommandEvent);
wxDECLARE_EVENT(EVT_UPDATE_PLUGINS_WHEN_LAUNCH,        wxCommandEvent);
wxDECLARE_EVENT(EVT_PREVIEW_ONLY_MODE_HINT,        wxCommandEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_COLOR_MODE_CHANGED,   SimpleEvent);
wxDECLARE_EVENT(EVT_PRINT_FROM_SDCARD_VIEW,   SimpleEvent);
wxDECLARE_EVENT(EVT_CREATE_FILAMENT, SimpleEvent);
wxDECLARE_EVENT(EVT_MODIFY_FILAMENT, SimpleEvent);
wxDECLARE_EVENT(EVT_FILAMENT_USAGE_CHANGED, SimpleEvent);
wxDECLARE_EVENT(EVT_ADD_FILAMENT, SimpleEvent);
wxDECLARE_EVENT(EVT_DEL_FILAMENT, SimpleEvent);
using ColorEvent = Event<wxColour>;
wxDECLARE_EVENT(EVT_ADD_CUSTOM_FILAMENT, ColorEvent);
const wxString DEFAULT_PROJECT_NAME = "Untitled";

class SidebarProps
{
public:
    static int TitlebarMargin();
    static int ContentMargin();
    static int IconSpacing();
    static int ElementSpacing();
    // The height of the sidebar's title bars and boxes in pixels: it follows the text size (SidebarLayout.hpp).
    static int RowHeight(const wxWindow *window);
};

class Sidebar : public wxPanel
{
    ConfigOptionMode    m_mode;
public:
    enum DockingState
    {
        None, Left, Right
    };

    Sidebar(Plater *parent);
    Sidebar(Sidebar &&) = delete;
    Sidebar(const Sidebar &) = delete;
    Sidebar &operator=(Sidebar &&) = delete;
    Sidebar &operator=(const Sidebar &) = delete;
    ~Sidebar();
    // Project strip P4: the window's ParamsPanel moves to the sidebar of the project shown.
    void detach_params_panel();
    void attach_params_panel();

    void create_printer_preset();
    void init_filament_combo(PlaterPresetComboBox **combo, const int filament_idx);
    void remove_unused_filament_combos(const size_t current_extruder_count);
    void update_all_preset_comboboxes(bool reload_printer_view = true);
    //void update_partplate(PartPlateList& list);
    void update_presets(Slic3r::Preset::Type preset_type);
    //BBS
    void update_presets_from_to(Slic3r::Preset::Type preset_type, std::string from, std::string to);

    void change_top_border_for_mode_sizer(bool increase_border);
    void msw_rescale();
    void sys_color_changed();
    void search();
    void jump_to_option(size_t selected);
    void jump_to_option(const std::string& opt_key, Preset::Type type, const std::wstring& category);
    // BBS. Add on_filaments_change() method.
    void on_filaments_change(size_t num_filaments);
    // Per-nozzle process P2: put 0-based filament `filament` on 1-based tool `tool` (0 = its own nozzle), and the
    // summary under the filament list.
    void set_filament_nozzle(size_t filament, int tool);
    void update_filament_nozzle_summary();
    // Per-nozzle process P5: pin 0-based filament `filament` to rack nozzle size `diameter` (0 = its extruder's nozzle).
    void set_filament_rack_pin(size_t filament, double diameter);
    // The current plate's manual filament map (1-based sides), empty on automatic grouping or before there is a plate.
    static std::vector<int> current_plate_manual_map();
    // Per-nozzle process P9: pin 0-based filament `filament` to rack slot `slot` (1-based, 0 = any slot of its size).
    void set_filament_rack_slot(size_t filament, int slot);
    // Per-nozzle process P9: the sidebar's "Edit / Add rack slots" for 0-based extruder `extruder` (the project's rack sizes).
    void edit_rack_nozzles(size_t extruder);
    // Per-nozzle process P9: the toolhead button beside each filament (toolchangers): its label and visibility, and a click.
    void update_filament_tool_buttons();
    wxWindow *make_filament_tool_button(int filament_idx);
    // Per-nozzle process P9: Left / Right per filament on Bambu's two-extruder machines (the plate's manual filament map), the
    // "Print on" menu (Auto / Left / Right and the rack's nozzles by size) and pinning a rack size.
    bool filament_sides_supported() const;
    // A single-extruder machine with a nozzle rack (Bambu H3C: nine slots): the filament badge shows Auto or the pinned slot, and
    // its list offers Auto, the rack's sizes and each slot (the same pins as the filament menu's "Rack nozzle size" / "Rack slot").
    bool filament_single_rack_supported() const;
    void append_filament_rack_menu(wxMenu *menu, size_t filament);
    int  filament_side(size_t filament) const; // 0 = auto, 1 = left, 2 = right
    void set_filament_side(size_t filament, int side);
    void set_filament_rack_size(size_t filament, size_t extruder, double diameter);
    void append_filament_side_menu(wxMenu *menu, size_t filament);
    // One choice of the side badge / "Print on" list: a side (0 auto, 1 left, 2 right) and, on a side whose rack holds several
    // sizes, a size (0 = any), with the list label, the badge text and the size's rack slots.
    struct SideChoice
    {
        int              side{ 0 };
        double           size{ 0. };
        wxString         label;
        wxString         badge;
        std::vector<int> slots;
    };
    std::vector<SideChoice> filament_side_choices() const;
    int                     filament_side_choice(size_t filament) const; // index into filament_side_choices()
    void                    apply_filament_side_choice(size_t filament, const SideChoice &choice);
    void cycle_filament_tool(size_t filament);
    // Per-nozzle process P7: give 0-based tool `tool` (-1 = every tool) a `diameter` nozzle in this project (0 = the
    // printer preset's size). The printer preset is not changed (project key nozzle_diameter_override).
    void set_tool_nozzle_size(int tool, double diameter);
    // After the project's nozzle sizes changed: remembered for the printer model, the sidebar, the filament lists, the
    // Tabs and the slice follow.
    void on_nozzle_sizes_changed();
    // After the nozzles were edited (strip picker, Extruder settings, sync from the printer): when every extruder now carries
    // one size and the selected system printer is another nozzle variant of the same model, select the variant of that size,
    // so the Plate's process list (and the filament lists) follow the nozzles. The project's rack is kept. Not for a printer
    // preset with unsaved changes or a user printer preset. Returns whether the printer changed.
    bool follow_nozzle_sizes_with_printer_variant();
    // "Sync nozzle sizes from printer" for a Bambu printer: the sizes the selected printer reports become the project's.
    void sync_nozzle_sizes_from_bambu_printer();
    // Nozzle strip (tests/design_bambu29_mixed_nozzle_compare.md section 4): its tiles (sizes, used state, filament dots), a
    // tile's menu and edit (the same project keys as P7 / P9), the Extruder Settings dialog, and the strip's sync.
    void refresh_nozzle_strip();
    // Refresh once after the current event (several changes in a row cost one refresh).
    void request_nozzle_strip_refresh();
    void on_nozzle_tile_clicked(int index);
    void edit_nozzle_tile(int index, double diameter, int volume_type);
    void show_extruder_settings_dialog();
    void sync_nozzles_from_strip();
    void relayout_printer_section();
    // The Printer section and the nozzle section inside it are folded or open as the settings say (AppConfig
    // "printer_section_collapsed", "nozzle_section_collapsed": the same in every project tab and after a restart).
    void apply_printer_section_folds();
    void set_printer_section_collapsed(bool collapsed);
    void set_nozzle_section_collapsed(bool collapsed);
    // The Printer title bar: the word "Printer", or while folded the printer's picture and name, with the plate and the nozzles in
    // the tooltip.
    void update_printer_title();
    // The folded nozzle section's line ("L 0.4 - R 6 x 0.4") and its tooltip.
    void update_nozzle_summary(const NozzleStripInput &in, const std::vector<NozzleStripTile> &tiles);
    // The section's sizes for the current DPI.
    void apply_printer_section_sizes();
    // The Filaments section is folded or open as the settings say (AppConfig "filament_section_collapsed").
    void apply_filament_section_fold();
    void set_filament_section_collapsed(bool collapsed);
    // Its sizes for the current DPI and text size; one filament's row.
    void apply_filament_section_sizes();
    void size_filament_row(PlaterPresetComboBox *combo);
    // The filament and Color Mixing lists in one or two columns, as `width` of the section allows, and as high as their rows;
    // for SidebarColumn::before_layout, as the other sections' parts that change with the width.
    void fit_filament_lists(int width);
    void fit_filament_nozzle_summary(int width);
    void fit_printer_section(int width);
    void fit_section(SidebarSections::Section section, int width);
    // What a filament's row needs to show a readable preset name.
    int  filament_row_width() const;
    // The Filaments title: which buttons show, and while folded the filaments' colours, with their names in the tooltip.
    void update_filament_title();
    void update_folded_filament_title();
    // The single nozzle's (or the notebook's) Diameter / Flow page: the section is as tall as its tallest page.
    void size_nozzle_notebook();
    // The Process section (ParamsPanel) and the scrolled sidebar after a part of the Process tab's header was shown, hidden or
    // changed height (the per-nozzle process chips), so the preset combo and page tabs move at once.
    void relayout_params_section();
    void change_filament(size_t from_id, size_t to_id);
    void merge_mixed_filament(size_t from_id, size_t to_id,
                              bool skip_update = false, bool skip_serialize = false);
    void add_filament();
    void delete_filament(size_t filament_id  = size_t(-1), int replace_filament_id = -1,
                         bool skip_dependency_check = false,
                         bool skip_update = false); // 0 base, -1 means default
    // on_progress (optional) is invoked once per physical-filament deletion inside the
    // batch loop, passing (current, total) where total = redundant physical count.
    // Callers that show a progress dialog map (current/total) to a percentage and
    // call progress.Update so the bar reflects real progress during the (potentially
    // many-second) deletion loop. Default-empty: existing callers see no change.
    void cleanup_unused_filaments_after_batch_match(const BatchMatchResult& match_result,
                                                    std::function<void(int /*current*/, int /*total*/)> on_progress = nullptr);
    void add_custom_filament(wxColour new_col);
    void scroll_filament_area_to_bottom();
    // Sizes the (height-capped, scrollable) filament list to its rows, up to a few, and lays the sidebar's scrolled area out
    // again. Every path that changes the rows, their pixel size or the sidebar this list sits in calls it.
    void update_filament_list_height();
    void edit_filament();
    // The filament slot the Filament tab edits (0-based), -1 when none was chosen yet.
    int  editing_filament_index() const;
    // RemoteAccess (phone filament settings): which slot the Filament tab edits, as edit_filament
    // sets it from the slot menu; -1 while the tab switches presets, so no slot follows it.
    void set_editing_filament(int index);

    void on_filaments_delete(size_t filament_id);
    void init_color_mix_panel(wxWindow* parent, wxSizer* sizer);
    void update_color_mix_panel();
    void update_mixed_filament_panel(bool sync_manager = true);
    std::vector<unsigned int> get_ui_ordered_filament_ids() const;
    // BBS
    void on_bed_type_change(BedType bed_type);
    // EdgeSlicer print modes: the Print mode row under the printer follows the printer and the project (shown only
    // for a printer with print_mode_support).
    void update_print_mode_panel();
    void load_ams_list(std::string const & device, MachineObject* obj);
    // Static: reads only the printer, so the unit tests can build it with no window.
    static std::map<int, DynamicPrintConfig> build_filament_ams_list(MachineObject* obj);
    void sync_ams_list();
    // No printer connected: offer the last AMS / nozzle snapshot seen for the selected printer (or
    // the newest one of this printer model) and load it as the AMS list. 1 = loaded (`as_of` is
    // the "<printer> as of <time>" text), 0 = the user declined, -1 = there is none.
    int load_ams_snapshot(const std::string &preferred_dev_id, wxString &as_of);
    void show_sync_filament_dialog();
    // Elegoo Centauri Carbon 1: the CANVAS trays into the same sync dialog (ElegooCanvasUI.hpp).
    void show_canvas_sync_dialog();
    // Creality K-series CFS: boxsInfo slots into the same sync dialog (MixedFilamentManager).
    void show_cfs_sync_dialog();
    // The colour-matching dialog and the project update both syncs share.
    void apply_machine_filament_sync(std::vector<FilamentData>& machineFilamentList, bool canvas_generic = false);
    // U1 multiACE: the spools loaded on multiACE into the project's filaments by tool number (MultiAceSyncDialog).
    void show_multiace_sync_dialog();
    // The end every filament sync shares once presets and colours are set (plater, tabs, combos, flushing, notice).
    void finish_filament_sync(size_t num_filaments, const std::string& slot0_matched_preset, const std::vector<size_t>& flush_slots,
                              const std::string& notice);
    // Point the "Filaments" row's sync button at the sync that fits the current
    // printer preset (Bambu AMS / Snapmaker dialog), or hide it for other vendors.
    void update_filament_sync_button();
    // Orca
    void show_SEMM_buttons(bool bshow);
    void update_dynamic_filament_list();

    void update_nozzle_settings(bool switch_machine = false);
    bool m_nozzle_strip_refresh_pending{ false };
    // Sets the per-nozzle Flow combos from the project nozzle_volume_type (after a device auto-match).
    void sync_nozzle_flow_combos();

    ObjectList*             obj_list();
    ObjectSettings*         obj_settings();
    ObjectLayers*           obj_layers();
    wxPanel*                scrolled_panel();
    // One section with its title: the window that moves as a whole.
    wxPanel*                section_panel(SidebarSections::Section section) const;
    // The columns the sections are in. Column 0 is in this window; the others are windows of their own, hidden while empty.
    SidebarColumn*          column(size_t index) const;
    wxWindow*               column_window(size_t index) const; // its pane: for 0 this window. Empty while the column is compact
    wxWindow*               column_window(SidebarSections::Section section) const; // also the parent of its dialogs
    const SidebarSections::Arrangement& arrangement() const;
    // Columns can lie over `view` (SidebarSections::is_compact()).
    void                    make_compact_columns(wxWindow *view);
    bool                    is_compact(size_t index) const;
    CompactColumn*          compact_column(size_t index) const; // the window a column is in while it is compact, or null
    SidebarColumn*          pane_column(size_t index) const;    // ... and in its pane
    // The windows only; Plater::priv shows and places the columns.
    void                    place_sections(const SidebarSections::Arrangement &arrangement, const SidebarSections::Placements &places);
    static wxString         section_title(SidebarSections::Section section);
    static wxString         section_move_label(SidebarSections::Move move);
    // The moves the menus show: Linux has no compact columns.
    static std::vector<SidebarSections::Move> section_moves();
    // As narrow as a section can be, and a column with its sections, without anything cut off.
    int                     min_section_width(SidebarSections::Section section) const;
    int                     min_column_width(size_t column) const;
    // The right-click menu of a section's title.
    void                    popup_section_menu(SidebarSections::Section section, wxWindow *title, const wxPoint &screen_pos);
    // A click on the title folds the section (or does nothing), a drag moves it. `may_press`: not everywhere in the title.
    static void             make_title_draggable(SidebarSections::Section section, wxWindow *title, const std::vector<wxWindow *> &parts,
                                                 std::function<void()> on_click, std::function<bool(const wxPoint &)> may_press = {});
    // After a change of the section's height or content.
    void                    relayout_section(SidebarSections::Section section);
    void                    relayout_sections();
    wxPanel* print_panel();
    wxPanel* filament_panel();

    ConfigOptionsGroup*     og_freq_chng_params(const bool is_fff);
    wxButton*               get_wiping_dialog_button();

    // BBS
    void                    enable_buttons(bool enable);
    void                    set_btn_label(const ActionButtonType btn_type, const wxString& label) const;
    bool                    show_reslice(bool show) const;
	bool                    show_export(bool show) const;
	bool                    show_send(bool show) const;
    bool                    show_eject(bool show)const;
	bool                    show_export_removable(bool show) const;
	bool                    get_eject_shown() const;
    bool                    is_multifilament();
    void                    update_mode();
    bool                    is_collapsed();
    void                    collapse(bool collapse);
    void                    update_searcher();
    void                    update_ui_from_settings();
	bool                    show_object_list(bool show) const;
    void                    finish_param_edit();
    void                    auto_calc_flushing_volumes(const int modify_id);
    void                    jump_to_object(ObjectDataViewModelNode* item);
    void                    can_search();
#ifdef _MSW_DARK_MODE
    void                    show_mode_sizer(bool show);
#endif

    std::vector<PlaterPresetComboBox*>&   combos_filament();
    // Ultra: the printer / process combos, so the phone API can select presets the way the sidebar does.
    PlaterPresetComboBox*           combo_printer();
    PlaterPresetComboBox*           combo_print();
    Search::OptionsSearcher&        get_searcher();
    std::string&                    get_search_line();
    void                            update_printer_thumbnail();
    const std::vector<std::string>& get_bed_type_combo_enum_values() const { return m_bed_type_combo_enum_values; }
    ComboBox*                       get_bed_type_combox() { return m_bed_type_list; }

protected:
    // The other columns too: what freezes the sidebar changes rows that may be in one of them.
    void DoFreeze() override;
    void DoThaw() override;

private:
    void fill_columns();

    struct priv;
    std::unique_ptr<priv> p;

    ComboBox* m_bed_type_list = nullptr;
    std::vector<std::string> m_bed_type_combo_enum_values;
    ScalableButton* connection_btn = nullptr;
    ScalableButton* machine_connecting_btn = nullptr;
};

class Plater: public wxPanel
{
public:
    using fs_path = boost::filesystem::path;
    enum class FilamentTempMixingState
    {
        Compatible,
        AllowedWarning,
        BlockedError
    };

    // Per-plate breakdown of used filaments that participate in a high/low
    // temperature mixing conflict. Slot numbers are 1-based to match what the
    // user sees in the UI. Vectors are sorted ascending and de-duplicated.
    struct FilamentTempMixingDetail {
        std::vector<int> high_temp_slots_1based;
        std::vector<int> low_temp_slots_1based;
    };

    // One plate's mixing detail, paired with its 1-based plate number.
    // Used to build the Slice All notification body.
    struct PlateMixingInfo {
        int                     plate_index_1based;
        FilamentTempMixingDetail detail;
    };

    // Per-plate breakdown of filaments whose flow ratio is 0 and would produce
    // zero extrusion. Slot numbers are 1-based to match the UI display.
    struct FlowRatioZeroDetail {
        std::vector<int> offender_slots_1based;
    };

    /// \brief Cold plate (CSP) per-plate compatibility state.
    enum class ColdPlateCompatState
    {
        /// \brief All used filaments compatible and no TPU in use.
        Compatible,
        /// \brief All used filaments compatible but TPU in use; non-blocking warning.
        SeriousWarning,
        /// \brief At least one used filament has zero cold-plate bed temperature; blocks slicing.
        BlockedError
    };

    /// \brief Aggregate per-plate cold-plate compatibility result, computed in one pass.
    /// \details Combines state with the data that produced it (unsupported filament slots,
    ///          TPU slots) so callers can render notifications without re-querying.
    ///          Slot lists are 1-based to match filament_display_label / FlowRatioZeroDetail.
    struct ColdPlateCompatResult
    {
        ColdPlateCompatState   state = ColdPlateCompatState::Compatible;
        std::vector<int>       unsupported_slots_1_based{};
        std::vector<int>       tpu_slots_1_based{};
        bool                   uses_tpu = false;
    };

    Plater(wxWindow *parent, MainFrame *main_frame);
    Plater(Plater &&) = delete;
    Plater(const Plater &) = delete;
    Plater &operator=(Plater &&) = delete;
    Plater &operator=(const Plater &) = delete;
    ~Plater() = default;

    bool Show(bool show = true);

    bool is_project_dirty() const;
    bool is_presets_dirty() const;
    void set_plater_dirty(bool is_dirty);
    void update_project_dirty_from_presets();
    // Orca #15916: reset per-plate bed type overrides the selected printer cannot use.
    void normalize_bed_types(bool multi_bed_changed);
    int  save_project_if_dirty(const wxString& reason);
    void reset_project_dirty_after_save();
    void reset_project_dirty_initial_presets();
#if ENABLE_PROJECT_DIRTY_STATE_DEBUG_WINDOW
    void render_project_state_debug_window() const;
#endif // ENABLE_PROJECT_DIRTY_STATE_DEBUG_WINDOW

    Sidebar& sidebar();
    const Model& model() const;
    Model& model();
    const Print& fff_print() const;
    Print& fff_print();
    const SLAPrint& sla_print() const;
    SLAPrint& sla_print();

    int new_project(bool skip_confirm = false, bool silent = false, const wxString& project_name = wxString(), bool reload_presets = true);
    // BBS: save & backup
    void load_project(wxString const & filename = "", wxString const & originfile = "-");

    // ---- Project strip (tests/design_multi_project_sidebar.md). P4: one live Plater per open project; MainFrame shows one,
    // wxGetApp().plater() is the one shown. ProjectStrip drives these. ----
    // True when this is the project on screen (wxGetApp().plater()).
    bool is_active_project() const;
    // MainFrame::activate_plater(): this project goes out of sight / comes back. Hidden, it keeps its model, undo history,
    // slice and preview; a slice running on it goes on, and what would touch the window or the app-global presets (the
    // slice / export completion handling, a scheduled re-apply of the presets) waits until it is shown again.
    void on_project_hidden();
    // Curved tops P3: Developer mode changed. Every plate's slice result is invalid (a curved block planned with
    // or without the developer overrides must be planned again before it can be exported or sent); a hidden
    // project re-applies when it is shown, the shown one now.
    void invalidate_slices_for_developer_mode();
    void on_project_shown();
    // Why the active project cannot be switched away from right now (a job holds the plate, a print or send is being
    // prepared, a Showcase video renders, a project loads, a tool is being edited); empty when it can. Closes an open tool
    // first.
    wxString project_swap_blocker();
    // Stops a running slice before the project is closed. True when one was running.
    bool     cancel_slicing_for_project_close();
    // Session restore: writes the project as File > Save writes it (project_park_save_strategy), quietly, without changing
    // its file name. False with the reason in `error`.
    bool save_project_snapshot(const std::string& snapshot_3mf, std::string& error);
    // Session restore: loads a snapshot into this (fresh, shown) Plater without asking anything and gives it back its file
    // name or Untitled name and its unsaved flag. False when nothing could be loaded.
    bool load_project_snapshot(const std::string& snapshot_3mf, const wxString& origin_path, const wxString& name, bool dirty, int plate);
    // Opens a project file (or a model file as a new project) in this fresh Plater without the save prompt. False when
    // nothing was loaded.
    bool load_project_unprompted(const wxString& filename);
    // True while load_project_snapshot() loads: load_files() stays quiet (no warnings, no untrusted-settings strip of the
    // project's own presets, no "keep my printer" switch).
    bool is_project_swap_loading() const { return m_project_swap_loading; }
    // Set by the strip for a whole switch or strip open. Opens arriving meanwhile (hub, Layerling or Vault "send to plate",
    // another instance) wait until it is over, then go to the project shown.
    static void set_project_switch_busy(bool busy) { s_project_switch_busy = busy; }
    static bool is_project_switch_busy() { return s_project_switch_busy; }
    // P2 strip badges: plates holding objects, and those of them with valid G-code.
    void count_sliced_plates(int& plates_with_objects, int& plates_sliced);
    // P2 live strip thumbnail: the current plate rendered as the 3MF thumbnail is (false when there is no canvas).
    bool render_current_plate_thumbnail(ThumbnailData& out, unsigned int size);
    // Changes whenever the project's model changes (a new undo snapshot, an undo or a redo, a new or loaded project).
    size_t project_change_marker() const;
    // The current plate holds an object (an empty plate's thumbnail renders nothing).
    bool current_plate_has_objects() const;
    // The slice thread is working (not finished and waiting for its result to be picked up): the strip's spinner for a
    // hidden project.
    bool is_slicing_in_background() const;
    // A hidden project's slice finished and its result waits for the project to be shown (the strip's tick for it).
    bool has_hidden_slice_result() const;
    int save_project(bool saveAs = false);
    // "Copy project to...": saves a copy, the open project keeps its file, name and state.
    int  copy_project();
    bool copy_project_to(const boost::filesystem::path &path);
    void set_opened_from_zip(bool opened);
    bool opened_from_zip() const;
    //BBS download project by project id
    void import_model_id(wxString download_info);
    void download_project(const wxString& project_id);
    void request_model_download(wxString url);
    void request_download_project(std::string project_id);
    // BBS: check snapshot
    bool up_to_date(bool saved, bool backup);

    bool open_3mf_file(const fs::path &file_path, bool from_url = false);
    int  get_3mf_file_count(std::vector<fs::path> paths);
    void add_file();
    // Returns false when no object was added (e.g. the user cancelled the load dialog).
    bool add_model(bool imperial_units = false, std::string fname = "");
    void import_zip_archive();
    void import_sl1_archive();
    void extract_config_from_project();
    void load_gcode();
    void load_gcode(const wxString& filename);
    // Edge MCP (project_open with a .gcode in agent test mode): load_gcode() without asking about unsaved changes, which
    // the caller has settled: they are dropped. False when the file is not on screen afterwards. The 3D view must be up.
    bool load_gcode_unprompted(const wxString& filename);
    void reload_gcode_from_disk();
    void refresh_print();

    void update_nozzle_settings();

    // SoftFever
    void calib_pa(const Calib_Params& params);
    void calib_flowrate(bool is_linear, int pass);
    // True from calib_flowrate() until other files are loaded, like the print's calibration mode
    bool is_flowrate_calib() const;
    void calib_temp(const Calib_Params& params);
    void calib_max_vol_speed(const Calib_Params& params);
    // Opens filament slot 1's preset in the Filament tab, asking about unsaved edits of another slot first. False = cancelled.
    bool calib_bind_filament_tab_to_slot_1();
    void calib_retraction(const Calib_Params& params);
    void calib_temp_retraction(const Calib_Params& params);
    void calib_VFA(const Calib_Params& params);
    void calib_input_shaping_freq(const Calib_Params& params);
    void calib_input_shaping_damp(const Calib_Params& params);
    void Calib_Cornering(const Calib_Params& params);
    void calib_ironing_flow(const Calib_Params& params);
    // filament: the slot, from 1. The ranges are checked again against the presets the new project has.
    void calib_first_layer(const FirstLayerTestRange& z_offsets, const FirstLayerTestRange& flows, InfillPattern pattern, int filament);

    BuildVolume_Type get_build_volume_type() const;

    //BBS: add only gcode mode
    bool only_gcode_mode() { return m_only_gcode; }
    void set_only_gcode(bool only_gcode) { m_only_gcode = only_gcode; }
    // The previewed G-code's own settings were loaded into the presets, as a .gcode.3mf's are: the bed already is the
    // one it was sliced for, and the sidebar shows them.
    bool gcode_settings_loaded() const { return m_only_gcode && m_gcode_settings_loaded; }

    //BBS: add only gcode mode
    bool using_exported_file() { return m_exported_file; }
    void set_using_exported_file(bool exported_file) {
        m_exported_file = exported_file;
    }

    // BBS
    wxString get_project_name();
    void update_all_plate_thumbnails(bool force_update = false);
    void invalid_all_plate_thumbnails();
    void force_update_all_plate_thumbnails();

    static wxColour get_next_color_for_filament();
    static wxString get_slice_warning_string(GCodeProcessorResult::SliceWarning& warning);

    bool preview_zip_archive(const boost::filesystem::path& archive_path);

    // BBS: restore
    std::vector<size_t> load_files(const std::vector<boost::filesystem::path>& input_files, LoadStrategy strategy = LoadStrategy::LoadModel | LoadStrategy::LoadConfig,  bool ask_multi = false);
    // To be called when providing a list of files to the GUI slic3r on command line.
    std::vector<size_t> load_files(const std::vector<std::string>& input_files, LoadStrategy strategy = LoadStrategy::LoadModel | LoadStrategy::LoadConfig,  bool ask_multi = false);
    // to be called on drag and drop, or for a project downloaded from a
    // snapmaker-orca:// URL, in which case from_url is true: the user has already
    // said which project to open, so do not ask them again.
    bool load_files(const wxArrayString& filenames, bool from_url = false);
    // The answer to "load these objects as one object with multiple parts?" for the model loads that
    // follow, instead of asking: 1 = always one object with parts (whenever a file holds several
    // objects), 0 = always separate objects, -1 = ask as usual (the default). Send to Plate of the
    // Layerling tab sets it around its own load and puts it back to -1; nothing else uses it.
    void set_multipart_answer(int answer);
    int  multipart_answer() const;

    const wxString& get_last_loaded_gcode() const { return m_last_loaded_gcode; }

    void update(bool conside_update_flag = false, bool force_background_processing_update = false);
    //BBS
    void object_list_changed();

    // Get the worker handling the UI jobs (arrange, fill bed, etc...)
    // Here is an example of starting up an ad-hoc job:
    //    queue_job(
    //        get_ui_job_worker(),
    //        [](Job::Ctl &ctl) {
    //            // Executed in the worker thread
    //
    //            CursorSetterRAII cursor_setter{ctl};
    //            std::string msg = "Running";
    //
    //            ctl.update_status(0, msg);
    //            for (int i = 0; i < 100; i++) {
    //                usleep(100000);
    //                if (ctl.was_canceled()) break;
    //                ctl.update_status(i + 1, msg);
    //            }
    //            ctl.update_status(100, msg);
    //        },
    //        [](bool, std::exception_ptr &e) {
    //            // Executed in UI thread after the work is done
    //
    //            try {
    //                if (e) std::rethrow_exception(e);
    //            } catch (std::exception &e) {
    //                BOOST_LOG_TRIVIAL(error) << e.what();
    //            }
    //            e = nullptr;
    //        });
    // This would result in quick run of the progress indicator notification
    // from 0 to 100. Use replace_job() instead of queue_job() to cancel all
    // pending jobs.
    Worker& get_ui_job_worker();
    const Worker & get_ui_job_worker() const;

    void select_view(const std::string& direction);
    //BBS: add no_slice logic
    void select_view_3D(const std::string& name, bool no_slice = true);

    void reload_paint_after_background_process_apply();
    bool is_preview_shown() const;
    bool is_preview_loaded() const;
    bool is_view3D_shown() const;
    // The Showcase tab's view is the current panel.
    bool is_showcase_shown() const;

    bool are_view3D_labels_shown() const;
    void show_view3D_labels(bool show);

    bool is_view3D_overhang_shown() const;
    void show_view3D_overhang(bool show);

    bool is_sidebar_enabled() const;
    void enable_sidebar(bool enabled);
    bool is_sidebar_collapsed() const;
    void collapse_sidebar(bool collapse);
    // Of the column with the collapse button: the first docked one. None: every column floats.
    Sidebar::DockingState get_sidebar_docking_state() const;
    // Of the column the section is in.
    Sidebar::DockingState get_section_docking_state(SidebarSections::Section section) const;

    // Moving the sidebar's sections (their titles' right-click menu, View > Sidebar sections). A move happens after the
    // current event. `screen_pos`: where the menu was opened, for a new window.
    bool can_move_sidebar_section(SidebarSections::Section section, SidebarSections::Move move) const;
    void move_sidebar_section(SidebarSections::Section section, SidebarSections::Move move, const wxPoint &screen_pos = wxDefaultPosition);
    // A section dragged by its title from `pressed` to `at` (screen): shows where it would go, or moves it there.
    void drag_sidebar_section(SidebarSections::Section section, const wxPoint &pressed, const wxPoint &at, bool may_dock, bool drop);
    void end_sidebar_drag();
    // How far the sidebar's compact columns reach into the 3D view from its left or right edge, between two heights. In the
    // view's client pixels.
    int  get_view_covered(bool right, int from = 0, int to = 1000000) const;
    // Where the 3D view's toolbars start, for views of this size: SidebarSections::toolbars_top().
    int  get_view_toolbars_top(const wxSize &view, int height, int enough) const;
    int  get_view_panels_bottom(const wxSize &view, int top, int enough) const;
    // A section in a window of its own comes to the front.
    void raise_sidebar_section(SidebarSections::Section section);
    // ... and a collapsed sidebar opens: something in the section is about to be shown.
    void reveal_sidebar_section(SidebarSections::Section section);

    void reset_window_layout();

    // Called after the Preferences dialog is closed and the program settings are saved.
    // Update the UI based on the current preferences.
    void update_ui_from_settings();

    //BBS
    void select_curr_plate_all();
    void remove_curr_plate_all();

    void select_all();
    void deselect_all();
    void exit_gizmo();
    void remove(size_t obj_idx);
    void reset(bool apply_presets_change = false, bool reload_presets = true);
    void reset_with_confirm();
    //BBS: return int for various result
    int close_with_confirm(std::function<bool(bool yes_or_no)> second_check = nullptr); // BBS close project
    //BBS: trigger a restore project event
    void trigger_restore_project(int skip_confirm = 0);
    bool delete_object_from_model(size_t obj_idx, bool refresh_immediately = true); // BBS support refresh immediately
    void delete_all_objects_from_model(); //BBS delete all objects from model
    void set_selected_visible(bool visible);
    void remove_selected();
    void increase_instances(size_t num = 1);
    void decrease_instances(size_t num = 1);
    void set_number_of_copies(/*size_t num*/);
    void fill_bed_with_instances();
    bool is_selection_empty() const;
    void scale_selection_to_fit_print_volume();
    void convert_unit(ConversionType conv_type);
    // BBS: replace z with plane_points
    void cut(size_t obj_idx, size_t instance_idx, std::array<Vec3d, 4> plane_points, ModelObjectCutAttributes attributes);

    // BBS: segment model with CGAL
    void segment(size_t obj_idx, size_t instance_idx, double smoothing_alpha=0.5, int segment_number=5);
    void apply_cut_object_to_model(size_t init_obj_idx, const ModelObjectPtrs& cut_objects);
    void merge(size_t obj_idx, std::vector<int> &vol_indeces);

    void send_to_printer(bool isall = false);
    void export_gcode(bool prefer_removable);
    void export_gcode_3mf(bool export_all = false);
    void send_gcode_finish(wxString name);
    void export_core_3mf();
    // File > Export > Export Bambu 3MF: a project Bambu Studio loads with its settings
    // (Format/BambuExport.hpp, docs/bambu-3mf-export.md).
    void export_bambu_3mf();
    // File > Export > Export & Open in Bambu Studio: same export as export_bambu_3mf(), then
    // launch the installed Bambu Studio with the exported file (Utils/BambuStudioLauncher.hpp).
    void export_and_open_in_bambu_studio();
    // Send to Bambu Connect (Bambu printers): export the current plate, or all plates, as .gcode.3mf
    // into <temp>/EdgeSlicer/bambu-connect and open it in the user's own Bambu Connect app through
    // its bambu-connect:// URL scheme (Utils/BambuConnect.hpp). Connect does the printing.
    void send_to_bambu_connect(bool all_plates);
    static TriangleMesh combine_mesh_fff(const ModelObject& mo, int instance_id, std::function<void(const std::string&)> notify_func = {});
    // file_type: FT_STL, or FT_DRC for Draco files written the same way.
    void export_stl(bool extended = false, bool selection_only = false, bool multi_stls = false, FileType file_type = FT_STL);
    // Export just the one selected part (ModelVolume) as a binary STL, in world coordinates.
    void export_stl_part();
    // Outline of the selected SVG / text part (the 2D shape it is embossed from) as DXF, in mm
    void export_outline_dxf();
    // Export as a STEP file of B-rep solids (Format/STEPExport): the selected objects, or with no
    // object selected every object on the current plate (placed relative to that plate).
    void export_step(bool selection_only = false);
    //BBS: remove amf
    //void export_amf();
    //BBS add extra param for exporting 3mf silence
    // BBS: backup
    // bambu_report != nullptr writes the Bambu Studio flavour ("Export Bambu 3MF") and fills it.
    int export_3mf(const boost::filesystem::path& output_path = boost::filesystem::path(), SaveStrategy strategy = SaveStrategy::Default, int export_plate_idx = -1, Export3mfProgressFn proFn = nullptr,
                   BambuExport::Report* bambu_report = nullptr);

    // Writes a copy of the open project for a plugin (Format/SharedProjectCopy.hpp): without printer logins, addresses and
    // serial numbers, account ids, paths of this computer, print history and attached files. The open project stays exactly
    // as it is: no new name, no change of its unsaved state, its undo steps or its backup. work_folder must not exist yet.
    // False with a reason in error when there is no project to copy or the file could not be written; then there is no file.
    // Main thread only.
    bool write_shared_project_copy(const boost::filesystem::path& output_path, const boost::filesystem::path& work_folder, std::string& error);

    //BBS
    void publish_project();

    void reload_from_disk();
    void replace_with_stl();
    // Opens the selected part in Blender; saving there updates the part (GUI/BlenderBridge).
    void edit_in_blender();
    // Opens the selected part in FreeCAD; saving there updates the part (GUI/FreeCADBridge).
    void edit_in_freecad();
    void reload_all_from_disk();
    bool has_toolpaths_to_export() const;
    void export_toolpaths_to_obj() const;
    bool reslice();
    void reslice_SLA_supports(const ModelObject &object, bool postpone_error_messages = false);
    void reslice_SLA_hollowing(const ModelObject &object, bool postpone_error_messages = false);
    void reslice_SLA_until_step(SLAPrintObjectStep step, const ModelObject &object, bool postpone_error_messages = false);

    void clear_before_change_mesh(int obj_idx);
    void changed_mesh(int obj_idx);

    void changed_object(ModelObject &object);
    void changed_object(int obj_idx);
    // Auto-Drop (D14): a tool that lifts an object on purpose (snap to surface, Z align, auto-fit, assemble separately)
    // turns the object's Auto-Drop off so later moves keep it where the tool put it, and says so. Call it inside the
    // tool's undo snapshot. Returns false when the flag was already off.
    bool turn_off_auto_drop_after_lift(ModelObject &object, const std::string &tool_name);
    void changed_objects(const std::vector<size_t>& object_idxs);
    void schedule_background_process(bool schedule = true);
    bool is_background_process_update_scheduled() const;
    void suppress_background_process(const bool stop_background_process) ;
    // Called by MainFrame::shutdown (app close, and the old frame of a language / theme rebuild):
    // from then on the background-process updates and the slice-button sync below are no-ops, so
    // a timer that still fires while the window tree is torn down cannot touch a dead MainFrame
    // (EDGESLICER-A).
    void begin_shutdown();
    bool is_shutting_down() const;
    /* -1: send current gcode if not specified
     * -2: send all gcode to target machine */
    int send_gcode(int plate_idx = -1, Export3mfProgressFn proFn = nullptr);
    void send_gcode_legacy(int plate_idx = -1, Export3mfProgressFn proFn = nullptr, bool use_3mf = false);
    // Its branch for the Snapmaker U1 printers added by IP address: one dialog for all of them. Returns null when that is
    // all there is to do. While the Device tab is on the Snapmaker account the person can choose that account there:
    // the dialog then comes back, closed with `answer`, and the send goes on with Snapmaker's own print dialog.
    std::unique_ptr<PrintHostSendDialog> send_to_u1_by_ip(int plate_idx, const std::function<boost::filesystem::path(boost::filesystem::path)>& upload_name,
                                                          bool offer_unload, bool unload_default, int& answer);
    int export_config_3mf(int plate_idx = -1, Export3mfProgressFn proFn = nullptr);
    //BBS jump to nonitor after print job finished
    void send_calibration_job_finished(wxCommandEvent &evt);
    void print_job_finished(wxCommandEvent &evt);
    void send_job_finished(wxCommandEvent& evt);
    void publish_job_finished(wxCommandEvent& evt);
    void open_platesettings_dialog(wxCommandEvent& evt);
    // The bed type chosen in that dialog, put on the current plate.
    void change_current_plate_bed_type(BedType type);
    void on_change_color_mode(SimpleEvent& evt);
	void eject_drive();

    // Ultra: auto-assemble selected objects (largest = fixed target, rest mate into it).
    void ultra_auto_assemble();

    void take_snapshot(const std::string &snapshot_name);
    //void take_snapshot(const wxString &snapshot_name);
    void take_snapshot(const std::string &snapshot_name, UndoRedo::SnapshotType snapshot_type);
    //void take_snapshot(const wxString &snapshot_name, UndoRedo::SnapshotType snapshot_type);

    void undo();
    void redo();
    void undo_to(int selection);
    void redo_to(int selection);
    bool undo_redo_string_getter(const bool is_undo, int idx, const char** out_text);
    void undo_redo_topmost_string_getter(const bool is_undo, std::string& out_text);
    int update_print_required_data(Slic3r::DynamicPrintConfig config, Slic3r::Model model, Slic3r::PlateDataPtrs plate_data_list, std::string file_name, std::string file_path);
    bool search_string_getter(int idx, const char** label, const char** tooltip);
    // For the memory statistics.
    const Slic3r::UndoRedo::Stack& undo_redo_stack_main() const;
    void clear_undo_redo_stack_main();
    // Enter / leave the Gizmos specific Undo / Redo stack. To be used by the SLA support point editing gizmo.
    void enter_gizmos_stack();
    // BBS: return false if not changed
    bool leave_gizmos_stack();

    void on_filaments_change(size_t extruders_count);
    void on_filaments_delete(size_t extruders_count, size_t filament_id, int replace_filament_id = -1);
    bool confirm_auto_generated_gradients(size_t num_physical);
    void set_auto_generated_gradient_decision(size_t num_physical, bool create_auto_gradients);
    // BBS
    void on_bed_type_change(BedType bed_type);
    bool update_filament_colors_in_full_config();
    void on_config_change(const DynamicPrintConfig &config);
    // EdgeSlicer print modes: the sidebar's Print mode row wrote print_mode / print_mode_tool into the project config.
    // The plate (Copy / Mirror exclusion area), the plates' slice results and the project's dirty state follow.
    void on_print_mode_changed();
    // Owner hand test 2026-12-03 (mixed H2D 0.8 + 0.2): replace a Plate or tool process made for another nozzle size
    // (PresetBundle::replace_incompatible_plate_process, prune_nozzle_processes) and show one notification per replacement.
    // Called on project load, nozzle size changes and printer switches. The Tabs reload afterwards (CallAfter).
    void replace_incompatible_nozzle_processes();
    // The prime tower was turned with the Rotate tool, or an undo/redo restored its angle: write
    // wipe_tower_rotation_angle (degrees, any turn - stored in (-180, 180]) into the edited print
    // preset, refresh the Process tab field and propagate the change like a field edit.
    void set_wipe_tower_rotation_angle(double angle_deg);
    /// @brief Check whether high-temperature and low-temperature filaments are mixed on the current plate.
    /// @return True if compatible; false if high/low temperature materials are mixed.
    bool check_filament_temp_mixing();
    /// @brief Check whether high-temperature and low-temperature filaments are mixed on a specific plate.
    /// @param plate_index Plate index to check.
    /// @return True if compatible or plate index is invalid; false if high/low temperature materials are mixed.
    bool check_filament_temp_mixing(int plate_index);
    /// @brief Same as above, plus fills `detail` with the 1-based used slots on the plate grouped by
    ///        high/low temperature. `detail` is only meaningful when this overload returns false
    ///        (i.e. a mixing conflict exists). On compatible / invalid plates, `detail` is cleared.
    bool check_filament_temp_mixing(int plate_index, FilamentTempMixingDetail& detail);
    /// @brief Get high/low temperature material mixing state for the current plate.
    /// @return Current plate material mixing state.
    FilamentTempMixingState get_filament_temp_mixing_state();
    /// @brief Get high/low temperature material mixing state for a specific plate.
    /// @param plate_index Plate index to check.
    /// @return Plate material mixing state.
    FilamentTempMixingState get_filament_temp_mixing_state(int plate_index);
    /// @brief Check whether a specific plate is blocked by high/low temperature material mixing.
    /// @param plate_index Plate index to check.
    /// @return True if slicing this plate is blocked; otherwise false.
    bool is_plate_blocked_by_filament_temp_mixing(int plate_index);
    /// @brief Cached variant for hot paths (per-frame plate-thumbnail rendering).
    ///        Refreshed once per sync_filament_temp_mixing_notification() call (which already
    ///        runs at every state-changing event), so reads are O(1). Returns false for any
    ///        index not yet populated by a sync (safe default — same as "not blocked").
    /// @param plate_index Plate index to check.
    /// @return True if the cached state for this plate is BlockedError; otherwise false.
    bool is_plate_blocked_by_filament_temp_mixing_cached(int plate_index) const;
    /// @brief Check whether slice-all has at least one plate that can be sliced.
    /// @return True if any plate can be sliced and is not blocked by material mixing.
    bool has_sliceable_plate_for_slice_all();
    /// @brief Unified per-plate sliceability predicate.
    /// @details Combines PartPlate::can_slice() with the GUI-layer blockers
    ///          (filament temp mixing, cold-plate incompatibility, and future
    ///          flow_ratio_zero) so plate-toolbar rendering, slice-all iteration,
    ///          and MainFrame button gating cannot drift. Add new blockers as
    ///          early-returns inside this function; do not branch on them at
    ///          individual call sites. Mirrors has_sliceable_plate_for_slice_all's
    ///          non-const contract (relies on is_plate_blocked_by_filament_temp_mixing,
    ///          which is historical non-const).
    /// @param[in] plate_index 0-based plate index.
    /// @return true iff the plate exists, can_slice(), and is not blocked by any GUI-layer blocker.
    bool is_plate_sliceable(int plate_index);
    /// @brief Find the next plate that can be sliced by slice-all.
    /// @param start_plate_index First plate index to check.
    /// @return Plate index if found; otherwise -1.
    int find_next_sliceable_plate_for_slice_all(int start_plate_index);
    /// Sync notification state with current filament temp mixing status.
    /// Returns true if slicing is allowed, false if high/low temperature mixing blocks slicing.
    bool sync_filament_temp_mixing_notification();
    /// @brief Same as above, plus fills `detail` with the 1-based slots of offending filaments.
    ///        `detail` is only meaningful when this overload returns false. On valid plates, `detail` is cleared.
    bool check_flow_ratio_zero(int plate_index, FlowRatioZeroDetail& detail);
    /// @brief Check whether a specific plate is blocked because one of its used filaments has flow ratio == 0.
    /// @param plate_index Plate index to check.
    /// @return True if slicing this plate is blocked; otherwise false.
    bool is_plate_blocked_by_flow_ratio_zero(int plate_index);
    /// Sync notification state with current flow-ratio-zero status.
    /// Returns true if slicing is allowed, false if any used filament has flow ratio == 0.
    bool sync_flow_ratio_zero_notification();
    /// @brief Compute the per-plate cold-plate compatibility state in a single pass.
    /// @details Collects used filament slots once and walks them once, producing
    ///          {state, unsupported filaments, TPU flag} in one traversal.
    /// @param[in] plate_index 0-based plate index.
    /// @return Result struct; state is Compatible when curr_bed_type != btCSP or plate is empty.
    ColdPlateCompatResult get_cold_plate_compat_state(int plate_index) const;
    /// @brief Returns true if the plate is blocked from slicing by cold-plate incompatibility.
    /// @param[in] plate_index 0-based plate index.
    bool is_plate_blocked_by_cold_plate(int plate_index) const;
    /// @brief Sync (close + re-push) cold-plate notifications for the current plate.
    /// @return True if slicing is allowed on current plate after sync.
    bool sync_cold_plate_notification();
    /// Snap #930: grouping dialog (or volume-type sync) before an explicit slice.
    /// On success the plate-list dirty flag is cleared so later slice entry
    /// points do not re-prompt until the next valid-to-invalid transition.
    bool confirm_filament_grouping_before_slice();
    /// Check and guard filament temp mixing before slicing current plate.
    bool guard_before_slice_plate();
    /// Live (non-slice) warning: yellow notification when the CURRENT plate's
    /// effective print sequence is by-object. Re-evaluated on global/per-plate
    /// print-sequence edits and on plate switch.
    void sync_print_seq_warning_notification();
    /// The infill vibration preference was toggled: close the notice, or show it again for the
    /// current plate when its finished slice raised the warning.
    void sync_infill_vibration_notification();
    /// Single pre-slice check point: show an advisory, non-blocking Warning-level
    /// notification when the effective print sequence is by-object on a
    /// Snapmaker U1 (print head collision risk during tool switches). This is
    /// advisory only, not a slicing error - genuine clearance/collision violations
    /// are reported separately via Print::sequential_print_clearance_valid.
    /// @param all_plates Scan every plate (slice-all) instead of only the current plate.
    void check_seq_print_caution(bool all_plates);
    /// Check and guard filament temp mixing before slicing all plates.
    bool guard_before_slice_all();
    /// @brief Show confirmation dialog for allowed high/low temperature mixing before slice.
    /// @return True if slicing can proceed; false if blocked or user cancelled.
    bool confirm_filament_temp_mixing_before_slice();
    // EdgeSlicer, curved tops on any printer (design 3.4): once per printer preset and head values, the user accepts
    // head values no curved print has checked. False = the user cancelled the slice.
    bool confirm_curved_tops_head_before_slice();
    /// @brief Confirm warning-level high/low temperature material mixing before slicing all plates.
    /// @return True if slice-all can continue; otherwise false.
    bool confirm_filament_temp_mixing_before_slice_all();
    /// Queue a single UI sync after filament preset/assignment/plate usage changes.
    void notify_filament_usage_changed();
    void force_filament_colors_update();
    void force_print_bed_update();
    // On activating the parent window.
    void on_activate();
    std::vector<std::string> get_extruder_colors_from_plater_config(const GCodeProcessorResult* const result = nullptr, bool include_mixed = true) const;
    std::vector<std::string> get_colors_for_color_print(const GCodeProcessorResult* const result = nullptr) const;

    void update_menus();
    // BBS
    //void show_action_buttons(const bool is_ready_to_slice) const;

    void             set_global_filament_map(const std::vector<int>& filament_map);
    std::vector<int> get_global_filament_map() const;

    wxString get_project_filename(const wxString& extension = wxEmptyString) const;
    // Orca #11419: no objects on any plate.
    bool is_empty_project() const;
    wxString get_export_gcode_filename(const wxString& extension = wxEmptyString, bool only_filename = false, bool export_all = false) const;
    void set_project_filename(const wxString& filename);
    void update_print_error_info(int code, std::string msg, std::string extra);
    void notify_vhl_dithering_conflict(bool local_z_enabled);
    bool has_incompatible_mixed_filament_in_use() const;

    bool is_export_gcode_scheduled() const;

    const Selection& get_selection() const;
    int get_selected_object_idx();
    bool is_single_full_object_selection() const;
    GLCanvas3D* canvas3D();
    const GLCanvas3D * canvas3D() const;
    GLCanvas3D* get_current_canvas3D(bool exclude_preview = false);
    GLCanvas3D* get_view3D_canvas3D();
    GLCanvas3D* get_preview_canvas3D();
    // Showcase S5: the Showcase view (the --showcase-render job drives it); null before it exists.
    class ShowcaseView* get_showcase_view();
    // Ultra: make OpenGL usable on both canvases without any window ever being shown
    // (hub-managed instances). False = OpenGL unusable; callers must fail, not draw.
    bool        ensure_gl_ready();
    GLCanvas3D* get_assmeble_canvas3D();
    wxWindow* get_select_machine_dialog();

    // Docked UV-editor pane used by GLGizmoTextureDisplacement's LSCM projection preview (see
    // UVEditorCanvas.hpp). Returns nullptr only before the main window is fully constructed.
    class UVEditorCanvas* get_uv_editor_canvas();
    // Shows or hides the UV-editor AUI pane, updating its docked layout accordingly. Safe to call
    // repeatedly (e.g. every time the gizmo's active layer/projection method changes).
    void show_uv_editor(bool show);

    void arrange();
    void arrange_loose(); // EdgeSlicer: place only loose instances (remote hub)
    void orient();
    void find_new_position(const ModelInstancePtrs  &instances);
    //BBS: add job state related functions
    void set_prepare_state(int state);
    int get_prepare_state();
    //BBS: add print job releated functions
    void get_print_job_data(PrintPrepareData* data);
    int get_send_calibration_finished_event();
    int get_print_finished_event();
    int get_send_finished_event();
    int get_publish_finished_event();

    void set_current_canvas_as_dirty();
    void unbind_canvas_event_handlers();
    void reset_canvas_volumes();

    PrinterTechnology   printer_technology() const;
    const DynamicPrintConfig * config() const;
    bool                set_printer_technology(PrinterTechnology printer_technology);

    //BBS
    void cut_selection_to_clipboard();

    void copy_selection_to_clipboard();
    void paste_from_clipboard();
    //BBS: add clone logic
    void clone_selection();
    void center_selection();
    void drop_selection();
    void search(bool plater_is_active, Preset::Type  type, wxWindow *tag, TextInput *etag, wxWindow *stag);
    void mirror(Axis axis);
    // "Apply transform": the chosen parts of the selection's transformation become its new baseline (they read as
    // zero rotation / 100% scale / zero offset afterwards) and nothing moves. Objects when objects are selected,
    // parts when parts are; a position can only be applied to parts.
    void apply_transformation(bool position, bool rotation, bool scale);
    // Asks which ones in a small dialog (the arguments are the boxes ticked at first), then applies them.
    void apply_transformation_dialog(bool position, bool rotation, bool scale);
    bool can_apply_transformation(bool position) const;
    void split_object();
    void split_volume();
    // Ultra: split a painted part into one solid part per filament (docs/superpowers/specs/2026-09-01-color-split-design.md).
    void split_by_color();
    // Image Fill (Phase 2): apply a picture or a gradient to the selected part.
    // image_path .. image dropped onto the 3D scene, the dialog starts with it
    void apply_image_fill(const wxString &image_path = wxEmptyString);
    void optimize_rotation();
    // find all empty cells on the plate and won't overlap with exclusion areas
    static std::vector<Vec2f> get_empty_cells(const Vec2f step);

    //BBS:
    void fill_color(int extruder_id);

    bool can_delete() const;
    bool can_delete_all() const;
    bool can_add_model() const;
    bool can_add_plate() const;
    bool can_delete_plate() const;
    // Undoable rename; use for user edits instead of PartPlate::set_plate_name().
    void rename_plate(int plate_index, const std::string& name);
    bool can_increase_instances() const;
    bool can_decrease_instances() const;
    bool can_set_instance_to_object() const;
    bool can_fix_through_netfabb() const;
    bool can_simplify() const;
    bool can_split_to_objects() const;
    bool can_split_to_volumes() const;
    bool can_arrange() const;
    //BBS
    bool can_cut_to_clipboard() const;
    bool can_layers_editing() const;
    bool can_paste_from_clipboard() const;
    bool can_copy_to_clipboard() const;
    bool can_undo() const;
    bool can_redo() const;
    bool can_reload_from_disk() const;
    bool can_replace_with_stl() const;
    bool can_edit_in_blender() const;
    bool can_edit_in_freecad() const;
    bool can_mirror() const;
    bool can_split(bool to_objects) const;
    bool can_split_by_color() const;
    bool can_apply_image_fill() const;
#if ENABLE_ENHANCED_PRINT_VOLUME_FIT
    bool can_scale_to_print_volume() const;
#endif // ENABLE_ENHANCED_PRINT_VOLUME_FIT

    //BBS:
    bool can_fillcolor() const;
    bool has_assmeble_view() const;

    void msw_rescale();
    void sys_color_changed();

    // BBS
#if 0
    bool init_view_toolbar();
    void enable_view_toolbar(bool enable);
#endif

    bool init_collapse_toolbar();

    const Camera& get_camera() const;
    Camera& get_camera();

    //BBS: partplate list related functions
    PartPlateList& get_partplate_list();
    void validate_current_plate(bool& model_fits, bool& validate_error);
    //BBS: select the plate by index
    int select_plate(int plate_index, bool need_slice = false);
    //BBS: update progress result
    void apply_background_progress();
    // For an export or a send of a sliced plate: true if its G-code file is missing. The plate is then turned unsliced and
    // the Slice button enabled (PartPlate::drop_slice_without_gcode_file()).
    bool check_gcode_file_missing(int plate_index);
    // For everything that takes a sliced plate's G-code out of the program, right before it does: applies the project to
    // the plate (PLATE_ALL_IDX: to every plate that has something to print), marks what is outdated and says what is not
    // ready. The plate shown stays the plate shown.
    SlicedPlate::Check recheck_sliced_plates(int plate_index);
    // The same for a person at the PC: false after a message that says why not.
    bool confirm_sliced_plates_current(int plate_index, wxWindow *parent = nullptr);
    // For a window that opened with these plates sliced and stays open: which of them lost the slice since. Only looks,
    // applies nothing.
    SlicedPlate::Check outdated_since_opened(int plate_index);
    static wxString    sliced_plates_message(const SlicedPlate::Check &check);
    //BBS: select the plate by hover_id
    int select_plate_by_hover_id(int hover_id, bool right_click = false, bool isModidyPlateName = false);
    //BBS: delete the plate, index= -1 means the current plate
    int delete_plate(int plate_index = -1);
    int duplicate_plate(int plate_index = -1);
    //BBS: select the sliced plate by index
    int select_sliced_plate(int plate_index);
    void record_preferred_print_profile();
    //BBS: set bed positions
    void set_bed_position(Vec2d& pos);
    //BBS: is the background process slicing currently
    bool is_background_process_slicing() const;
    // What the slicing notification's Cancel does: stop the background process (a slice-all run
    // ends with it). False when the background process was idle (nothing to stop at this moment).
    bool cancel_slicing();

    // Edge, MCP port: what OrcaSlicer #17819 records of slice requests and background runs, so a command
    // can tell how the slice it asked for ended (Operations/RunStatus.hpp). UI thread. Export runs are not recorded.
    // What the Slice plate / Slice all button does.
    void request_slice(bool all_plates);
    // project_set_settings {plate}: gives the plate a filament map of its own (`map`, 1-based extruders), or with an
    // empty one takes it away, so that the plate is grouped automatically again. As the filament's "Print on" menu does
    // it; the caller takes the undo snapshot. Agent test mode only: false, and nothing changed, outside it.
    bool set_plate_filament_map_for_agent(int plate, const std::vector<int>& map);
    // project_set_settings {plate} with curr_bed_type: what OK in the Plate Settings dialog does with the bed type chosen
    // there, for the current plate (btDefault: as the project). One undo step. Agent test mode only: false, and nothing
    // changed, outside it.
    bool set_current_plate_bed_type_for_agent(BedType type);
    // The spools of the selected two-nozzle printer, for a plate whose filament map is decided when it is applied
    // (automatic_map_before_cut()). Every other plate gets them when its slice starts.
    void set_grouping_spools(Print &print, const DynamicPrintConfig &full_config);
    // Slicing, about to (an update of the background process is scheduled), or an automatic reslice is pending.
    bool is_slicing_any() const;
    // Why `plate` cannot be sliced as configured (its validation error, with what it points at), or nothing when
    // nothing holds it back.
    std::optional<Ops::PlateProblem> plate_validation_error(int plate) const;
    // A background run, or a slice request refused before running (recorded finished, with the error).
    struct SliceRun
    {
        uint64_t    seq       = 0;
        bool        finished  = false;
        bool        cancelled = false;
        bool        ok        = false; // finished with a result
        std::string error;
        uint64_t    revision_at_finish    = 0;
        uint64_t    request_seq_at_finish = 0;
        uint64_t    request_seq_at_start  = 0;
        // Started by a slice request, or by Slice all moving to its next plate. A reslice from a Preview switch or
        // automatic slicing, or an export, also runs under the latest request number but is not that request's.
        bool        for_request           = false;
        int         plate                 = -1;
        Ops::ProblemTarget target; // what `error` points at, as its notification's "Jump to" does
    };
    uint64_t                project_revision() const;
    uint64_t                content_revision() const; // for PlateProblems::revision()
    uint64_t                slice_request_seq() const;
    // Whether a later request came while request `request_seq` was still slicing.
    bool                    slice_request_interrupted(uint64_t request_seq) const;
    uint64_t                slice_run_seq() const;
    std::optional<SliceRun> slice_run(uint64_t seq) const;
    // Counts cancel_slicing() calls, so a caller that has yet to request its slice can tell a cancel came first.
    uint64_t                slice_cancel_seq() const;
    //BBS: update slicing context
    void update_slicing_context_to_current_partplate();
    //BBS: show object info
    void show_object_info();
    //BBS
    bool show_publish_dialog(bool show = true);
    //BBS: post process string object exception strings by warning types
    void post_process_string_object_exception(StringObjectException &err);

    // The realistic view's environment map texture, the one SETTING_OPENGL_REALISTIC_ENV_MAP names, loaded on the
    // first call and again once another is picked; 0 when disabled or when it cannot be loaded. GL context current.
    unsigned int get_realistic_env_map_id();

    const BuildVolume& build_volume() const;

    // BBS
    //const GLToolbar& get_view_toolbar() const;
    //GLToolbar& get_view_toolbar();

    const GLToolbar& get_collapse_toolbar() const;
    GLToolbar& get_collapse_toolbar();

    void update_preview_bottom_toolbar();
    void update_preview_moves_slider();
    void enable_preview_moves_slider(bool enable);

#if 0
    void update_partplate();
#endif

    void reset_gcode_toolpaths();
    void post_slice_state_change_update();
    void reset_last_loaded_gcode() { m_last_loaded_gcode = ""; }

    const Mouse3DController& get_mouse3d_controller() const;
    Mouse3DController& get_mouse3d_controller();

    //BBS: add bed exclude area
	void set_bed_shape() const;
    // extruder_areas: dual-nozzle reach (empty on every other printer, which clears the nozzle-only strips).
    void set_bed_shape(const Pointfs& shape, const Pointfs& exclude_area, const double printable_height, const std::string& custom_texture, const std::string& custom_model, bool force_as_custom = false, const ExtruderAreas& extruder_areas = ExtruderAreas()) const;

	const NotificationManager* get_notification_manager() const;
	NotificationManager* get_notification_manager();
    DailyTipsWindow* get_dailytips() const;
    //BBS: show message in status bar
    void show_status_message(std::string s);

    void init_notification_manager();

    void bring_instance_forward();

    bool need_update() const;
    void set_need_update(bool need_update);
    // >0 while cleanup_unused_filaments_after_batch_match is looping physical
    // deletions: suppresses per-deletion panel rebuild + painting remap (both
    // run once after the loop). Single source of truth — Sidebar queries this
    // instead of keeping its own flag.
    int  batch_physical_deletion() const;
    void inc_batch_physical_deletion();
    void dec_batch_physical_deletion();
    void update_title_dirty_status();

    // RAII guard for batch physical deletion: bumps batch_physical_deletion()
    // on construction, decrements on destruction. Used by the batch-match
    // cleanup loop to skip per-deletion rebuilds/remaps; exception-safe.
    class BatchPhysicalDeletionGuard
    {
        Plater &m_plater;
    public:
        explicit BatchPhysicalDeletionGuard(Plater &p) : m_plater(p) { m_plater.inc_batch_physical_deletion(); }
        ~BatchPhysicalDeletionGuard() { m_plater.dec_batch_physical_deletion(); }
        BatchPhysicalDeletionGuard(const BatchPhysicalDeletionGuard &) = delete;
        BatchPhysicalDeletionGuard &operator=(const BatchPhysicalDeletionGuard &) = delete;
    };

    // ROII wrapper for suppressing the Undo / Redo snapshot to be taken.
	class SuppressSnapshots
	{
	public:
		SuppressSnapshots(Plater *plater) : m_plater(plater)
		{
			m_plater->suppress_snapshots();
		}
		~SuppressSnapshots()
		{
			m_plater->allow_snapshots();
		}
	private:
		Plater *m_plater;
	};

    // RAII wrapper for taking an Undo / Redo snapshot while disabling the snapshot taking by the methods called from inside this snapshot.
	class TakeSnapshot
	{
	public:
        TakeSnapshot(Plater *plater, const std::string &snapshot_name) : m_plater(plater)
        {
			m_plater->take_snapshot(snapshot_name);
			m_plater->suppress_snapshots();
		}
		/*TakeSnapshot(Plater *plater, const wxString &snapshot_name) : m_plater(plater)
		{
			m_plater->take_snapshot(snapshot_name);
			m_plater->suppress_snapshots();
		}*/
        TakeSnapshot(Plater* plater, const std::string& snapshot_name, UndoRedo::SnapshotType snapshot_type) : m_plater(plater)
        {
            m_plater->take_snapshot(snapshot_name, snapshot_type);
            m_plater->suppress_snapshots();
        }
        /*TakeSnapshot(Plater *plater, const wxString &snapshot_name, UndoRedo::SnapshotType snapshot_type) : m_plater(plater)
        {
            m_plater->take_snapshot(snapshot_name, snapshot_type);
            m_plater->suppress_snapshots();
        }*/

		~TakeSnapshot()
		{
			m_plater->allow_snapshots();
		}
	private:
		Plater *m_plater;
	};

    // BBS: limit to single snapshot taking by the methods called from inside
    // this snapshot.
    class SingleSnapshot
    {
    public:
        SingleSnapshot(Plater *plater) : m_plater(plater)
        {
            m_plater->single_snapshots_enter(this);
        }

        ~SingleSnapshot() { m_plater->single_snapshots_leave(this); }

        bool check(bool modify)
        {
            if (token && (this->modify || !modify)) return false;
            token = true;
            this->modify = modify;
            return true;
        }

    private:
        Plater *m_plater;
        bool    token = false;
        bool    modify = false;
    };

    bool inside_snapshot_capture();

    void toggle_render_statistic_dialog();
    bool is_render_statistic_dialog_visible() const;

    void toggle_show_wireframe();
    bool is_show_wireframe() const;
    void enable_wireframe(bool status);
    bool is_wireframe_enabled() const;

    void toggle_show_xray();
    bool is_show_xray() const;

	// Wrapper around wxWindow::PopupMenu to suppress error messages popping out while tracking the popup menu.
	bool PopupMenu(wxMenu *menu, const wxPoint& pos = wxDefaultPosition);
    bool PopupMenu(wxMenu *menu, int x, int y) { return this->PopupMenu(menu, wxPoint(x, y)); }

    //BBS: add popup logic for table object
    bool PopupObjectTable(int object_id, int volume_id, const wxPoint& position);
    //BBS: popup selection at default position
    bool PopupObjectTableBySelection();

    // get same Plater/ObjectList menus
    wxMenu* plate_menu();
    wxMenu* object_menu();
    wxMenu* part_menu();
    wxMenu* text_part_menu();
    wxMenu* svg_part_menu();
    wxMenu* sla_object_menu();
    wxMenu* default_menu();
    wxMenu* instance_menu();
    wxMenu* layer_menu();
    wxMenu* multi_selection_menu();
    wxMenu*     filament_action_menu(int active_filament_id);
    int     GetPlateIndexByRightMenuInLeftUI();
    void    SetPlateIndexByRightMenuInLeftUI(int);
    static bool has_illegal_filename_characters(const wxString& name);
    static bool has_illegal_filename_characters(const std::string& name);
    static void show_illegal_characters_warning(wxWindow* parent);

    std::string get_preview_only_filename() { return m_preview_only_filename; };

    bool last_arrange_job_is_finished()
    {
        bool prevRunning = false;
        return m_arrange_running.compare_exchange_strong(prevRunning, true);
    };
    std::atomic<bool> m_arrange_running{false};

    bool is_loading_project() const { return m_loading_project; }

private:
    struct priv;
    std::unique_ptr<priv> p;

    // Set true during PopupMenu() tracking to suppress immediate error message boxes.
    // The error messages are collected to m_tracking_popup_menu_error_message instead and these error messages
    // are shown after the pop-up dialog closes.
    bool 	 m_tracking_popup_menu = false;
    wxString m_tracking_popup_menu_error_message;

    wxString m_last_loaded_gcode;
    //BBS: add only gcode mode
    bool m_only_gcode { false };
    // Set by load_gcode() for the file it previews, so it means nothing once m_only_gcode is cleared.
    bool m_gcode_settings_loaded { false };
    bool m_exported_file { false };
    bool skip_thumbnail_invalid { false };
    bool m_loading_project { false };
    bool m_project_swap_loading { false };
    static inline bool s_project_switch_busy { false };
    // Project strip: the next load_project() skips close_with_confirm (it loads into a fresh Plater); the strip's own loads
    // run while s_project_switch_busy is set and must not wait for themselves.
    bool m_skip_close_confirm { false };
    int  m_project_strip_loads { 0 };
    std::string m_preview_only_filename;
    int m_valid_plates_count { 0 };

    void suppress_snapshots();
    void allow_snapshots();
    // BBS: single snapshot
    void single_snapshots_enter(SingleSnapshot *single);
    void single_snapshots_leave(SingleSnapshot *single);
    // BBS: add project slice related functions
    int start_next_slice();

    void _calib_pa_pattern(const Calib_Params& params);
    void _calib_pa_pattern_gen_gcode();
    void _calib_pa_tower(const Calib_Params& params);
    void _calib_pa_select_added_objects();

    void cut_horizontal(size_t obj_idx, size_t instance_idx, double z, ModelObjectCutAttributes attributes);

    friend class SuppressBackgroundProcessingUpdate;
    friend class PlaterDropTarget;
};

class SuppressBackgroundProcessingUpdate
{
public:
    SuppressBackgroundProcessingUpdate();
    ~SuppressBackgroundProcessingUpdate();
private:
    bool m_was_scheduled;
};

std::vector<int> get_min_flush_volumes(const DynamicPrintConfig& full_config);

} // namespace GUI
} // namespace Slic3r

#endif
