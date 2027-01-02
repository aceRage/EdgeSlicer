#include "PluginHostChild.hpp"
#include "PluginHandoffWindow.hpp"
#include "PluginLocalhostRelay.hpp"

#include "PluginIpcChannel.hpp"
#include "PluginIpcProtocol.hpp"
#include "PluginSandbox.hpp"

#include <libslic3r/PrintConfig.hpp>
#include <libslic3r/Utils.hpp>
#include <slic3r/plugin/PluginAuditManager.hpp>
#include <slic3r/plugin/PluginImportApi.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/PluginTrust.hpp>
#include <slic3r/plugin/PluginUserFiles.hpp>
#include <slic3r/plugin/PyPluginTrampoline.hpp>
#include <slic3r/plugin/PythonInterpreter.hpp>
#include <slic3r/plugin/host/PluginHostUi.hpp>
#include <slic3r/plugin/host/PluginHostLayers.hpp>
#include <slic3r/plugin/pluginTypes/pages/PagesPluginCapability.hpp>
#include <slic3r/plugin/pluginTypes/script/ScriptPluginCapability.hpp>
#include <slic3r/plugin/pluginTypes/slicingPipeline/SlicingPipelinePluginCapability.hpp>

#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/cstdio.hpp>
#include <boost/nowide/fstream.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <unordered_map>
#include <iterator>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "slic3r/plugin/EdgePythonInclude.hpp"
#include <pybind11/gil.h>
#include <pybind11/pybind11.h>

namespace Slic3r::plugin_ipc {
namespace {

FILE*                       g_diag_log = nullptr;
Channel*                    g_channel  = nullptr;
std::recursive_mutex*       g_io_mutex = nullptr;
std::atomic<std::uint64_t>* g_next_id  = nullptr;
// True from reading a request until its reply is written (under g_io_mutex). Only then is
// EdgeSlicer reading this channel, so only then may a plugin thread use it (localhost relay).
bool                        g_request_active = false;

// After the handshake one thread reads the channel (2026-12-01). A plugin's own threads call
// EdgeSlicer too (3D Model Search posts its results from a worker thread, Spoolman tests its
// server from one), so a reply to one of them and EdgeSlicer's next request can arrive in any
// order. Before, the main loop and the calling thread both read the channel: the reply could go
// to the wrong reader and the page stayed at "searching...". Now replies (host_result,
// audit_result) go to the caller waiting for that id, everything else to the main loop, and
// writes are serialized.
class ChildMux
{
public:
    explicit ChildMux(Channel& channel) : m_channel(channel) {}
    ~ChildMux() { stop(); }

    void start()
    {
        m_reader = std::thread([this] { read_loop(); });
    }

    bool write(const nlohmann::json& msg, int timeout_ms, std::string& error)
    {
        std::lock_guard<std::mutex> lock(m_write_mutex);
        return m_channel.write_json(msg, timeout_ms, error);
    }

    // The main loop: EdgeSlicer's next request. False once the channel is closed.
    bool next_request(nlohmann::json& msg, std::string& error)
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_cv.wait(lock, [&] { return !m_requests.empty() || m_closed; });
        if (!m_requests.empty()) {
            msg = std::move(m_requests.front());
            m_requests.pop_front();
            return true;
        }
        error = m_close_error.empty() ? std::string("closed pipe") : m_close_error;
        return false;
    }

    // Any thread: writes request (its "id" set) and waits for the reply with that id.
    bool roundtrip(const nlohmann::json& request, std::uint64_t id, int timeout_ms, nlohmann::json& reply, std::string& error)
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_closed) {
                error = m_close_error.empty() ? std::string("closed pipe") : m_close_error;
                return false;
            }
            m_waiting.insert(id);
        }
        if (!write(request, k_default_timeout_ms, error)) {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_waiting.erase(id);
            return false;
        }
        std::unique_lock<std::mutex> lock(m_mutex);
        const auto                   ready = [&] { return m_replies.count(id) != 0 || m_closed; };
        if (timeout_ms < 0)
            m_cv.wait(lock, ready);
        else
            m_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), ready);
        m_waiting.erase(id);
        const auto it = m_replies.find(id);
        if (it == m_replies.end()) {
            error = m_closed ? (m_close_error.empty() ? std::string("closed pipe") : m_close_error) : std::string("host RPC timed out");
            return false;
        }
        reply = std::move(it->second);
        m_replies.erase(it);
        return true;
    }

    void stop()
    {
        if (!m_reader.joinable())
            return;
        m_stopping.store(true, std::memory_order_release);
        // The reader may sit in a blocking read: cancel it until it has gone (it can start a new
        // read just after a cancel).
        for (int i = 0; i < 40; ++i) {
            m_channel.cancel_pending_io();
            std::unique_lock<std::mutex> lock(m_mutex);
            if (m_cv.wait_for(lock, std::chrono::milliseconds(50), [&] { return m_reader_done; }))
                break;
        }
        bool done = false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            done = m_reader_done;
        }
        if (done)
            m_reader.join();
        else
            m_reader.detach(); // the process exits next; never block the shutdown on it
    }

private:
    void read_loop()
    {
        for (;;) {
            if (m_stopping.load(std::memory_order_acquire))
                break;
            nlohmann::json msg;
            std::string    error;
            if (!m_channel.read_json(msg, -1, error)) {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_closed      = true;
                m_close_error = error;
                break;
            }
            std::string type;
            try {
                type = msg.value("type", std::string());
            } catch (...) {}
            std::lock_guard<std::mutex> lock(m_mutex);
            if (type == k_type_host_result || type == k_type_audit_result) {
                std::uint64_t id = 0;
                try {
                    id = msg.value("id", static_cast<std::uint64_t>(0));
                } catch (...) {}
                if (m_waiting.count(id) != 0) {
                    m_replies[id] = std::move(msg);
                    m_cv.notify_all();
                } else {
                    child_diag("dropped a reply from EdgeSlicer nobody waits for any more (id " + std::to_string(id) + ", " + type + ")");
                }
                continue;
            }
            m_requests.push_back(std::move(msg));
            m_cv.notify_all();
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        m_closed      = true;
        m_reader_done = true;
        m_cv.notify_all();
    }

    Channel&                                           m_channel;
    std::thread                                        m_reader;
    std::mutex                                         m_write_mutex;
    std::mutex                                         m_mutex;
    std::condition_variable                            m_cv;
    std::deque<nlohmann::json>                         m_requests;
    std::set<std::uint64_t>                            m_waiting;
    std::unordered_map<std::uint64_t, nlohmann::json>  m_replies;
    bool                                               m_closed{false};
    bool                                               m_reader_done{false};
    std::string                                        m_close_error;
    std::atomic<bool>                                  m_stopping{false};
};

ChildMux*            g_mux     = nullptr;
PluginHandoffWindow* g_handoff = nullptr;

nlohmann::json rpc_roundtrip(nlohmann::json request, int timeout_ms = k_default_timeout_ms)
{
    if (g_channel == nullptr || g_io_mutex == nullptr || g_next_id == nullptr)
        throw std::runtime_error("plugin host RPC is not available");
    const std::uint64_t id = g_next_id->fetch_add(1, std::memory_order_relaxed);
    request["id"]          = id;
    std::string    error;
    nlohmann::json reply;
    const auto     exchange = [&]() {
        if (g_mux != nullptr) {
            if (!g_mux->roundtrip(request, id, timeout_ms, reply, error)) {
                child_diag("host RPC " + request.value("method", request.value("type", std::string())) + " failed: " + error);
                throw std::runtime_error(error.empty() ? "host RPC failed" : error);
            }
            return;
        }
        std::lock_guard<std::recursive_mutex> lock(*g_io_mutex);
        if (!g_channel->write_json(request, k_default_timeout_ms, error))
            throw std::runtime_error(error.empty() ? "host RPC write failed" : error);
        if (!g_channel->read_json(reply, timeout_ms, error))
            throw std::runtime_error(error.empty() ? "host RPC read failed" : error);
    };
    // Release the GIL only when this thread holds it (a Python binding calling in). A forwarded
    // permission request arrives with the GIL already released, and releasing it again would be
    // a fatal error in CPython 3.12.
    if (Py_IsInitialized() && PyGILState_Check()) {
        pybind11::gil_scoped_release release;
        exchange();
    } else {
        exchange();
    }
    return reply;
}

void stamp_request_id(nlohmann::json& reply, const nlohmann::json& request)
{
    if (request.contains("id"))
        reply["id"] = request["id"];
}

nlohmann::json execution_result_json(const ExecutionResult& result, bool cancelled, const nlohmann::json& request)
{
    nlohmann::json reply{
        {"type", k_type_result},  {"status", static_cast<int>(result.status)}, {"message", result.message}, {"data", result.data},
        {"cancelled", cancelled},
    };
    stamp_request_id(reply, request);
    return reply;
}

bool load_plugin(const nlohmann::json& msg, std::string& error)
{
    const std::string plugin_key = msg.value("plugin_key", std::string());
    if (plugin_key.empty()) {
        error = "plugin_key missing";
        return false;
    }
    PluginManager& manager = PluginManager::instance();
    // H5: trust.json is not readable here. Edge sends the tree hash it verified; trust
    // evaluation in this process accepts the plugin only while its files still hash to it.
    if (msg.contains("verified_sha256") && msg["verified_sha256"].is_string())
        plugin_trust::set_parent_verified_hash(plugin_key, msg["verified_sha256"].get<std::string>());
    else
        plugin_trust::set_parent_verified_hash(plugin_key, std::string());
    // Edge already resolved the entry. Do not scan the plugin directory: a helper .whl sitting
    // next to the .py entry is a hashed dependency, and find_installed_plugin_entry would treat
    // it as a second plugin and mark the package invalid.
    if (msg.contains("entry_path") && msg["entry_path"].is_string() && !msg["entry_path"].get<std::string>().empty()) {
        PluginDescriptor descriptor;
        descriptor.plugin_key        = plugin_key;
        descriptor.entry_path        = msg.value("entry_path", std::string());
        descriptor.plugin_root       = msg.value("plugin_root", std::string());
        descriptor.entry_package     = msg.value("entry_package", std::string());
        descriptor.name              = msg.value("name", plugin_key);
        descriptor.version           = msg.value("version", std::string());
        descriptor.installed_version = msg.value("installed_version", std::string());
        descriptor.required_orca_api = msg.value("required_orca_api", std::string());
        descriptor.author            = msg.value("author", std::string());
        descriptor.description       = msg.value("description", std::string());
        descriptor.metadata_valid    = true;
        descriptor.enabled           = true;
        manager.adopt_parent_descriptor(std::move(descriptor));
    }
    PluginDescriptor descriptor;
    if (!manager.try_get_plugin_descriptor(plugin_key, descriptor)) {
        error = "plugin not discovered: " + plugin_key;
        return false;
    }
    // One helper per plugin: threads the plugin starts itself run as this plugin (audit context,
    // host calls). Set before the import so on_load's own threads have it too.
    if (helper_plugin_key().empty())
        set_helper_plugin_key(plugin_key);
    if (manager.is_plugin_loaded(plugin_key))
        return true;
    manager.load_plugin(plugin_key, /*skip_deps=*/true);
    return manager.wait_for_plugin_load(plugin_key, std::chrono::seconds(120), error);
}

// True when the capability's Python class defines its own on_lifecycle_event (Orca's listener
// API). The base method is a pybind11 C++ function; anything else on the class is the plugin's.
bool python_overrides_lifecycle_event(const std::shared_ptr<PluginCapabilityInterface>& cap)
{
    if (!cap || !Py_IsInitialized())
        return false;
    try {
        pybind11::gil_scoped_acquire gil;
        try {
            pybind11::object self = pybind11::cast(cap);
            if (!self || self.is_none())
                return false;
            pybind11::object method = pybind11::getattr(pybind11::type::of(self), "on_lifecycle_event", pybind11::none());
            if (method.is_none())
                return false;
            PyObject* fn = method.ptr();
            if (PyInstanceMethod_Check(fn))
                fn = PyInstanceMethod_GET_FUNCTION(fn);
            return !PyCFunction_Check(fn);
        } catch (pybind11::error_already_set&) {
            return false; // the error is cleared when error_already_set is destroyed, under the GIL
        }
    } catch (...) {
        return false;
    }
}

// Delivers one lifecycle_event batch to the named capabilities of a loaded plugin, in order.
// A handler that raises costs only that call (counted in "failed"), as in-process.
nlohmann::json deliver_lifecycle_events(const nlohmann::json& msg)
{
    const std::string     plugin_key = msg.value("plugin_key", std::string());
    std::set<std::string> wanted;
    if (msg.contains("capabilities") && msg["capabilities"].is_array())
        for (const auto& name : msg["capabilities"])
            if (name.is_string())
                wanted.insert(name.get<std::string>());
    std::vector<std::shared_ptr<PluginCapabilityInterface>> listeners;
    for (const auto& cap : PluginManager::instance().get_plugin_capabilities(plugin_key, PluginCapabilityType::Unknown, false))
        if (cap && wanted.count(cap->name()) != 0)
            listeners.push_back(cap);

    std::uint64_t delivered = 0;
    std::uint64_t failed    = 0;
    std::string   first_error;
    if (msg.contains("events") && msg["events"].is_array()) {
        for (const auto& value : msg["events"]) {
            LifecycleEventSnapshot snapshot;
            std::string            why;
            if (!lifecycle_event_from_json(value, snapshot, why)) {
                ++failed;
                continue;
            }
            const LifecycleEventContext ctx = context_from_snapshot(snapshot);
            for (const auto& cap : listeners) {
                try {
                    cap->on_lifecycle_event(snapshot.event, ctx);
                    ++delivered;
                } catch (const std::exception& ex) {
                    ++failed;
                    child_diag("on_lifecycle_event raised in " + plugin_key + "/" + cap->name() + ": " + ex.what());
                    if (first_error.empty())
                        first_error = ex.what();
                } catch (...) {
                    ++failed;
                }
            }
        }
    }
    nlohmann::json reply{{"type", k_type_event_ok}, {"delivered", delivered}, {"failed", failed}};
    if (!first_error.empty())
        reply["first_error"] = first_error.substr(0, 2000);
    return reply;
}

// D3: what EdgeSlicer needs to know about a plugin this helper imported. Every capability the
// plugin registered (enabled or not), its custom config HTML and its default config. Calls into
// the plugin (get_config_ui / get_default_config) are contained: a raising one costs only that
// field, as in-process.
std::vector<HostedCapabilityInfo> describe_loaded_capabilities(const std::string& plugin_key)
{
    std::vector<HostedCapabilityInfo> out;
    // Config and page HTML of this reply together: kept under k_max_load_ui_total_bytes so the
    // load_ok always fits one message.
    std::size_t ui_bytes = 0;
    for (const auto& cap : PluginManager::instance().get_plugin_capabilities(plugin_key, PluginCapabilityType::Unknown, false)) {
        if (!cap)
            continue;
        HostedCapabilityInfo info;
        info.name          = cap->name();
        info.type          = cap->type();
        info.has_config_ui = cap->config_ui_available();
        if (info.has_config_ui) {
            try {
                info.config_ui = cap->get_config_ui();
            } catch (...) {
                info.config_ui.clear();
            }
            if (info.config_ui.empty() || info.config_ui.size() > k_max_config_ui_bytes ||
                ui_bytes + info.config_ui.size() > k_max_load_ui_total_bytes) {
                info.has_config_ui = false;
                info.config_ui.clear();
            }
            ui_bytes += info.config_ui.size();
        }
        // A page's HTML (Orca shows it as a main-window tab). EdgeSlicer shows hosted pages from
        // this copy, so get_ui() runs here, at import, contained like get_config_ui().
        if (info.type == PluginCapabilityType::Pages) {
            if (auto page = std::dynamic_pointer_cast<PagesPluginCapability>(cap)) {
                try {
                    info.page_ui = page->get_ui();
                } catch (const std::exception& ex) {
                    child_diag("page '" + info.name + "' of " + plugin_key + ": get_ui() raised: " + ex.what());
                    info.page_ui.clear();
                } catch (...) {
                    info.page_ui.clear();
                }
            }
            if (info.page_ui.size() > k_max_page_ui_bytes || ui_bytes + info.page_ui.size() > k_max_load_ui_total_bytes) {
                child_diag("page '" + info.name + "' of " + plugin_key + ": its HTML (" + std::to_string(info.page_ui.size()) +
                           " bytes) is too large to show");
                info.page_ui.clear();
            }
            ui_bytes += info.page_ui.size();
        }
        try {
            nlohmann::json defaults = cap->get_default_config();
            if (defaults.is_object())
                info.default_config = std::move(defaults);
        } catch (...) {}
        info.lifecycle_events = python_overrides_lifecycle_event(cap);
        out.push_back(std::move(info));
        if (out.size() >= k_max_capabilities)
            break;
    }
    return out;
}

ScriptCompletion run_script(const std::string& plugin_key, const std::string& capability_name)
{
    ScriptCompletion completion;
    auto             cap = PluginManager::instance().get_plugin_capability({PluginCapabilityType::Script, capability_name, plugin_key});
    if (!cap) {
        completion.error = "script capability not found";
        return completion;
    }

    std::mutex              mutex;
    std::condition_variable cv;
    bool                    done = false;
    const bool started           = ScriptAsyncRuntime::instance().start(plugin_key, capability_name, cap, [&](const ScriptCompletion& c) {
        std::lock_guard<std::mutex> lock(mutex);
        completion = c;
        done       = true;
        cv.notify_all();
    });
    if (!started) {
        completion.error = "failed to start script in plugin host";
        return completion;
    }
    std::unique_lock<std::mutex> lock(mutex);
    cv.wait(lock, [&] { return done; });
    return completion;
}

ExecutionResult run_post_process(const nlohmann::json& msg, std::string& error, bool* gcode_file_used)
{
    const std::string plugin_key      = msg.value("plugin_key", std::string());
    const std::string capability_name = msg.value("capability_name", std::string());
    auto cap      = PluginManager::instance().get_plugin_capability({PluginCapabilityType::SlicingPipeline, capability_name, plugin_key});
    auto pipeline = std::dynamic_pointer_cast<SlicingPipelinePluginCapability>(cap);
    if (!pipeline) {
        error = "post-process capability not found";
        return ExecutionResult::failure(PluginResult::FatalError, error);
    }

    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    if (msg.contains("config") && msg["config"].is_object()) {
        ConfigSubstitutionContext subst{ForwardCompatibilitySubstitutionRule::EnableSilent};
        for (auto it = msg["config"].begin(); it != msg["config"].end(); ++it) {
            if (!config.has(it.key()) || !it.value().is_string())
                continue;
            try {
                config.set_deserialize(it.key(), it.value().get<std::string>(), subst);
            } catch (...) {}
        }
    }

    SlicingPipelineContext ctx;
    ctx.orca_version = msg.value("orca_version", std::string());
    ctx.step         = SlicingPipelineStepPlugin::psGCodePostProcess;
    ctx.host         = msg.value("host", std::string());
    ctx.output_name  = msg.value("output_name", std::string());
    ctx.full_config  = &config;

    // EdgeSlicer staged the G-code in this plugin's storage folder (k_field_gcode_file is a bare
    // name, joined here to our own folder) and copies it back after the reply. The plugin edits
    // it in place; the helper never reads the whole file and never removes it.
    boost::filesystem::path work;
    if (msg.contains(k_field_gcode_file)) {
        const std::string name = msg[k_field_gcode_file].is_string() ? msg[k_field_gcode_file].get<std::string>() : std::string();
        if (!is_gcode_staging_name(name)) {
            error = "bad staged G-code name";
            return ExecutionResult::failure(PluginResult::FatalError, error);
        }
        try {
            work = boost::filesystem::path(PluginManager::instance().get_storage_dir(plugin_key)) / name;
        } catch (...) {
            error = "no plugin storage folder for the staged G-code";
            return ExecutionResult::failure(PluginResult::FatalError, error);
        }
        boost::system::error_code ec;
        if (!boost::filesystem::is_regular_file(boost::filesystem::symlink_status(work, ec)) || ec) {
            error = "the staged G-code is missing in the plugin host";
            return ExecutionResult::failure(PluginResult::FatalError, error);
        }
        ctx.gcode_path = work.string();
        if (gcode_file_used != nullptr)
            *gcode_file_used = true;
    }

    struct WritePin
    {
        explicit WritePin(const boost::filesystem::path& gcode)
        {
            if (gcode.empty())
                return;
            PluginAuditManager::instance().pin_writes_to(gcode.parent_path(),
                                                         "write outside plugin_data; hosted post-process G-code is ctx.gcode_path");
        }
        ~WritePin() { PluginAuditManager::instance().clear_write_pin(); }
    } pin{work};
    return pipeline->execute(ctx);
}

// Step.posSlice for a hosted slicing-pipeline plugin (proxied layer geometry): the plugin edits a
// copy of the object's layers; the edits go back in `geometry_out` and EdgeSlicer checks and
// applies them. The plugin sees the same classes and methods as in-process.
ExecutionResult run_layer_geometry(const nlohmann::json& msg, std::string& error, nlohmann::json& geometry_out)
{
    const std::string plugin_key      = msg.value("plugin_key", std::string());
    const std::string capability_name = msg.value("capability_name", std::string());
    auto cap      = PluginManager::instance().get_plugin_capability({PluginCapabilityType::SlicingPipeline, capability_name, plugin_key});
    auto pipeline = std::dynamic_pointer_cast<SlicingPipelinePluginCapability>(cap);
    if (!pipeline) {
        error = "slicing-pipeline capability not found";
        return ExecutionResult::failure(PluginResult::FatalError, error);
    }

    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    if (msg.contains("config") && msg["config"].is_object()) {
        ConfigSubstitutionContext subst{ForwardCompatibilitySubstitutionRule::EnableSilent};
        for (auto it = msg["config"].begin(); it != msg["config"].end(); ++it) {
            if (!config.has(it.key()) || !it.value().is_string())
                continue;
            try {
                config.set_deserialize(it.key(), it.value().get<std::string>(), subst);
            } catch (...) {}
        }
    }

    auto object = std::make_unique<plugin_layers::HostedPrintObject>();
    if (!plugin_layers::build_hosted_object(msg.value("geometry", nlohmann::json::object()), *object, error))
        return ExecutionResult::failure(PluginResult::FatalError, error);

    SlicingPipelineContext ctx;
    ctx.orca_version                       = msg.value("orca_version", std::string());
    ctx.step                               = SlicingPipelineStepPlugin::posSlice;
    ctx.full_config                        = &config;
    plugin_layers::HostedPrintObject* raw = object.get();
    ctx.hosted_object                      = [raw]() { return pybind11::cast(raw, pybind11::return_value_policy::reference); };

    ExecutionResult result = pipeline->execute(ctx);
    if (result.status == PluginResult::Success) {
        try {
            geometry_out = plugin_layers::hosted_result(*object);
        } catch (const std::exception& ex) {
            error = std::string("the plugin's slices cannot be sent back: ") + ex.what();
            return ExecutionResult::failure(PluginResult::FatalError, error);
        }
    }
    return result;
}

} // namespace

void flush_handoff_window()
{
    if (g_handoff != nullptr)
        g_handoff->flush();
}

std::unique_lock<std::recursive_mutex> lock_child_request(bool& active)
{
    if (g_io_mutex == nullptr) {
        active = false;
        return {};
    }
    std::unique_lock<std::recursive_mutex> lock(*g_io_mutex);
    active = g_request_active;
    return lock;
}

nlohmann::json call_host(const std::string& method, const nlohmann::json& args)
{
    // A message box waits on the person, not on EdgeSlicer.
    // An import waits on the person too (the import question, then the load).
    // A preset change waits on the person too (the consent question, an unsaved-changes dialog).
    const bool waits_on_person = method == "host.ui.message" || method == "host.plater.import_files" ||
                                 method == "host.preset.begin_update" || method == "host.preset.commit" || plugin_files::may_ask(method);
    return call_host(method, args, waits_on_person ? k_blocking_ui_timeout_ms : k_default_timeout_ms);
}

nlohmann::json call_host(const std::string& method, const nlohmann::json& args, int timeout)
{
    nlohmann::json request = {
        {"type", k_type_host_call},
        {"method", method},
        {"plugin_key", PluginAuditManager::instance().current_plugin()},
        {"capability", PluginAuditManager::instance().current_capability()},
        {"args", args},
    };
    const nlohmann::json reply = rpc_roundtrip(std::move(request), timeout);
    if (reply.value("type", std::string()) != k_type_host_result)
        throw std::runtime_error("unexpected host RPC reply");
    if (!reply.value("ok", false))
        throw std::runtime_error(reply.value("error", std::string("host RPC denied")));
    return reply.value("value", nlohmann::json::object());
}

AuditDecision rpc_audit_check(const std::string&              event_name,
                              const std::vector<std::string>& targets,
                              bool                            is_write,
                              const std::string&              event_type)
{
    nlohmann::json request = {
        {"type", k_type_audit_check},
        {"event", event_name},
        {"event_type", event_type},
        {"is_write", is_write},
        {"targets", targets},
        {"plugin_key", PluginAuditManager::instance().current_plugin()},
        {"capability", PluginAuditManager::instance().current_capability()},
    };
    try {
        const nlohmann::json reply = rpc_roundtrip(std::move(request));
        AuditDecision        d;
        d.allowed = reply.value("ok", false);
        d.reason  = reply.value("reason", std::string());
        return d;
    } catch (const std::exception& ex) {
        return {false, ex.what()};
    }
}

AuditDecision rpc_audit_decide(const std::string&                  event_name,
                               int                                 category,
                               const std::vector<std::string>&     targets,
                               const plugin_net::HttpsDestination& destination)
{
    nlohmann::json request = {
        {"type", k_type_audit_check},
        {"event", event_name},
        {"event_type", std::to_string(category)},
        {"category", category},
        {"decide", true},
        {"is_write", false},
        {"targets", targets},
        {"plugin_key", PluginAuditManager::instance().current_plugin()},
        {"capability", PluginAuditManager::instance().current_capability()},
    };
    if (!destination.host.empty())
        request["destination"] = {{"host", destination.host}, {"port", destination.port}, {"https", destination.https}};
    try {
        // The answer can wait on the person (a permission question in EdgeSlicer).
        const nlohmann::json reply = rpc_roundtrip(std::move(request), k_blocking_ui_timeout_ms);
        AuditDecision        d;
        d.allowed = reply.value("ok", false);
        d.reason  = reply.value("reason", std::string());
        if (!d.allowed)
            child_diag("EdgeSlicer denied " + event_name + (d.reason.empty() ? std::string() : ": " + d.reason));
        return d;
    } catch (const std::exception& ex) {
        child_diag("permission question for " + event_name + " failed: " + ex.what());
        return {false, ex.what()};
    }
}

bool rpc_request_permissions(const std::string& plugin_key, const PluginPermissions& requested)
{
    nlohmann::json request = {
        {"type", k_type_host_call},
        {"method", k_method_request_permissions},
        {"plugin_key", plugin_key},
        {"capability", std::string()},
        {"args", permissions_to_json(requested)},
    };
    try {
        const nlohmann::json reply = rpc_roundtrip(std::move(request));
        if (!reply.is_object() || reply.value("type", std::string()) != k_type_host_result || !reply.value("ok", false))
            return false;
        const auto value = reply.find("value");
        if (value == reply.end() || !value->is_object())
            return false;
        const auto granted = value->find("granted");
        return granted != value->end() && granted->is_boolean() && granted->get<bool>();
    } catch (const std::exception& ex) {
        child_diag(std::string("permission request failed: ") + ex.what());
        return false;
    }
}

void set_child_diag_log_path(const std::string& path)
{
    if (path.empty())
        return;
    FILE* f = boost::nowide::fopen(path.c_str(), "a");
    if (f == nullptr)
        return;
    setvbuf(f, nullptr, _IONBF, 0);
#ifdef _WIN32
    if (_dup2(_fileno(f), _fileno(stderr)) == 0)
        ::SetStdHandle(STD_ERROR_HANDLE, reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(f))));
#else
    (void) ::dup2(::fileno(f), STDERR_FILENO);
#endif
    g_diag_log = f;
}

void child_diag(const std::string& msg)
{
    // After set_child_diag_log_path, stderr is the log file (and CPython fatal/faulthandler).
    // Milliseconds since the helper started, so a slow step shows.
    static const auto start = std::chrono::steady_clock::now();
    const long long   ms    = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    std::fprintf(stderr, "edge-plugin-host: [%lld ms] %s\n", ms, msg.c_str());
    std::fflush(stderr);
}

int run_child(Channel& channel)
{
    g_channel = &channel;
    std::recursive_mutex       io_mutex;
    std::atomic<std::uint64_t> next_id{1};
    g_io_mutex = &io_mutex;
    g_next_id  = &next_id;

    child_diag("run_child: waiting for hello");
    std::string    error;
    nlohmann::json hello;
    if (!channel.read_json(hello, k_handshake_timeout_ms, error)) {
        child_diag("handshake read failed: " + error);
        BOOST_LOG_TRIVIAL(error) << "edge-plugin-host handshake read failed: " << error;
        return k_host_exit_handshake;
    }
    if (hello.value("type", std::string()) != k_type_hello) {
        child_diag("expected hello, got " + hello.value("type", std::string()));
        BOOST_LOG_TRIVIAL(error) << "edge-plugin-host expected hello";
        return k_host_exit_handshake;
    }
    int remote = hello.value("protocol_version", 0);
    if (!handshake_versions_compatible(remote, error)) {
        child_diag("protocol mismatch: " + error);
        nlohmann::json err = {{"type", k_type_error}, {"message", error}};
        (void) channel.write_json(err, k_handshake_timeout_ms, error);
        return k_host_exit_protocol;
    }
    if (hello.contains("data_dir") && hello["data_dir"].is_string()) {
        const std::string dir = hello["data_dir"].get<std::string>();
        child_diag("set_data_dir " + dir);
        Slic3r::set_data_dir_tolerant(dir);
    }
    if (hello.contains("resources_dir") && hello["resources_dir"].is_string())
        Slic3r::set_resources_dir(hello["resources_dir"].get<std::string>());

    SandboxSpec spec;
    if (hello.contains("sandbox") && hello["sandbox"].is_object()) {
        std::string spec_error;
        if (!sandbox_spec_from_json(hello["sandbox"], spec, spec_error)) {
            child_diag("sandbox spec: " + spec_error);
            nlohmann::json err = {{"type", k_type_error}, {"message", spec_error}};
            (void) channel.write_json(err, k_handshake_timeout_ms, error);
            return k_host_exit_spec;
        }
    }
    if (spec.python_home.empty())
        spec.python_home = PythonInterpreter::bundled_python_home();
    if (spec.plugin_root.empty() && !Slic3r::data_dir().empty())
        spec.plugin_root = (boost::filesystem::path(Slic3r::data_dir()) / "orca_plugins").string();
    child_diag("python_home " + spec.python_home);
    child_diag("plugin_root " + spec.plugin_root);

    prepare_helper_folders(spec);
    child_diag("Py init start");
    if (!PluginManager::instance().initialize(/*install_hooks=*/false)) {
        const std::string py_err = PythonInterpreter::instance().last_error();
        child_diag("Py init failed: " + py_err);
        nlohmann::json err = {{"type", k_type_error}, {"message", "failed to initialize plugin manager: " + py_err}};
        (void) channel.write_json(err, k_handshake_timeout_ms, error);
        return k_host_exit_python;
    }
    child_diag("Py init end");

    // After CPython starts so encodings/libpython already opened, before load/execute so a
    // plugin import cannot observe the unsandboxed filesystem. Landlock is inherited.
    // Windows AppContainer is parent-applied at CreateProcess; this call is then a no-op report.
    SandboxReport report;
    std::string   sandbox_error;
    child_diag("apply_os_sandbox start");
    if (spec.unconfined) {
        // The user chose "Run without the sandbox" for this plugin (EdgeSlicer decided; the parent
        // also checks the token itself). The helper stays a separate process; nothing is applied.
        set_child_unconfined(true);
        report.applied = false;
        report.kind    = k_sandbox_kind_none;
        report.detail  = k_unconfined_detail;
        report.network = true;
        report.exec    = true;
        child_diag("no OS sandbox: " + report.detail);
    } else
#ifdef __APPLE__
    if (spec.dev_seatbelt_probe) {
        // Always reply. A failed or restrictive probe used to die/block inside
        // sandbox_init and leave the parent hanging until handshake timeout.
        // hello_ok.sandbox carries the result; do not log after apply (that write
        // was one of the hang hypotheses).
        (void) apply_os_sandbox(spec, report, sandbox_error);
    } else
#endif
    {
        const bool sandboxed = apply_os_sandbox(spec, report, sandbox_error);
        if (!sandboxed) {
            child_diag("apply_os_sandbox failed: " + sandbox_error);
            BOOST_LOG_TRIVIAL(error) << "edge-plugin-host OS sandbox not applied: " << sandbox_error;
        }
    }
    child_diag("apply_os_sandbox end kind=" + report.kind + " applied=" + (report.applied ? "1" : "0"));

    // H1: dependencies installed for plugins become importable only now, after the sandbox. The
    // interpreter started with site imports off, so nothing from that folder ran before this.
    // Without the sandbox: only the folder EdgeSlicer named, never the shared one, which every
    // sandboxed plugin's requirements are installed into (PluginPrivatePackages.hpp).
    {
        std::string packages_error;
        if (spec.unconfined) {
            if (!spec.private_packages.empty())
                set_child_private_folder(boost::filesystem::path(spec.private_packages).parent_path().string());
            if (!PythonInterpreter::instance().use_private_packages(spec.private_packages, packages_error)) {
                child_diag("own packages not on sys.path: " + packages_error);
                nlohmann::json err = {{"type", k_type_error}, {"message", "own packages: " + packages_error}};
                (void) channel.write_json(err, k_handshake_timeout_ms, error);
                return k_host_exit_spec;
            }
        } else if (!PythonInterpreter::instance().add_shared_packages_to_sys_path(packages_error))
            child_diag("shared packages not on sys.path: " + packages_error);
    }

    // Localhost relay (owner 2026-12-01): only for a plugin the user allowed localhost for.
    // EdgeSlicer checks every relayed request again; this only routes them. Unconfined: sockets
    // are direct, no shim.
    if (spec.allow_localhost && !spec.unconfined) {
        std::string shim_error;
        if (install_localhost_shim(spec.relay_hosts, shim_error))
            child_diag("localhost relay shim installed");
        else
            child_diag("localhost relay shim not installed: " + shim_error);
    }

    // Open shim (owner 2026-12-03): links, files and folders a plugin opens go to EdgeSlicer,
    // which checks and asks (PluginOpenApi.hpp). Every plugin: it only routes, it grants nothing.
    // Unconfined (design 2.5): only the slicer-executable-with-model-files case is routed (so the
    // plugin does not start a second EdgeSlicer); everything else goes to the OS directly.
    {
        std::string shim_error;
        if (install_open_shim(shim_error, /*slicer_only=*/spec.unconfined))
            child_diag("open shim installed");
        else
            child_diag("open shim not installed: " + shim_error);
    }
    {
        std::string shim_error;
        if (!install_files_shim(spec, shim_error))
            child_diag("files shim not installed: " + shim_error);
    }

    nlohmann::json hello_ok = {{"type", k_type_hello_ok},
                               {"protocol_version", k_protocol_version},
                               {"sandbox", sandbox_report_to_json(report)}};
    ChildMux mux(channel);
    mux.start();
    g_mux = &mux;
    struct MuxReset
    {
        ~MuxReset() { g_mux = nullptr; }
    } mux_reset;
    if (!mux.write(hello_ok, k_handshake_timeout_ms, error))
        return 2;
    child_diag("ready");

    // The window plugins look for to hand a model to the slicer (PluginHandoffWindow.hpp). Best effort:
    // without it the helper works as before. Every check is EdgeSlicer's; this only names the files.
    PluginHandoffWindow handoff;
    {
        PluginHandoffWindow::Options options;
        options.log     = child_diag;
        options.deliver = [](const std::vector<std::string>& paths) {
            (void) call_host(plugin_import::k_method_import_files, {{"paths", paths}, {"via", "window"}});
        };
        std::string window_error;
        if (handoff.start(std::move(options), window_error)) {
            child_diag("hand-off window ready");
            g_handoff = &handoff;
        } else
            child_diag("no hand-off window: " + window_error);
    }

    // Writes a reply and ends the request: from here on EdgeSlicer is not reading this channel
    // until it sends the next one.
    // Written through the mux (its single writer); the request ends under the channel lock the
    // localhost relay checks.
    const auto finish_request = [&mux, &io_mutex](const nlohmann::json& reply, int timeout_ms, std::string& err) {
        std::lock_guard<std::recursive_mutex> lock(io_mutex);
        g_request_active = false;
        return mux.write(reply, timeout_ms, err);
    };
    for (;;) {
        nlohmann::json msg;
        if (!mux.next_request(msg, error)) {
            BOOST_LOG_TRIVIAL(info) << "edge-plugin-host channel closed: " << error;
            child_diag("channel closed: " + error);
            break;
        }
        {
            std::lock_guard<std::recursive_mutex> lock(io_mutex);
            g_request_active = true;
        }
        const std::string type = msg.value("type", std::string());
        if (type != k_type_event && type != k_type_ui_event) // those can come many times a second
            child_diag("request " + type);
        // A slow request is named in the helper log (time from receipt to reply).
        struct SlowRequestNote
        {
            std::string                           type;
            std::chrono::steady_clock::time_point start{std::chrono::steady_clock::now()};
            ~SlowRequestNote()
            {
                const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
                if (ms >= 1000)
                    child_diag("request " + type + " took " + std::to_string(ms) + " ms");
            }
        } slow_note{type};
        if (type == k_type_shutdown) {
            nlohmann::json ok = {{"type", k_type_shutdown_ok}};
            stamp_request_id(ok, msg);
            (void) finish_request(ok, 1000, error);
            break;
        }
        if (type == k_type_cancel) {
            nlohmann::json reply = {{"type", k_type_error}, {"message", "cancelled"}, {"cancelled", true}};
            stamp_request_id(reply, msg);
            if (!finish_request(reply, k_default_timeout_ms, error))
                break;
            continue;
        }
        if (type == k_type_load) {
            std::string    load_error;
            nlohmann::json reply;
            if (load_plugin(msg, load_error)) {
                reply = {{"type", k_type_load_ok}};
                try {
                    reply["capabilities"] = hosted_capabilities_to_json(describe_loaded_capabilities(msg.value("plugin_key", std::string())));
                } catch (const std::exception& ex) {
                    reply = {{"type", k_type_error}, {"message", std::string("could not describe the plugin: ") + ex.what()}};
                }
            } else
                reply = {{"type", k_type_error}, {"message", load_error}};
            stamp_request_id(reply, msg);
            if (!finish_request(reply, k_default_timeout_ms, error))
                break;
            continue;
        }
        if (type == k_type_event) {
            // Lifecycle events for a plugin this helper imported (EdgeSlicer imports it first;
            // load_plugin only re-imports after a reset).
            std::string    load_error;
            nlohmann::json reply;
            if (!load_plugin(msg, load_error)) {
                reply = {{"type", k_type_error}, {"message", load_error}};
            } else {
                try {
                    reply = deliver_lifecycle_events(msg);
                } catch (const std::exception& ex) {
                    reply = {{"type", k_type_error}, {"message", std::string("lifecycle events failed: ") + ex.what()}};
                }
            }
            stamp_request_id(reply, msg);
            if (!finish_request(reply, k_default_timeout_ms, error))
                break;
            continue;
        }
        if (type == k_type_ui_event) {
            // UI bridge: events from this plugin's windows. Never imports: a window belongs to the
            // import that opened it, and EdgeSlicer sends these only to that helper.
            nlohmann::json    reply;
            const std::string plugin_key = msg.value("plugin_key", std::string());
            if (!PluginManager::instance().is_plugin_loaded(plugin_key)) {
                reply = {{"type", k_type_error}, {"message", "plugin not loaded in this helper: " + plugin_key}};
            } else {
                try {
                    std::string first_error;
                    const auto  counts = PluginHostUi::deliver_hosted_events(plugin_key, msg.value("events", nlohmann::json::array()),
                                                                             &first_error);
                    reply = {{"type", k_type_ui_event_ok}, {"delivered", counts.first}, {"failed", counts.second}};
                    if (!first_error.empty())
                        reply["first_error"] = first_error.substr(0, 2000);
                } catch (const std::exception& ex) {
                    reply = {{"type", k_type_error}, {"message", std::string("window events failed: ") + ex.what()}};
                }
            }
            handoff.flush();
            stamp_request_id(reply, msg);
            if (!finish_request(reply, k_default_timeout_ms, error))
                break;
            continue;
        }
        if (type == k_type_unload) {
            PluginManager::instance().unload_plugin(msg.value("plugin_key", std::string()));
            nlohmann::json reply = {{"type", k_type_unload_ok}};
            stamp_request_id(reply, msg);
            if (!finish_request(reply, k_default_timeout_ms, error))
                break;
            continue;
        }
        if (type == k_type_execute) {
            const std::string kind       = msg.value("kind", std::string());
            const std::string plugin_key = msg.value("plugin_key", std::string());
            std::string       load_error;
            nlohmann::json    reply;
            if (!load_plugin(msg, load_error)) {
                reply = {{"type", k_type_error}, {"message", load_error}};
            } else if (kind == k_kind_post_process) {
                try {
                    std::string           exec_error;
                    bool                  gcode_file_used = false;
                    const ExecutionResult result          = run_post_process(msg, exec_error, &gcode_file_used);
                    if (!exec_error.empty() && result.status == PluginResult::Success)
                        reply = {{"type", k_type_error}, {"message", exec_error}};
                    else {
                        reply = execution_result_json(result, false, msg);
                        if (gcode_file_used)
                            reply[k_field_gcode_file] = true;
                    }
                } catch (const std::exception& ex) {
                    reply = {{"type", k_type_error}, {"message", ex.what()}};
                }
            } else if (kind == k_kind_layer_geometry) {
                try {
                    std::string           exec_error;
                    nlohmann::json        geometry;
                    const ExecutionResult result = run_layer_geometry(msg, exec_error, geometry);
                    if (!exec_error.empty() && result.status == PluginResult::Success)
                        reply = {{"type", k_type_error}, {"message", exec_error}};
                    else {
                        reply = execution_result_json(result, false, msg);
                        if (geometry.is_object())
                            reply["geometry"] = std::move(geometry);
                    }
                } catch (const std::exception& ex) {
                    reply = {{"type", k_type_error}, {"message", ex.what()}};
                }
            } else {
                const ScriptCompletion completion = run_script(plugin_key, msg.value("capability_name", std::string()));
                if (!completion.error.empty() && !completion.cancelled)
                    reply = {{"type", k_type_error}, {"message", completion.error}};
                else
                    reply = execution_result_json(completion.result, completion.cancelled, msg);
            }
            // What the run sent to the window belongs to it: handed over and answered before the result,
            // as import_files would be (a slicing step is refused there, as it is for import_files).
            handoff.flush();
            stamp_request_id(reply, msg);
            if (!finish_request(reply, k_default_timeout_ms, error))
                break;
            continue;
        }
        nlohmann::json unknown = {{"type", k_type_error}, {"message", "unknown message type: " + type}};
        stamp_request_id(unknown, msg);
        if (!finish_request(unknown, k_default_timeout_ms, error))
            break;
    }

    child_diag("stopping");
    handoff.request_stop();
    PluginManager::instance().shutdown();
    g_handoff = nullptr;
    remove_handoff_program();
    remove_helper_folders();
    g_mux = nullptr;
    mux.stop();
    handoff.join(); // a call in progress has failed by now: the channel is closed
    child_diag("stopped");
    g_channel  = nullptr;
    g_io_mutex = nullptr;
    g_next_id  = nullptr;
    return 0;
}

} // namespace Slic3r::plugin_ipc
