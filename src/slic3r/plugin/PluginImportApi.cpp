#include "PluginImportApi.hpp"

#include "PluginTrust.hpp"

#include <libslic3r/UntrustedInput.hpp>

#include <boost/log/trivial.hpp>

#include <atomic>
#include <mutex>
#include <thread>

namespace Slic3r { namespace plugin_import {

namespace {

constexpr std::size_t k_max_path_bytes   = 4096;
constexpr std::size_t k_max_source_bytes = 2048;

std::mutex& ui_mutex()
{
    static std::mutex m;
    return m;
}

ImportUi*& ui_for_testing()
{
    static ImportUi* ui = nullptr;
    return ui;
}

std::atomic<long long>& modal_wait_ms()
{
    static std::atomic<long long> ms{60000};
    return ms;
}

ImportUi& current_ui()
{
    {
        std::lock_guard<std::mutex> lock(ui_mutex());
        if (ui_for_testing() != nullptr)
            return *ui_for_testing();
    }
    return gui_import_ui();
}

nlohmann::json skipped_json(const std::vector<SkippedFile>& skipped)
{
    nlohmann::json out = nlohmann::json::array();
    for (const SkippedFile& s : skipped)
        out.push_back({{"name", s.name}, {"reason", s.reason}});
    return out;
}

} // namespace

namespace {
thread_local int t_slicing_steps = 0;
}
ScopedSlicingStep::ScopedSlicingStep() { ++t_slicing_steps; }
ScopedSlicingStep::~ScopedSlicingStep() { --t_slicing_steps; }
bool ScopedSlicingStep::active() { return t_slicing_steps > 0; }

void set_import_ui_for_testing(ImportUi* ui)
{
    std::lock_guard<std::mutex> lock(ui_mutex());
    ui_for_testing() = ui;
}

void set_modal_wait_for_testing(std::chrono::milliseconds wait) { modal_wait_ms().store(wait.count()); }

bool parse_import_args(const nlohmann::json& args, ImportRequest& out, std::string& error)
{
    out = ImportRequest{};
    if (!args.is_object()) {
        error = "arguments must be an object";
        return false;
    }
    const auto paths = args.find("paths");
    if (paths == args.end() || !paths->is_array()) {
        error = "paths must be a list of file paths";
        return false;
    }
    if (paths->empty()) {
        error = "paths is empty";
        return false;
    }
    if (paths->size() > limits().max_files) {
        error = "at most " + std::to_string(limits().max_files) + " files per call";
        return false;
    }
    for (const nlohmann::json& p : *paths) {
        if (!p.is_string()) {
            error = "every path must be a string";
            return false;
        }
        const std::string s = p.get<std::string>();
        if (s.empty() || s.size() > k_max_path_bytes) {
            error = "a path is empty or too long";
            return false;
        }
        out.paths.push_back(s);
    }
    const auto title = args.find("title");
    if (title != args.end() && !title->is_null()) {
        if (!title->is_string()) {
            error = "title must be a string";
            return false;
        }
        if (title->get<std::string>().size() > limits().max_title_bytes) {
            error = "title is longer than " + std::to_string(limits().max_title_bytes) + " bytes";
            return false;
        }
        out.title = title->get<std::string>();
        for (char& c : out.title)
            if (static_cast<unsigned char>(c) < 0x20)
                c = ' ';
    }
    const auto source = args.find("source");
    if (source != args.end() && !source->is_null()) {
        if (!source->is_string()) {
            error = "source must be a string";
            return false;
        }
        const std::string s = source->get<std::string>();
        untrusted::Url    u;
        // Display only: a page address, never fetched. Anything else is dropped.
        if (s.size() <= k_max_source_bytes && untrusted::parse_url(s, u) && (u.scheme == "https" || u.scheme == "http") && !u.has_userinfo)
            out.source = s;
    }
    if (const auto via = args.find("via"); via != args.end() && (*via == "window" || *via == "program"))
        out.via = via->get<std::string>();
    return true;
}

std::string ui_state_refusal(const UiState& state)
{
    if (!state.has_plater)
        return "EdgeSlicer has no plate to add models to";
    if (state.preview_only)
        return "Cannot add models when in preview mode";
    if (!state.window_shown)
        return "EdgeSlicer's window is not open, so nobody can answer the import question";
    if (state.modal_open)
        return "another EdgeSlicer dialog is open; try again when it is closed";
    return {};
}

bool needs_dialog(bool always_allowed, const std::vector<StagedFile>& files)
{
    if (!always_allowed)
        return true;
    for (const StagedFile& f : files)
        if (f.kind == FileKind::ThreeMf || f.kind == FileKind::Zip)
            return true;
    return false;
}

static ImportOutcome run_import_checked(const ImportCall& call, std::string& failure)
{
    ImportOutcome out;
    auto          refuse = [&out](const std::string& reason) {
        out.ok    = false;
        out.error = std::string(k_refused_prefix) + reason;
        return out;
    };

    ImportRequest req;
    std::string   error;
    if (!parse_import_args(call.args, req, error)) {
        out.error = "bad import_files call: " + error;
        return out;
    }
    if (call.during_load)
        return refuse("import_files is not available while the plugin is being loaded; call it from a script or a window callback");
    if (!call.may_block_on_ui)
        return refuse("import_files is not available in a slicing step");

    const plugin_trust::LanAccess access = plugin_trust::import_access(call.plugin_key, call.plugin_version);
    if (access == plugin_trust::LanAccess::Denied)
        return refuse("imports from this plugin are turned off; allow them again from its card in Home > Plugins");

    std::string gate_reason;
    if (!ImportGate::instance().try_begin(call.plugin_key, gate_reason))
        return refuse(gate_reason);
    bool cancelled = false;
    struct GateEnd
    {
        const std::string& key;
        bool&              cancelled;
        ~GateEnd() { ImportGate::instance().end(key, cancelled); }
    } gate_end{call.plugin_key, cancelled};

    ImportUi& ui = current_ui();
    // Another dialog of EdgeSlicer may be open (a settings dialog, a question): wait for it, then give up.
    UiState    state    = ui.state();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(modal_wait_ms().load());
    const bool may_wait = !ui.on_ui_thread();
    while (may_wait && state.modal_open && state.has_plater && std::chrono::steady_clock::now() < deadline && !(call.cancelled && call.cancelled())) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        state = ui.state();
    }
    const bool tell_user = !req.via.empty();
    if (const std::string why = ui_state_refusal(state); !why.empty()) {
        if (tell_user && state.window_shown)
            failure = why;
        return refuse(why);
    }

    StageResult staged = stage_files(call.plugin_key, SourceAccess{call.storage_dir, call.may_read}, req.paths);
    if (!staged.ok) {
        if (tell_user)
            failure = staged.error;
        out.error = "bad import_files call: " + staged.error;
        return out;
    }
    struct Discard
    {
        const StageResult& r;
        ~Discard() { discard_batch(r); } // a no-op once committed (the folder is gone)
    } discard{staged};

    nlohmann::json value = {{"imported", nlohmann::json::array()}, {"skipped", skipped_json(staged.skipped)}, {"cancelled", false}};
    if (staged.files.empty()) {
        BOOST_LOG_TRIVIAL(info) << "plugin " << call.plugin_key << ": import_files: nothing usable (" << staged.skipped.size()
                                << " skipped)";
        if (tell_user && !staged.skipped.empty())
            failure = staged.skipped.front().name + ": " + staged.skipped.front().reason;
        out.ok    = true;
        out.value = std::move(value);
        return out;
    }

    // Unconfined (the user's choice): no question for model files; a 3MF or ZIP is still asked about
    // (how its settings load is a content check, not consent).
    const bool   always = access == plugin_trust::LanAccess::Allowed || call.unconfined;
    const bool   asked  = needs_dialog(always, staged.files);
    DialogAnswer answer;
    answer.import = true;
    if (asked) {
        DialogRequest request;
        request.plugin_key         = call.plugin_key;
        request.plugin_name        = call.plugin_name.empty() ? call.plugin_key : call.plugin_name;
        request.title              = req.title;
        request.source             = req.source;
        request.files              = staged.files;
        request.skipped            = staged.skipped;
        request.offer_always_allow = !always;
        request.offer_open_project = staged.files.size() == 1 && staged.files.front().kind == FileKind::ThreeMf;
        if (request.offer_open_project)
            request.project_has_settings = ui.project_has_object_settings(staged.files.front().staged_path);
        answer = ui.ask(request);
        if (!answer.import) {
            cancelled          = true;
            value["cancelled"] = true;
            BOOST_LOG_TRIVIAL(info) << "plugin " << call.plugin_key << ": import_files cancelled by the user";
            out.ok    = true;
            out.value = std::move(value);
            return out;
        }
        // The plugin cannot reach these through the dialog either.
        if (!request.offer_open_project)
            answer.mode = ProjectMode::GeometryOnly;
        if (answer.mode == ProjectMode::GeometryWithObjectSettings && !request.project_has_settings)
            answer.mode = ProjectMode::GeometryOnly;
        if (answer.always_allow && request.offer_always_allow) {
            std::string trust_error;
            if (!plugin_trust::set_import_access(call.plugin_key, call.plugin_version, true, trust_error))
                BOOST_LOG_TRIVIAL(warning) << "plugin " << call.plugin_key << ": \"always allow imports\" not saved: " << trust_error;
        }
    }

    std::vector<boost::filesystem::path> final_paths;
    boost::filesystem::path              session;
    if (!commit_batch(staged, call.plugin_key, final_paths, session, error)) {
        out.error = "the files could not be kept for import: " + error;
        if (tell_user)
            failure = out.error;
        return out;
    }
    LoadRequest load;
    load.plugin_key  = call.plugin_key;
    load.plugin_name = call.plugin_name.empty() ? call.plugin_key : call.plugin_name;
    load.files       = final_paths;
    load.mode        = answer.mode;
    load.asked       = asked;
    for (const StagedFile& f : staged.files)
        load.kinds.push_back(f.kind);
    if (!ui.load(load, error)) {
        out.error = "EdgeSlicer could not load the files: " + error;
        if (tell_user)
            failure = out.error;
        return out;
    }
    for (const StagedFile& f : staged.files)
        value["imported"].push_back(f.source_name);
    BOOST_LOG_TRIVIAL(info) << "plugin " << call.plugin_key << ": import_files added " << staged.files.size() << " file(s), skipped "
                            << staged.skipped.size() << (asked ? "" : " (always allowed)");
    out.ok    = true;
    out.value = std::move(value);
    return out;
}

ImportOutcome run_import(const ImportCall& call)
{
    // At most one per call that passed the gate, so the rate limit holds for these too.
    std::string         failure;
    const ImportOutcome out = run_import_checked(call, failure);
    if (!failure.empty())
        current_ui().report_failure(call.plugin_name.empty() ? call.plugin_key : call.plugin_name, failure);
    return out;
}

}} // namespace Slic3r::plugin_import
