#ifndef slic3r_PluginImportApi_hpp_
#define slic3r_PluginImportApi_hpp_

// orca.host.Plater.import_files (tests/design_plugin_downloads.md section 3, PR 2): the host call
// a plugin uses to hand files in its own storage folder to the plate. One function serves the
// hosted RPC (host.plater.import_files) and in-process plugins, so both get the same checks.
//
// No wx here: the dialog, the window checks and the Plater load go through ImportUi, which the
// GUI implements (PluginImportDialog.cpp) and tests replace.

#include "PluginImportStaging.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <functional>
#include <string>
#include <vector>

#include <boost/filesystem/path.hpp>

namespace Slic3r { namespace plugin_import {

inline constexpr const char* k_method_import_files = "host.plater.import_files";
inline constexpr const char* k_method_downloads_dir = "host.plugin.downloads_dir";
// A refusal the plugin gets as PermissionError (the rest of the text is the reason). Other
// errors (a bad call) arrive as RuntimeError / ValueError.
inline constexpr const char* k_refused_prefix = "PermissionError: ";

struct ImportRequest
{
    std::vector<std::string> paths;
    std::string              title;  // optional, shown in the dialog
    std::string              source; // optional http(s) page URL, shown only, never fetched
    // Set by the helper for a hand-off in OrcaSlicer's own ways, where the plugin gets no answer:
    // "window" (a message to the helper's window) or "program" (a start of the slicer with files).
    // Says only that a failure is shown to the user; it changes no check and no question.
    std::string              via;
};

// {"paths": [str, ...] (1..limits().max_files), "title": str?, "source": str?}. A source that is
// not an http(s) URL is dropped (it is display-only), as is a "via" that is not one of the two words.
// False with error on a bad call.
bool parse_import_args(const nlohmann::json& args, ImportRequest& out, std::string& error);

// How a single 3MF lands (D7). The plugin has no say; only EdgeSlicer's dialog chooses.
enum class ProjectMode { GeometryOnly, GeometryWithObjectSettings, OpenAsProject };

struct UiState
{
    bool has_plater     = false;
    bool preview_only   = false; // G-code preview-only mode or an exported-file view
    bool window_shown   = false; // false: hub / phone-driven instance, nobody to answer
    bool modal_open     = false; // another EdgeSlicer dialog is open
};

// "" when an import may go ahead, else the reason.
std::string ui_state_refusal(const UiState& state);

struct DialogRequest
{
    std::string                    plugin_key;
    std::string                    plugin_name;
    std::string                    title;
    std::string                    source;
    std::vector<StagedFile>        files;
    std::vector<SkippedFile>       skipped;
    bool                           offer_always_allow  = true;  // not yet "always allow"
    bool                           offer_open_project  = false; // exactly one file and it is a 3MF
    bool                           project_has_settings = false; // that 3MF carries object settings
};

struct DialogAnswer
{
    bool        import       = false;
    bool        always_allow = false;
    ProjectMode mode         = ProjectMode::GeometryOnly;
};

struct LoadRequest
{
    std::string                          plugin_key;
    std::string                          plugin_name;
    std::vector<boost::filesystem::path> files; // in the imports folder
    std::vector<FileKind>                kinds;
    ProjectMode                          mode = ProjectMode::GeometryOnly;
    bool                                 asked = true; // false: loaded without a dialog (notification + Undo)
};

// What the GUI does for an import. Every method is called on the worker thread that serves the
// plugin; implementations marshal to the UI thread themselves.
class ImportUi
{
public:
    virtual ~ImportUi() = default;
    virtual UiState      state()                                                  = 0;
    virtual DialogAnswer ask(const DialogRequest& request)                        = 0;
    virtual bool         load(const LoadRequest& request, std::string& error)     = 0;
    // True when the 3MF at `path` carries per-object settings (custom_models::project_3mf_has_object_settings).
    virtual bool         project_has_object_settings(const boost::filesystem::path& path) = 0;
    // True when the call runs on the UI thread (a request served while the UI thread pumps the
    // helper): then another dialog cannot close while the call waits, so it does not wait.
    virtual bool         on_ui_thread() const { return false; }
    // A file handed over by window message or program start could not be added and the plugin cannot
    // know: tells the user (a notification).
    virtual void         report_failure(const std::string& /*plugin_name*/, const std::string& /*reason*/) {}
};

// The GUI's implementation (PluginImportDialog.cpp).
ImportUi& gui_import_ui();
// Replaces the GUI for tests; nullptr restores it.
void set_import_ui_for_testing(ImportUi* ui);
// How long a call waits for another EdgeSlicer dialog to close before it is refused (60 s).
void set_modal_wait_for_testing(std::chrono::milliseconds wait);

// D6: with "always allow", STL / STEP / OBJ load without a dialog; 3MF and ZIP always ask.
bool needs_dialog(bool always_allowed, const std::vector<StagedFile>& files);

struct ImportCall
{
    std::string           plugin_key;
    std::string           plugin_name;
    std::string           plugin_version;
    boost::filesystem::path storage_dir;
    // Files outside the storage folder the plugin may read (SourceAccess::may_read). Set by EdgeSlicer
    // from the plugin's saved grants or its mode, never from the call. Empty: the storage folder only.
    std::function<bool(const boost::filesystem::path&)> may_read;
    nlohmann::json        args;
    bool                  may_block_on_ui = true;  // false in a slicing step
    bool                  during_load     = false; // the plugin is being imported
    std::function<bool()> cancelled;
    // The plugin runs without the sandbox by the user's choice (design 2.5): its consent is treated as
    // given; an explicit "turned off" on its card is still honoured, and every content check stays.
    bool                  unconfined      = false;
};

struct ImportOutcome
{
    bool           ok = false;
    nlohmann::json value; // {"imported": [names], "skipped": [{"name","reason"}], "cancelled": bool}
    std::string    error; // starts with k_refused_prefix for a refusal
};

// Marks the calling thread as running an in-process slicing step for its lifetime (the hosted
// path knows this from the job instead): import_files is refused there (D10).
class ScopedSlicingStep
{
public:
    ScopedSlicingStep();
    ~ScopedSlicingStep();
    static bool active();
    ScopedSlicingStep(const ScopedSlicingStep&)            = delete;
    ScopedSlicingStep& operator=(const ScopedSlicingStep&) = delete;
};

// The whole call: argument checks, refused contexts (D10), import access (D5), the one-dialog
// gate and rate limit, staging (PR 1), the dialog or the "always allow" path (D6), commit and load.
ImportOutcome run_import(const ImportCall& call);

}} // namespace Slic3r::plugin_import

#endif // slic3r_PluginImportApi_hpp_
