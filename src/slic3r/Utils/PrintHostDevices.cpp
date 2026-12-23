#include "PrintHostDevices.hpp"
#include "libslic3r/AsciiCtype.hpp"

#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Utils.hpp"

#include <boost/algorithm/string/predicate.hpp>
#include <boost/algorithm/string/trim.hpp>
#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <functional>
#include <mutex>

namespace Slic3r {
namespace PrintHostDevices {

using nlohmann::json;
namespace fs = boost::filesystem;

// ---------------------------------------------------------------- the file ----

static std::mutex  s_mutex;
static std::string s_store_path_override;

std::string store_path()
{
    if (!s_store_path_override.empty())
        return s_store_path_override;
    return (fs::path(data_dir()) / "hub" / "print_host_devices.json").string();
}

void set_store_path(const std::string& path) { s_store_path_override = path; }

// Anything unreadable is an empty store: a printer list is never worth refusing to start over.
static json load_store()
{
    try {
        boost::nowide::ifstream in(store_path());
        if (!in.good())
            return json::object();
        json j;
        in >> j;
        return j.is_object() ? j : json::object();
    } catch (...) {
        return json::object();
    }
}

// Through a temporary file, as SnapmakerLan does: another instance reading the list never sees
// half of it.
static void save_store(const json& j)
{
    try {
        boost::system::error_code ec;
        const fs::path            final(store_path());
        if (final.has_parent_path())
            fs::create_directories(final.parent_path(), ec);
        const fs::path temp = final.parent_path() / (final.filename().string() + ".tmp");
        {
            boost::nowide::ofstream out(temp.string(), std::ios::binary | std::ios::trunc);
#ifndef _WIN32
            // API keys and passwords are in here: readable by this user alone, set before any of
            // them is written. The rename below keeps the mode. (On Windows the file sits in the
            // user's own profile folder, whose ACL already keeps other users out.)
            fs::permissions(temp, fs::owner_read | fs::owner_write, ec);
#endif
            out << j.dump(1);
            out.flush();
            if (!out.good()) {
                // A short write (a full disk) must not replace the list that is there.
                out.close();
                fs::remove(temp, ec);
                BOOST_LOG_TRIVIAL(warning) << "[PrintHostDevices] could not write the device list; the saved one is kept";
                return;
            }
        }
        // rename replaces the old file in one step (MoveFileEx with MOVEFILE_REPLACE_EXISTING on Windows,
        // rename(2) elsewhere). The old file used to be removed first: a failed rename then lost the whole
        // list, and another instance reading between the two steps found none and could save an empty one.
        fs::rename(temp, final, ec);
        if (ec) {
            BOOST_LOG_TRIVIAL(warning) << "[PrintHostDevices] could not replace the device list (" << ec.message()
                                       << "); the saved one is kept";
            boost::system::error_code ec2;
            fs::remove(temp, ec2);
        }
    } catch (const std::exception& e) {
        BOOST_LOG_TRIVIAL(warning) << "[PrintHostDevices] could not write the device list: " << e.what();
    }
}

static long long now_s()
{
    return (long long) std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

static std::string str_of(const json& j, const char* key, const std::string& def = std::string())
{
    return j.is_object() && j.contains(key) && j[key].is_string() ? j[key].get<std::string>() : def;
}

static long long num_of(const json& j, const char* key, long long def = 0)
{
    return j.is_object() && j.contains(key) && j[key].is_number_integer() ? j[key].get<long long>() : def;
}

// ---------------------------------------------------------------- the key ----

static std::string trimmed(const std::string& s)
{
    std::string out = s;
    boost::trim(out);
    return out;
}

static std::string lowered(const std::string& s)
{
    std::string out = s;
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return (char) Slic3r::ascii_tolower(c); });
    return out;
}

// A string option of a config that may simply not have it (a bare DynamicPrintConfig, a config
// built from a partial preset): "" rather than a crash.
static std::string cfg_str(const DynamicPrintConfig& config, const char* key)
{
    const ConfigOptionString* opt = config.option<ConfigOptionString>(key);
    return opt ? opt->value : std::string();
}

std::string model_key(const std::string& printer_model, const std::string& preset_name)
{
    const std::string model = trimmed(printer_model);
    if (!model.empty())
        return model;
    // A preset with no printer_model at all (hand-made, or a "Custom Printer") is its own model:
    // grouping every such preset together would put unrelated machines in one list.
    return "preset:" + trimmed(preset_name);
}

std::string model_key_for(const Preset& printer_preset)
{
    return model_key(cfg_str(printer_preset.config, "printer_model"), printer_preset.name);
}

std::string current_model_key(const PresetBundle& bundle)
{
    return model_key_for(bundle.printers.get_edited_preset());
}

std::string normalize_address(const std::string& address)
{
    std::string a = lowered(trimmed(address));
    while (!a.empty() && (a.back() == '/' || a.back() == ' '))
        a.pop_back();
    return a;
}

// ---------------------------------------------------------- device <-> json ----

static Device device_of(const json& j)
{
    Device d;
    d.id            = str_of(j, "id");
    d.alias         = str_of(j, "alias");
    d.address       = str_of(j, "address");
    d.host_type     = str_of(j, "host_type", "octoprint");
    d.auth_type     = str_of(j, "auth_type", "key");
    d.apikey        = str_of(j, "apikey");
    d.user          = str_of(j, "user");
    d.password      = str_of(j, "password");
    d.serial        = str_of(j, "serial");
    d.printer_model = str_of(j, "printer_model");
    d.created       = num_of(j, "created");
    d.last_used     = num_of(j, "last_used");
    return d;
}

static json json_of(const Device& d)
{
    json j;
    j["id"]            = d.id;
    j["alias"]         = d.alias;
    j["address"]       = d.address;
    j["host_type"]     = d.host_type;
    j["auth_type"]     = d.auth_type;
    j["apikey"]        = d.apikey;
    j["user"]          = d.user;
    j["password"]      = d.password;
    j["serial"]        = d.serial;
    j["printer_model"] = d.printer_model;
    j["created"]       = d.created;
    j["last_used"]     = d.last_used;
    return j;
}

// The store is { "version": 1, "models": { "<key>": { devices, current, migrated } } }.
static json& model_node(json& store, const std::string& key)
{
    if (!store.contains("version") || !store["version"].is_number_integer())
        store["version"] = 1;
    if (!store.contains("models") || !store["models"].is_object())
        store["models"] = json::object();
    json& models = store["models"];
    if (!models.contains(key) || !models[key].is_object())
        models[key] = json::object();
    json& node = models[key];
    if (!node.contains("devices") || !node["devices"].is_array())
        node["devices"] = json::array();
    return node;
}

static const json empty_node = json::object();

static const json& model_node_ro(const json& store, const std::string& key)
{
    if (!store.contains("models") || !store["models"].is_object())
        return empty_node;
    const json& models = store["models"];
    auto        it     = models.find(key);
    if (it == models.end() || !it->is_object())
        return empty_node;
    return *it;
}

static std::vector<Device> devices_of(const json& node)
{
    std::vector<Device> out;
    if (!node.contains("devices") || !node["devices"].is_array())
        return out;
    for (const json& e : node["devices"])
        if (e.is_object() && !str_of(e, "address").empty())
            out.push_back(device_of(e));
    return out;
}

// An id nobody else in this model has. Seeded from the model and the address so the same
// migration on two machines produces the same id; a collision walks a counter.
static std::string new_id(const std::string& key, const std::string& address, const std::vector<Device>& taken)
{
    const std::string seed = key + "|" + normalize_address(address);
    for (int n = 0; n < 1000; ++n) {
        const std::size_t h = std::hash<std::string>{}(n == 0 ? seed : seed + "|" + std::to_string(n));
        char              buf[32];
        std::snprintf(buf, sizeof buf, "d%012llx", (unsigned long long) (h & 0xFFFFFFFFFFFFull));
        const std::string id(buf);
        bool              clash = false;
        for (const Device& d : taken)
            if (d.id == id) {
                clash = true;
                break;
            }
        if (!clash)
            return id;
    }
    return "d" + std::to_string(now_s());
}

// ------------------------------------------------------------- the list ----

std::vector<Device> devices(const std::string& key)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return devices_of(model_node_ro(load_store(), key));
}

std::map<std::string, std::vector<Device>> all_devices()
{
    std::lock_guard<std::mutex>                lock(s_mutex);
    std::map<std::string, std::vector<Device>> out;
    const json                                 store = load_store();
    if (!store.contains("models") || !store["models"].is_object())
        return out;
    for (auto it = store["models"].begin(); it != store["models"].end(); ++it) {
        std::vector<Device> list = devices_of(*it);
        if (!list.empty())
            out[it.key()] = std::move(list);
    }
    return out;
}

bool find(const std::string& key, const std::string& id, Device& out)
{
    for (const Device& d : devices(key))
        if (d.id == id) {
            out = d;
            return true;
        }
    return false;
}

bool add(const std::string& key, Device& d, std::string& error)
{
    if (trimmed(d.address).empty()) {
        error = "the address is empty";
        return false;
    }
    std::lock_guard<std::mutex> lock(s_mutex);
    json                        store = load_store();
    json&                       node  = model_node(store, key);
    const std::vector<Device>   list  = devices_of(node);
    for (const Device& e : list)
        if (normalize_address(e.address) == normalize_address(d.address)) {
            error = "that address is already in this printer's list";
            return false;
        }
    d.address = trimmed(d.address);
    if (d.id.empty())
        d.id = new_id(key, d.address, list);
    if (d.created == 0)
        d.created = now_s();
    if (d.host_type.empty())
        d.host_type = "octoprint";
    if (d.auth_type.empty())
        d.auth_type = "key";
    node["devices"].push_back(json_of(d));
    save_store(store);
    return true;
}

bool update(const std::string& key, const Device& d, std::string& error)
{
    if (trimmed(d.address).empty()) {
        error = "the address is empty";
        return false;
    }
    std::lock_guard<std::mutex> lock(s_mutex);
    json                        store = load_store();
    json&                       node  = model_node(store, key);
    for (const json& e : node["devices"])
        if (str_of(e, "id") != d.id && normalize_address(str_of(e, "address")) == normalize_address(d.address)) {
            error = "that address is already in this printer's list";
            return false;
        }
    for (json& e : node["devices"])
        if (str_of(e, "id") == d.id) {
            Device merged  = d;
            merged.address = trimmed(merged.address);
            merged.created = num_of(e, "created", merged.created);
            e              = json_of(merged);
            save_store(store);
            return true;
        }
    error = "no such device";
    return false;
}

bool remove(const std::string& key, const std::string& id)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    json                        store = load_store();
    json&                       node  = model_node(store, key);
    json                        kept  = json::array();
    bool                        found = false;
    for (const json& e : node["devices"]) {
        if (str_of(e, "id") == id) {
            found = true;
            continue;
        }
        kept.push_back(e);
    }
    if (!found)
        return false;
    node["devices"] = kept;
    if (str_of(node, "last_used") == id)
        node["last_used"] = "";
    if (str_of(node, "current") == id)
        node["current"] = "";
    save_store(store);
    return true;
}

std::string last_used_id(const std::string& key)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    // The store is kept in a local: model_node_ro returns a reference *into* it, and binding that
    // to the temporary load_store() returns leaves it dangling as soon as the statement ends.
    const json                  store = load_store();
    const json&                 node  = model_node_ro(store, key);
    const std::string           id    = str_of(node, "last_used");
    // A store written by phase 1 has "current" instead - the device its "Use this device" button
    // had written into the preset. It is the best guess at "the one you last sent to", so it is
    // read once and then quietly replaced the next time a send happens.
    return id.empty() ? str_of(node, "current") : id;
}

void set_last_used(const std::string& key, const std::string& id)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    json                        store = load_store();
    json&                       node  = model_node(store, key);
    node["last_used"]                 = id;
    // phase 1's key, so an older build reading this file does not resurrect a stale choice.
    if (node.contains("current"))
        node["current"] = id;
    for (json& e : node["devices"])
        if (str_of(e, "id") == id)
            e["last_used"] = now_s();
    save_store(store);
}

// ------------------------------------------------ what the printer lists show ----

std::string bare_host(const std::string& address)
{
    std::string a      = normalize_address(address);
    const auto  scheme = a.find("://");
    if (scheme != std::string::npos)
        a = a.substr(scheme + 3);
    const auto slash = a.find('/');
    if (slash != std::string::npos)
        a = a.substr(0, slash);
    const auto at = a.rfind('@');
    if (at != std::string::npos)
        a = a.substr(at + 1);
    if (!a.empty() && a.front() == '[') {
        const auto close = a.find(']');
        return close == std::string::npos ? a : a.substr(1, close - 1);
    }
    const auto colon = a.find(':');
    if (colon != std::string::npos && a.find(':', colon + 1) == std::string::npos)
        a = a.substr(0, colon); // host:port; a bare IPv6 address has more than one colon
    return a;
}

HostListing host_listing(const std::map<std::string, std::vector<Device>>& all,
                         const std::string&                                selected_model_key,
                         const std::string&                                preset_address,
                         const std::string&                                preset_host_type)
{
    HostListing out;
    auto        add_model = [&out](const std::string& key, const std::vector<Device>& list, bool selected) {
        for (const Device& d : list)
            if (!trimmed(d.address).empty())
                out.devices.push_back({ key, d, selected });
    };
    auto selected = selected_model_key.empty() ? all.end() : all.find(selected_model_key);
    if (selected != all.end())
        add_model(selected->first, selected->second, true);
    for (auto it = all.begin(); it != all.end(); ++it)
        if (it != selected)
            add_model(it->first, it->second, false);

    out.host_row = !trimmed(preset_address).empty();
    if (out.host_row && preset_host_type == "elegoolink") {
        const std::string host = bare_host(preset_address);
        for (const ListedDevice& l : out.devices)
            if (l.selected_model && l.device.host_type == "elegoolink" && bare_host(l.device.address) == host) {
                out.host_row = false;
                break;
            }
    }
    return out;
}

// -------------------------------------------- "can this plate go anywhere?" ----

bool has_devices(const std::string& key)
{
    for (const Device& d : devices(key))
        if (!d.address.empty())
            return true;
    return false;
}

bool can_send_for(const DynamicPrintConfig& config, const std::string& preset_name)
{
    if (!trimmed(cfg_str(config, "print_host")).empty())
        return true;
    return has_devices(model_key(cfg_str(config, "printer_model"), preset_name));
}

bool can_send_for(const Preset& printer_preset)
{
    return can_send_for(printer_preset.config, printer_preset.name);
}

// ------------------------------------------------------------- which send ----

bool is_snapmaker_model(const std::string& printer_model)
{
    // The machines whose send goes through SSWCP's connect flow and its web pre-print page. A
    // printer_model string is vendor-qualified in practice ("Snapmaker U1", "Snapmaker Artisan",
    // "Elegoo Centauri Carbon"), which is why the vendor word is enough here even though it is
    // deliberately not part of model_key().
    return boost::icontains(printer_model, "Snapmaker");
}

bool is_snapmaker_u1_model(const std::string& printer_model)
{
    // The same test the rest of the GUI makes (MainFrame.cpp, Plater.cpp, PlateSettingsDialog.cpp):
    // "Snapmaker" and "U1" both in the model name.
    return boost::icontains(printer_model, "Snapmaker") && boost::icontains(printer_model, "U1");
}

SendFlow send_flow_for(const std::string& printer_model, bool connect_flow_active)
{
    // The one decision, in one place, and deliberately wx-free so the Catch2 suite can put every
    // combination of (model, flag) through it.
    //
    // The bug this exists to stop: the branch in Plater::send_gcode_legacy used to read
    //
    //     app_config->get("use_new_connect") == "true" || is_snapmaker_u1
    //
    // and `use_new_connect` is a *global* app-config flag. SSWCP and SMPhysicalPrinterDialog set it
    // to "true" the moment any Snapmaker machine connects, and nothing clears it when the user then
    // selects a different printer preset. So on a PC with a Snapmaker on the LAN, selecting an
    // Elegoo Centauri Carbon and pressing Print handed the plate to WebPreprintDialog - the
    // Snapmaker pre-treat page - instead of uploading it to the Elegoo host. "Upload and Print"
    // looked right only because that page's own Print button happens to start a print; "Upload"
    // landed the user on the pre-treat page with nothing to pre-treat.
    //
    // The flag is now only ever consulted *together with* the selected preset's own model, so a
    // print-host printer takes the print-host path whatever some other machine's connection did.
    if (!is_snapmaker_model(printer_model))
        return SendFlow::PrintHost;
    // A U1 is unchanged from before the fix: it always takes the connect flow, because its toolhead
    // mapping page is the only way to choose the tools for a plate.
    if (is_snapmaker_u1_model(printer_model))
        return SendFlow::SnapmakerConnect;
    // Any other Snapmaker follows the connection: connected -> the pre-print page, otherwise the
    // print_host address it holds like any other host.
    return connect_flow_active ? SendFlow::SnapmakerConnect : SendFlow::PrintHost;
}

// ------------------------------------------------------- the preset bridge ----

PrintHostType host_type_enum(const std::string& key)
{
    const t_config_enum_values& values = ConfigOptionEnum<PrintHostType>::get_enum_values();
    auto                        it     = values.find(key);
    return it == values.end() ? htOctoPrint : (PrintHostType) it->second;
}

std::string host_type_key(PrintHostType type)
{
    for (const auto& kv : ConfigOptionEnum<PrintHostType>::get_enum_values())
        if (kv.second == (int) type)
            return kv.first;
    return "octoprint";
}

bool speaks_moonraker(const std::string& key)
{
    // "octoprint" is what this fork labels "Octo/Klipper" (PrintConfig.cpp:4682) and is the host
    // type a Moonraker box is configured as; the two htMoonRaker* enum members have no key of their
    // own (they are set by the Device tab's connect, not by the preset), so they are named here for
    // completeness only.
    return key == "octoprint" || key == "moonraker" || key == "moonraker_mqtt";
}

Device from_config(const DynamicPrintConfig& config)
{
    Device d;
    d.address       = cfg_str(config, "print_host");
    d.apikey        = cfg_str(config, "printhost_apikey");
    d.user          = cfg_str(config, "printhost_user");
    d.password      = cfg_str(config, "printhost_password");
    d.serial        = cfg_str(config, "flashforge_serial_number");
    d.printer_model = cfg_str(config, "printer_model");
    if (const auto* opt = config.option<ConfigOptionEnum<PrintHostType>>("host_type"))
        d.host_type = host_type_key(opt->value);
    else
        d.host_type = "octoprint";
    if (const auto* opt = config.option<ConfigOptionEnum<AuthorizationType>>("printhost_authorization_type"))
        d.auth_type = opt->value == atUserPassword ? "user" : "key";
    else
        d.auth_type = "key";
    return d;
}

DynamicPrintConfig config_for(const Device& d, const DynamicPrintConfig& preset_config)
{
    DynamicPrintConfig cfg = preset_config;
    apply_to_config(d, cfg);
    return cfg;
}

void apply_to_config(const Device& d, DynamicPrintConfig& config)
{
    // create = true: a config that does not carry the host options yet gets them, so this works on a
    // bare DynamicPrintConfig as well as on a printer preset's.
    config.opt_string("print_host", true)         = d.address;
    config.opt_string("printhost_apikey", true)   = d.apikey;
    config.opt_string("printhost_user", true)     = d.user;
    config.opt_string("printhost_password", true) = d.password;
    // Only the Flashforge HTTP local API reads this; a device without one keeps the preset's.
    if (!d.serial.empty())
        config.opt_string("flashforge_serial_number", true) = d.serial;
    if (auto* opt = config.option<ConfigOptionEnum<PrintHostType>>("host_type", true))
        opt->value = host_type_enum(d.host_type);
    if (auto* opt = config.option<ConfigOptionEnum<AuthorizationType>>("printhost_authorization_type", true))
        opt->value = d.auth_type == "user" ? atUserPassword : atKeyPassword;
}

// --------------------------------------------------------------- migration ----

int migrate_from_presets(const std::vector<PresetHost>& presets)
{
    int created = 0;
    for (const PresetHost& p : presets) {
        const std::string address = trimmed(p.address);
        if (address.empty() || p.model_key.empty())
            continue;
        const std::string norm = normalize_address(address);
        std::lock_guard<std::mutex> lock(s_mutex);
        json                        store = load_store();
        json&                       node  = model_node(store, p.model_key);
        if (!node.contains("migrated") || !node["migrated"].is_array())
            node["migrated"] = json::array();
        // Already imported once: a device somebody deleted afterwards stays deleted.
        bool already = false;
        for (const json& m : node["migrated"])
            if (m.is_string() && m.get<std::string>() == norm) {
                already = true;
                break;
            }
        if (already)
            continue;
        node["migrated"].push_back(norm);
        bool have = false;
        for (const json& e : node["devices"])
            if (normalize_address(str_of(e, "address")) == norm) {
                have = true;
                break;
            }
        if (!have) {
            Device d;
            d.id            = new_id(p.model_key, address, devices_of(node));
            d.alias         = p.preset_name.empty() ? address : p.preset_name;
            d.address       = address;
            d.host_type     = p.host_type.empty() ? "octoprint" : p.host_type;
            d.auth_type     = p.auth_type.empty() ? "key" : p.auth_type;
            d.apikey        = p.apikey;
            d.user          = p.user;
            d.password      = p.password;
            d.serial        = p.serial;
            d.printer_model = p.printer_model;
            d.created       = now_s();
            node["devices"].push_back(json_of(d));
            // Deliberately not marked as the model's device: an import is not a send, and this
            // feature has no "main printer" to be. The send dialog preselects the first row when
            // nothing was ever sent.
            ++created;
        }
        save_store(store);
    }
    return created;
}

int migrate_from_presets(const PresetBundle& bundle)
{
    std::vector<PresetHost> list;
    const PresetCollection& printers = bundle.printers;
    for (auto it = printers.begin(); it != printers.end(); ++it) {
        const Preset& preset = *it;
        if (!preset.is_visible)
            continue;
        const std::string address = cfg_str(preset.config, "print_host");
        if (trimmed(address).empty())
            continue;
        const Device d = from_config(preset.config);
        PresetHost   p;
        p.model_key     = model_key_for(preset);
        p.preset_name   = preset.name;
        p.address       = d.address;
        p.host_type     = d.host_type;
        p.auth_type     = d.auth_type;
        p.apikey        = d.apikey;
        p.user          = d.user;
        p.password      = d.password;
        p.serial        = d.serial;
        p.printer_model = d.printer_model;
        list.push_back(std::move(p));
    }
    // The preset being edited right now may hold an address that was never saved to disk.
    const Preset& edited = printers.get_edited_preset();
    if (!trimmed(cfg_str(edited.config, "print_host")).empty()) {
        const Device d = from_config(edited.config);
        PresetHost   p;
        p.model_key     = model_key_for(edited);
        p.preset_name   = edited.name;
        p.address       = d.address;
        p.host_type     = d.host_type;
        p.auth_type     = d.auth_type;
        p.apikey        = d.apikey;
        p.user          = d.user;
        p.password      = d.password;
        p.serial        = d.serial;
        p.printer_model = d.printer_model;
        list.push_back(std::move(p));
    }
    return migrate_from_presets(list);
}

} // namespace PrintHostDevices
} // namespace Slic3r
