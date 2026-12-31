#include "HomeVendors.hpp"
#include "slic3r/GUI/AgentLaunch.hpp"
#include "libslic3r/AsciiCtype.hpp"

#include "GUI.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "MsgDialog.hpp"

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Utils.hpp"
#include "slic3r/Utils/HomeTabLogic.hpp"
#include "slic3r/Utils/Http.hpp"
#include "slic3r/Utils/LibraryIndex.hpp"

#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstring>
#include <ctime>
#include <map>
#include <random>
#include <sstream>
#include <thread>

#include <wx/choicdlg.h>
#include <wx/clipbrd.h>
#include <wx/dialog.h>
#include <wx/filedlg.h>
#include <wx/sizer.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>
#include <wx/secretstore.h>
#include <wx/stdpaths.h>
#include <wx/textdlg.h>
#include <wx/utils.h>

namespace Slic3r {
namespace GUI {

namespace fs = boost::filesystem;
using json   = nlohmann::json;

static constexpr const char* CONNECTORS_KEY = "home_vendor_connectors";
static constexpr size_t      LIST_LIMIT     = 32u * 1024 * 1024;   // one page of a list
static constexpr size_t      THUMB_LIMIT    = 4u * 1024 * 1024;
static constexpr size_t      FILE_LIMIT     = 1024u * 1024 * 1024; // a downloaded model

// ------------------------------------------------------------------------------ helpers ----

static std::string lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(Slic3r::ascii_tolower(c)); });
    return s;
}

// One HTTP request for the engine, with the slicer's own client (TLS checked for internet hosts).
// None of the app's own headers go along: a vendor gets only what its connector says. Redirects are
// not followed here: Vendors::fetch() follows them and decides, per hop, whether the connector's
// credentials go along (curl would pass custom headers to any host). A request with a sink streams
// its 2xx body there instead of into memory.
static Vendors::Response http_call(const Vendors::Request& req, size_t limit, int timeout_seconds = 0)
{
    Vendors::Response out;
    if (!Vendors::is_allowed_url(req.url)) {
        out.error = "address not allowed";
        return out;
    }
    std::string raw_headers;
    // A POST (the download endpoint of some vendors) goes with an explicitly empty body: Http sends it
    // as CURLOPT_POSTFIELDS of size 0, i.e. Content-Length: 0, not chunked and not waiting for a body.
    auto http = req.method == "POST" ? Http::post(req.url) : Http::get(req.url);
    if (req.method == "POST")
        http.set_post_body(std::string());
    http.clear_headers().follow_redirects(false).timeout_connect(15).timeout_max(timeout_seconds > 0 ? timeout_seconds : limit > LIST_LIMIT ? 1800 : 120).size_limit(limit);
    for (const auto& [k, v] : req.headers)
        http.header(k, v);
    // The last block of headers (after any redirects), names lower-cased.
    auto parse_headers = [](const std::string& raw) {
        std::map<std::string, std::string> headers;
        const size_t       last = raw.rfind("HTTP/");
        std::istringstream lines(last == std::string::npos ? raw : raw.substr(last));
        std::string        line;
        while (std::getline(lines, line)) {
            const size_t colon = line.find(':');
            if (colon == std::string::npos)
                continue;
            std::string value = line.substr(colon + 1);
            while (!value.empty() && (value.back() == '\r' || value.back() == ' '))
                value.pop_back();
            value.erase(0, value.find_first_not_of(' '));
            headers[lower(line.substr(0, colon))] = value;
        }
        return headers;
    };
    bool head_sent = false;
    if (req.sink)
        http.on_body([&req, &out, &raw_headers, &head_sent, &parse_headers](unsigned status, const char* data, size_t size) {
            if (status >= 200 && status < 300) {
                if (!head_sent && req.on_head) // the headers are all in before the first piece of the body
                    req.on_head(int(status), parse_headers(raw_headers));
                head_sent = true;
                return req.sink(data, size);
            }
            if (out.body.size() < 64 * 1024) // an error page: kept for the message
                out.body.append(data, std::min(size, 64 * 1024 - out.body.size()));
            return true;
        });
    http.on_header_callback([&raw_headers](std::string h) { raw_headers = std::move(h); })
        .on_complete([&out](std::string body, unsigned status) {
            out.status = int(status);
            if (!body.empty())
                out.body = std::move(body);
        })
        .on_error([&out](std::string body, std::string error, unsigned status) {
            out.status = int(status);
            if (!body.empty())
                out.body = std::move(body);
            if (status == 0)
                out.error = error;
        })
        .perform_sync();
    out.headers = parse_headers(raw_headers);
    return out;
}

static bool write_atomic(const fs::path& path, const std::string& data)
{
    boost::system::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    const fs::path tmp = path.string() + ".tmp";
    {
        boost::nowide::ofstream f(tmp.string().c_str(), std::ios::binary | std::ios::trunc);
        if (!f)
            return false;
        f.write(data.data(), std::streamsize(data.size()));
        if (!f)
            return false;
    }
    fs::rename(tmp, path, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

static std::string read_file(const fs::path& path, size_t limit)
{
    boost::system::error_code ec;
    const uintmax_t           size = fs::file_size(path, ec);
    if (ec || size == 0 || size > limit)
        return std::string();
    boost::nowide::ifstream f(path.string().c_str(), std::ios::binary);
    std::stringstream       ss;
    ss << f.rdbuf();
    return ss.str();
}

// An image the page may show: PNG, JPEG, GIF or WebP, by its bytes (never SVG).
static std::string image_data_uri(const std::string& bytes)
{
    const char* mime = nullptr;
    if (bytes.size() > 8 && bytes.compare(0, 8, "\x89PNG\r\n\x1a\n", 8) == 0)
        mime = "image/png";
    else if (bytes.size() > 3 && bytes.compare(0, 3, "\xFF\xD8\xFF", 3) == 0)
        mime = "image/jpeg";
    else if (bytes.size() > 6 && (bytes.compare(0, 6, "GIF87a") == 0 || bytes.compare(0, 6, "GIF89a") == 0))
        mime = "image/gif";
    else if (bytes.size() > 12 && bytes.compare(0, 4, "RIFF") == 0 && bytes.compare(8, 4, "WEBP") == 0)
        mime = "image/webp";
    return mime == nullptr ? std::string() : std::string("data:") + mime + ";base64," + HomeTab::base64(bytes);
}

static std::string safe_file_name(std::string name)
{
    for (char& c : name)
        if ((unsigned char) c < 0x20 || std::string("<>:\"/\\|?*").find(c) != std::string::npos)
            c = '_';
    while (!name.empty() && (name.back() == '.' || name.back() == ' '))
        name.pop_back();
    if (name.size() > 120)
        name.resize(120);
    return name.empty() ? std::string("model") : name;
}

static std::string key_of(const std::string& connector, const std::string& item)
{
    return Library::entry_id(connector + "\x1f" + item);
}

// ------------------------------------------------------------------------------ setup ----

HomeVendors::HomeVendors(wxWindow* parent, SendFn send, std::function<void()> library_changed,
                         std::function<void(const std::string&)> open_file)
    : m_parent(parent), m_send(std::move(send)), m_library_changed(std::move(library_changed)), m_open_file(std::move(open_file))
{
    for (Vendors::Spec& s : load_specs()) {
        Connector c;
        c.spec = std::move(s);
        m_connectors.push_back(std::move(c));
    }
}

HomeVendors::~HomeVendors()
{
    *m_alive  = false;
    *m_cancel = true;
}

std::vector<Vendors::Spec> HomeVendors::load_specs() const
{
    std::vector<Vendors::Spec> out;
    json                       list;
    try {
        list = json::parse(wxGetApp().app_config->get(CONNECTORS_KEY));
    } catch (...) {
        return out;
    }
    if (!list.is_array())
        return out;
    std::set<std::string> ids;
    for (const json& j : list) {
        try {
            Vendors::Spec s = Vendors::spec_from_json(j);
            if (!s.id.empty() && ids.insert(s.id).second)
                out.push_back(std::move(s));
        } catch (const std::exception& e) {
            BOOST_LOG_TRIVIAL(warning) << "HomeVendors: a saved connector is not usable: " << e.what();
        }
    }
    return out;
}

void HomeVendors::save_specs()
{
    json list = json::array();
    for (const Connector& c : m_connectors)
        list.push_back(Vendors::spec_to_json(c.spec));
    wxGetApp().app_config->set(CONNECTORS_KEY, list.dump());
}

HomeVendors::Connector* HomeVendors::find(const std::string& id)
{
    for (Connector& c : m_connectors)
        if (c.spec.id == id)
            return &c;
    return nullptr;
}

std::string HomeVendors::cache_dir(const std::string& id) const
{
    return (fs::path(data_dir()) / "vendors" / id).string();
}

void HomeVendors::ensure_cache(Connector& c)
{
    if (c.cache_loaded)
        return;
    c.cache_loaded = true;
    const std::string text = read_file(fs::path(cache_dir(c.spec.id)) / "items.json", 256u * 1024 * 1024);
    if (text.empty())
        return;
    try {
        c.cache = Vendors::cache_from_json(json::parse(text));
    } catch (...) {
        BOOST_LOG_TRIVIAL(warning) << "HomeVendors: the cache of connector " << c.spec.id << " is unreadable, starting over";
    }
}

std::vector<std::string> HomeVendors::vendor_tags() const
{
    std::vector<std::string> out;
    for (const Connector& c : m_connectors)
        if (!c.spec.vendor.empty() && std::find(out.begin(), out.end(), c.spec.vendor) == out.end())
            out.push_back(c.spec.vendor);
    return out;
}

// ------------------------------------------------------------------------------ secrets ----

#if wxUSE_SECRETSTORE
static wxString service_of(const std::string& id, const std::string& key)
{
    return wxString::FromUTF8("EdgeSlicer vendor connector/" + id + "/" + key);
}
#endif

bool HomeVendors::secure_store() const
{
#if wxUSE_SECRETSTORE
    if (m_secure_store < 0) {
        wxString why;
        m_secure_store = wxSecretStore::GetDefault().IsOk(&why) ? 1 : 0;
    }
    return m_secure_store == 1;
#else
    return false;
#endif
}

// A slot's value: the session's, else the credential store's. The store is asked once per slot and
// the answer kept (set_secret() keeps it current), so redrawing the page does not go back to the
// Keychain / Credential Manager / libsecret each time.
const std::string* HomeVendors::secret(const std::string& id, const std::string& key) const
{
    const std::string name = id + "/" + key;
    auto s = m_session_secrets.find(name);
    if (s != m_session_secrets.end())
        return &s->second;
    auto c = m_secret_cache.find(name);
    if (c == m_secret_cache.end()) {
        std::string value;
#if wxUSE_SECRETSTORE
        if (secure_store()) {
            wxString      user;
            wxSecretValue v;
            if (wxSecretStore::GetDefault().Load(service_of(id, key), user, v) && v.GetSize() > 0)
                value.assign(static_cast<const char*>(v.GetData()), v.GetSize());
        }
#endif
        c = m_secret_cache.emplace(name, std::move(value)).first;
    }
    return c->second.empty() ? nullptr : &c->second;
}

bool HomeVendors::has_secret(const std::string& id, const std::string& key) const
{
    return secret(id, key) != nullptr;
}

Vendors::Secrets HomeVendors::secrets_of(const Vendors::Spec& spec) const
{
    Vendors::Secrets out;
    for (const auto& slot : Vendors::secret_slots(spec))
        if (const std::string* v = secret(spec.id, slot.first))
            out[slot.first] = *v;
    return out;
}

void HomeVendors::set_secret(const std::string& id, const std::string& key, const std::string& value)
{
    m_secret_cache.erase(id + "/" + key); // read again from wherever it ends up
#if wxUSE_SECRETSTORE
    if (secure_store()) {
        if (value.empty())
            wxSecretStore::GetDefault().Delete(service_of(id, key));
        else if (wxSecretStore::GetDefault().Save(service_of(id, key), wxString::FromUTF8(key), wxSecretValue(value.size(), value.data()))) {
            m_session_secrets.erase(id + "/" + key);
            m_secret_cache[id + "/" + key] = value;
            return;
        } else
            BOOST_LOG_TRIVIAL(warning) << "HomeVendors: the credential store refused a secret; keeping it for this session only";
    }
#endif
    if (value.empty())
        m_session_secrets.erase(id + "/" + key);
    else
        m_session_secrets[id + "/" + key] = value;
}

void HomeVendors::forget_secrets(const Vendors::Spec& spec)
{
    for (const auto& slot : Vendors::secret_slots(spec))
        set_secret(spec.id, slot.first, std::string());
    // Also any the session holds for slots the spec no longer has.
    for (auto it = m_session_secrets.begin(); it != m_session_secrets.end();)
        it = it->first.rfind(spec.id + "/", 0) == 0 ? m_session_secrets.erase(it) : std::next(it);
    for (auto it = m_secret_cache.begin(); it != m_secret_cache.end();)
        it = it->first.rfind(spec.id + "/", 0) == 0 ? m_secret_cache.erase(it) : std::next(it);
}

void HomeVendors::ask_secret(const std::string& id, const std::string& key)
{
    Connector* c = find(id);
    if (c == nullptr)
        return;
    const auto slots = Vendors::secret_slots(c->spec);
    auto       slot  = std::find_if(slots.begin(), slots.end(), [&key](const auto& s) { return s.first == key; });
    if (slot == slots.end())
        return;
    const wxString title   = wxString::FromUTF8(c->spec.name);
    const wxString message = wxString::Format(_L("%s for %s. Leave it empty to forget it."), _(wxString::FromUTF8(slot->second)), title) + "\n" +
                             (secure_store() ? _L("It is kept in your system's credential store, not in EdgeSlicer's settings.")
                                             : _L("This system has no credential store, so it is kept only until EdgeSlicer closes."));
    wxString value;
    if (key == "auth_user") {
        wxTextEntryDialog dlg(m_parent, message, title);
        if (dlg.ShowModal() != wxID_OK)
            return;
        value = dlg.GetValue();
    } else {
        wxPasswordEntryDialog dlg(m_parent, message, title);
        if (dlg.ShowModal() != wxID_OK)
            return;
        value = dlg.GetValue();
    }
    std::string v = into_u8(value);
    v.erase(0, v.find_first_not_of(" \t\r\n"));
    v.erase(v.find_last_not_of(" \t\r\n") + 1);
    set_secret(id, key, v);
    send_state();
}

// ------------------------------------------------------------------------------ the page ----

void HomeVendors::notice(const std::string& text, bool error)
{
    m_send({{"type", "vendor_notice"}, {"text", text}, {"error", error}});
}

void HomeVendors::send_state()
{
    m_keys.clear();
    json connectors = json::array();
    json items      = json::array();
    const bool secure = secure_store();
    for (Connector& c : m_connectors) {
        ensure_cache(c);
        json slots = json::array();
        for (const auto& [key, label] : Vendors::secret_slots(c.spec))
            slots.push_back({{"key", key}, {"label", _u8L(label)}, {"set", has_secret(c.spec.id, key)}});
        connectors.push_back({{"id", c.spec.id},
                              {"name", c.spec.name},
                              {"vendor", c.spec.vendor},
                              {"spec", Vendors::spec_to_json(c.spec)},
                              {"slots", slots},
                              {"secure", secure},
                              {"syncing", c.syncing},
                              {"synced_at", c.cache.synced_at},
                              {"count", c.cache.items.size()},
                              {"last_error", c.cache.last_error},
                              {"template_warning", Vendors::template_problems(c.spec)}, // a saved connector with a bad placeholder still loads
                              {"full_next", c.cache.needs_full},
                              {"quota", {{"used", c.cache.quota.used}, {"limit", c.cache.quota.limit}, {"resets", c.cache.quota.resets}}},
                              {"downloads_limited", c.spec.downloads_limited}});
        const bool endpoint = !c.spec.download_path.empty();
        for (const Vendors::Item& i : c.cache.items) {
            const std::string key = key_of(c.spec.id, i.id);
            m_keys[key]           = {c.spec.id, i.id};
            json subs             = json::array();
            for (const Vendors::SubItem& s : i.subs)
                subs.push_back({{"id", s.id}, {"name", s.name}, {"variant", s.variant}, {"size", s.size}, {"plates", s.plates},
                                {"print_time_s", s.print_time_s}, {"print_time_text", s.print_time_text}, {"colours", s.colours},
                                {"can_download", endpoint || !s.download.empty()}});
            items.push_back({{"key", key},
                             {"connector", c.spec.id},
                             {"name", i.name},
                             {"designer", i.designer},
                             {"license", i.license},
                             {"description", i.description.substr(0, 600)},
                             {"tags", i.tags},
                             {"updated", i.updated},
                             {"has_thumb", !i.thumbnail.empty()},
                             {"has_page", !i.page_url.empty()},
                             {"can_download", i.subs.empty() && (endpoint || !i.download.empty())},
                             {"subs", subs}});
        }
    }
    m_send({{"type", "vendors"}, {"connectors", connectors}, {"items", items}});
}

const Vendors::Item* HomeVendors::item_of(const std::string& key, Connector** connector)
{
    auto k = m_keys.find(key);
    if (k == m_keys.end())
        return nullptr;
    Connector* c = find(k->second.first);
    if (c == nullptr)
        return nullptr;
    for (const Vendors::Item& i : c->cache.items)
        if (i.id == k->second.second) {
            if (connector)
                *connector = c;
            return &i;
        }
    return nullptr;
}

bool HomeVendors::handle(const json& msg)
{
    const std::string command = msg.value("command", std::string());
    if (command.rfind("vendor_", 0) != 0)
        return false;
    const std::string id  = msg.value("id", std::string());
    const std::string key = msg.value("key", std::string());

    if (command == "vendor_state")
        send_state();
    else if (command == "vendor_sync") {
        if (find(id))
            sync(id, msg.value("full", false));
    } else if (command == "vendor_test") {
        if (find(id))
            test(Vendors::spec_to_json(find(id)->spec));
    } else if (command == "vendor_save") {
        if (msg.contains("spec"))
            save_connector(msg["spec"]);
    } else if (command == "vendor_delete") {
        if (find(id))
            delete_connector(id);
    } else if (command == "vendor_secret") {
        ask_secret(id, msg.value("slot", std::string()));
    } else if (command == "vendor_forget") {
        if (Connector* c = find(id)) {
            forget_secrets(c->spec);
            send_state();
        }
    } else if (command == "vendor_import") {
        const std::string source = msg.value("source", std::string("file"));
        if (source == "link")
            import_from_link(std::string());
        else
            import_spec(source == "paste");
    } else if (command == "vendor_export_spec") {
        if (find(id))
            export_spec(id);
    } else if (command == "vendor_copy_spec") {
        if (find(id))
            copy_spec(id);
    } else if (command == "vendor_csv") {
        long long max = 0; // 0 = all rows in one file
        if (msg.contains("max") && msg["max"].is_number_integer())
            max = std::max<long long>(0, std::min<long long>(msg["max"].get<long long>(), Vendors::CSV_MAX_RECORDS_CAP));
        Vendors::CsvRows rows = Vendors::CsvRows::Model; // one row per model unless the page says "file"
        if (msg.contains("rows") && msg["rows"].is_string())
            Vendors::csv_rows_from_name(msg["rows"].get<std::string>(), rows);
        export_csv(msg.contains("keys") ? msg["keys"] : json::array(), size_t(max), rows);
    } else if (command == "vendor_thumbs") {
        std::vector<std::string> keys;
        if (msg.contains("keys") && msg["keys"].is_array())
            for (const json& v : msg["keys"])
                if (v.is_string() && m_keys.count(v.get<std::string>()) && keys.size() < 200)
                    keys.push_back(v.get<std::string>());
        if (!keys.empty())
            send_thumbnails(keys);
    } else if (command == "vendor_open") {
        if (const Vendors::Item* i = item_of(key))
            if (Vendors::is_allowed_url(i->page_url))
                Slic3r::GUI::launch_default_browser(wxString::FromUTF8(i->page_url));
    } else if (command == "vendor_copy") {
        if (const Vendors::Item* i = item_of(key))
            if (Vendors::is_allowed_url(i->page_url) && wxTheClipboard->Open()) {
                wxTheClipboard->SetData(new wxTextDataObject(wxString::FromUTF8(i->page_url)));
                wxTheClipboard->Close();
                notice(_u8L("Link copied."));
            }
    } else if (command == "vendor_download") {
        if (item_of(key))
            download(key, msg.value("sub", std::string()), msg.value("open", false)); // "open": Download & Open
    } else
        BOOST_LOG_TRIVIAL(warning) << "HomeVendors: unknown command \"" << command << "\"";
    return true;
}

// ------------------------------------------------------------------------------ connectors ----

void HomeVendors::save_connector(const json& spec_json)
{
    bool          settings_changed = false;
    Vendors::Spec spec;
    try {
        spec = Vendors::spec_from_json(spec_json);
    } catch (const std::exception& e) {
        m_send({{"type", "vendor_invalid"}, {"error", e.what()}});
        return;
    }
    // A connector saved earlier with a placeholder the engine does not know still loads (with a warning
    // on its card); saving it again has to fix that.
    if (const std::string problem = Vendors::template_problems(spec); !problem.empty()) {
        m_send({{"type", "vendor_invalid"}, {"error", problem}});
        return;
    }
    Connector* existing = spec.id.empty() ? nullptr : find(spec.id);
    if (existing == nullptr) {
        // A new connector (an id the page made up is not taken).
        std::random_device rd;
        do
            spec.id = Vendors::make_id(spec.name, rd());
        while (find(spec.id));
        Connector c;
        c.spec         = spec;
        c.cache_loaded = true;
        m_connectors.push_back(std::move(c));
    } else {
        // Secrets of slots the spec no longer has are dropped.
        const auto now_slots = Vendors::secret_slots(spec);
        for (const auto& old : Vendors::secret_slots(existing->spec))
            if (std::none_of(now_slots.begin(), now_slots.end(), [&old](const auto& s) { return s.first == old.first; }))
                set_secret(spec.id, old.first, std::string());
        // A different address or list invalidates what was fetched.
        const bool reset = existing->spec.base_url != spec.base_url || existing->spec.list_path != spec.list_path ||
                           existing->spec.items_path != spec.items_path;
        // Items already fetched were read with the old settings; "Fetch Changes" would keep those of
        // models that did not change, so the next one reads everything again.
        const bool full = !reset && Vendors::needs_full_fetch(existing->spec, spec);
        existing->spec = spec;
        if (reset) {
            existing->cache = Vendors::Cache();
            write_atomic(fs::path(cache_dir(spec.id)) / "items.json", Vendors::cache_to_json(existing->cache).dump());
        } else if (full) {
            ensure_cache(*existing);
            existing->cache.needs_full = true;
            write_atomic(fs::path(cache_dir(spec.id)) / "items.json", Vendors::cache_to_json(existing->cache).dump(-1, ' ', false, json::error_handler_t::replace));
            settings_changed = true;
        }
    }
    save_specs();
    m_send({{"type", "vendor_saved"}, {"id", spec.id}});
    send_state();
    if (settings_changed)
        notice(_u8L("Settings changed: the next Fetch Changes reads every model again."));
}

void HomeVendors::delete_connector(const std::string& id)
{
    Connector* c = find(id);
    MessageDialog dlg(m_parent,
                      wxString::Format(_L("Remove the connector \"%s\"? Its saved credentials and the list it fetched are removed too."),
                                       wxString::FromUTF8(c->spec.name)),
                      _L("Vendors"), wxYES_NO | wxNO_DEFAULT | wxICON_WARNING);
    if (dlg.ShowModal() != wxID_YES)
        return;
    forget_secrets(c->spec);
    boost::system::error_code ec;
    fs::remove_all(cache_dir(id), ec);
    m_connectors.erase(std::remove_if(m_connectors.begin(), m_connectors.end(), [&id](const Connector& x) { return x.spec.id == id; }),
                       m_connectors.end());
    save_specs();
    send_state();
}

// The clipboard's text ("" when it holds none).
static std::string clipboard_text()
{
    std::string out;
    if (wxTheClipboard->Open()) {
        if (wxTheClipboard->IsSupported(wxDF_UNICODETEXT)) {
            wxTextDataObject data;
            if (wxTheClipboard->GetData(data))
                out = into_u8(data.GetText());
        }
        wxTheClipboard->Close();
    }
    return out;
}

static std::string host_of_link(const std::string& url)
{
    const size_t s = url.find("://");
    if (s == std::string::npos)
        return std::string();
    const size_t e = url.find_first_of("/?#", s + 3);
    return url.substr(s + 3, e == std::string::npos ? std::string::npos : e - s - 3);
}

namespace {
// A multi-line box for a connector's JSON.
class PasteDialog : public wxDialog
{
public:
    PasteDialog(wxWindow* parent, const wxString& title, const wxString& prompt, const wxString& initial)
        : wxDialog(parent, wxID_ANY, title, wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
    {
        auto* sizer = new wxBoxSizer(wxVERTICAL);
        sizer->Add(new wxStaticText(this, wxID_ANY, prompt), 0, wxALL, FromDIP(10));
        m_text = new wxTextCtrl(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxSize(FromDIP(560), FromDIP(300)),
                                wxTE_MULTILINE | wxTE_DONTWRAP);
        m_text->SetMaxLength(Vendors::IMPORT_MAX_BYTES); // a multi-line box stops at 32 KB otherwise
#ifdef __WXOSX__
        // macOS would turn the JSON's straight quotes (and dashes) into typographic ones as they are pasted.
        m_text->OSXDisableAllSmartSubstitutions();
#endif
        m_text->SetValue(initial);
        sizer->Add(m_text, 1, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(10));
        sizer->Add(CreateStdDialogButtonSizer(wxOK | wxCANCEL), 0, wxALL | wxALIGN_RIGHT, FromDIP(10));
        SetSizerAndFit(sizer);
        wxGetApp().UpdateDlgDarkUI(this);
        CentreOnParent();
        m_text->SetFocus();
    }
    wxString value() const { return m_text->GetValue(); }

private:
    wxTextCtrl* m_text { nullptr };
};
} // namespace

void HomeVendors::import_spec(bool pasted)
{
    std::string text;
    if (pasted) {
        // The clipboard goes in the box when it already is a connector.
        std::string initial = clipboard_text();
        if (!Vendors::import_check(initial).ok)
            initial.clear();
        PasteDialog dlg(m_parent, _L("Import a vendor connector"), _L("Paste the connector's JSON here."), wxString::FromUTF8(initial));
        if (dlg.ShowModal() != wxID_OK)
            return;
        text = into_u8(dlg.value());
    } else {
        wxFileDialog dlg(m_parent, _L("Import a vendor connector"), wxEmptyString, wxEmptyString, "JSON (*.json)|*.json",
                         wxFD_OPEN | wxFD_FILE_MUST_EXIST);
        if (dlg.ShowModal() != wxID_OK)
            return;
        text = read_file(into_path(dlg.GetPath()), Vendors::IMPORT_MAX_BYTES);
        if (text.empty()) {
            notice(_u8L("That file is empty or larger than 256 KB, so it is not a connector."), true);
            return;
        }
    }
    confirm_import(text, std::string());
}

void HomeVendors::import_from_link(const std::string& preset)
{
    if (m_import_busy)
        return;
    std::string initial = preset;
    if (initial.empty()) {
        initial = clipboard_text();
        while (!initial.empty() && Slic3r::is_ascii_space((unsigned char) initial.back()))
            initial.pop_back();
        if (!Vendors::is_importable_link(initial))
            initial.clear();
    }
    wxTextEntryDialog dlg(m_parent, _L("Address (https://) of the connector's JSON file:"), _L("Import a connector from a link"),
                          wxString::FromUTF8(initial));
    dlg.SetMinSize(wxSize(m_parent->FromDIP(520), -1));
    if (dlg.ShowModal() != wxID_OK)
        return;
    std::string url = into_u8(dlg.GetValue());
    url.erase(0, url.find_first_not_of(" \t\r\n"));
    url.erase(url.find_last_not_of(" \t\r\n") + 1);
    std::string why;
    if (!Vendors::is_importable_link(url, &why)) {
        notice(_u8L("That link can't be used:") + " " + _u8L(why), true);
        return;
    }
    m_import_busy = true;
    notice(_u8L("Fetching the connector..."));
    std::weak_ptr<bool> alive = m_alive;
    std::thread([this, alive, url]() {
        // Nothing of ours goes along (no credentials, cookies or app headers); every redirect hop is
        // checked again by fetch_connector_text().
        std::string text, error;
        const bool  ok = Vendors::fetch_connector_text(
            [](const Vendors::Request& q) { return http_call(q, Vendors::IMPORT_MAX_BYTES + 1, 20); }, url, text, error);
        wxGetApp().CallAfter([this, alive, ok, text = std::move(text), error = std::move(error), host = host_of_link(url)]() {
            if (alive.expired())
                return;
            m_import_busy = false;
            if (!ok)
                notice(_u8L("The connector could not be fetched:") + " " + _u8L(error), true);
            else
                confirm_import(text, host);
        });
    }).detach();
}

// Checks the text (a file, pasted or fetched), shows what it is, and saves it once the user agrees:
// as a new connector, or as an update of one they already have (same name, or same vendor on the same
// API address). `origin_host` is the site a link came from ("" for a file or pasted text).
void HomeVendors::confirm_import(const std::string& text, const std::string& origin_host)
{
    const Vendors::ImportResult r = Vendors::import_check(text);
    if (r.credentials) {
        MessageDialog dlg(m_parent,
                          _L("This connector contains a credential (a key, token, password or secret value), so it was not imported.\n\n"
                             "Credentials are never part of a connector. Remove it from the JSON, import the connector, then set the "
                             "credentials with Credentials > Set."),
                          _L("Vendors"), wxOK | wxICON_WARNING);
        dlg.ShowModal();
        return;
    }
    if (!r.ok) {
        notice(_u8L("That is not a connector this version can use:") + " " + _u8L(r.error), true);
        return;
    }
    wxString message = wxString::Format(_L("Import the connector \"%s\" for %s?"), wxString::FromUTF8(r.spec.name),
                                        wxString::FromUTF8(r.spec.base_url));
    message += "\n\n" + _L("Vendor:") + " " + wxString::FromUTF8(r.spec.vendor.empty() ? r.spec.name : r.spec.vendor) + "\n" +
               _L("API address:") + " " + wxString::FromUTF8(r.spec.base_url);
    if (!origin_host.empty())
        message += "\n" + _L("Fetched from:") + " " + wxString::FromUTF8(origin_host);

    std::vector<Vendors::Spec> existing;
    for (const Connector& c : m_connectors)
        existing.push_back(c.spec);
    const std::vector<size_t> matches = Vendors::find_matching(existing, r.spec);

    auto changes_address = [](const Vendors::UpdatePlan& p) {
        return wxString::Format(_L("This update changes the API address from %s to %s; your saved credentials would be sent to %s."),
                                wxString::FromUTF8(p.old_origin), wxString::FromUTF8(p.new_origin), wxString::FromUTF8(p.new_origin));
    };
    const wxString trust = _L("EdgeSlicer will send the credentials you set for it to that address. Only import connectors from people you trust.");

    std::string update_id; // the connector to update; empty = add a new one
    if (matches.empty()) {
        message += "\n\n" + trust;
        MessageDialog dlg(m_parent, message, _L("Import a vendor connector"), wxYES_NO | wxICON_QUESTION);
        dlg.SetButtonLabel(wxID_YES, _L("Import"), true);
        dlg.SetButtonLabel(wxID_NO, _L("Cancel"));
        if (dlg.ShowModal() != wxID_YES)
            return;
    } else if (matches.size() == 1) {
        const Vendors::Spec&      old  = existing[matches[0]];
        const Vendors::UpdatePlan plan = Vendors::plan_update(old, r.spec);
        message += "\n\n" + wxString::Format(_L("You already have the connector \"%s\" (%s)."), wxString::FromUTF8(old.name),
                                             wxString::FromUTF8(old.base_url));
        if (plan.origin_changed)
            message += "\n" + changes_address(plan) + " " + _L("Adding it as a new connector leaves the old one as it is.");
        else
            message += "\n" + _L("Updating keeps its saved credentials and replaces all its other settings with the imported ones.");
        message += "\n\n" + trust;
        MessageDialog dlg(m_parent, message, _L("Import a vendor connector"), wxYES_NO | wxCANCEL | wxICON_QUESTION);
        // The safe choice has the focus: an update that sends the credentials elsewhere is never the default.
        dlg.SetButtonLabel(wxID_YES, wxString::Format(_L("Update \"%s\""), wxString::FromUTF8(old.name)), !plan.origin_changed);
        dlg.SetButtonLabel(wxID_NO, _L("Add as a new connector"), plan.origin_changed);
        dlg.SetButtonLabel(wxID_CANCEL, _L("Cancel"));
        const int answer = dlg.ShowModal();
        if (answer == wxID_YES)
            update_id = old.id;
        else if (answer != wxID_NO)
            return;
    } else {
        // Several connectors match: the user picks which one to update, or adds a new one.
        message += "\n\n" + _L("You already have more than one connector like this. Choose what to do:");
        wxArrayString choices;
        int           preselect = -1;
        for (size_t k = 0; k < matches.size(); ++k) {
            const Vendors::Spec&      old  = existing[matches[k]];
            const Vendors::UpdatePlan plan = Vendors::plan_update(old, r.spec);
            wxString                  label = wxString::Format(_L("Update \"%s\" (%s)"), wxString::FromUTF8(old.name), wxString::FromUTF8(old.base_url));
            if (plan.origin_changed)
                label += " - " + _L("changes the API address");
            else if (preselect < 0)
                preselect = int(k);
            choices.Add(label);
        }
        choices.Add(_L("Add as a new connector"));
        if (preselect < 0)
            preselect = int(matches.size()); // every update would move the credentials: add a new one by default
        wxSingleChoiceDialog dlg(m_parent, message, _L("Import a vendor connector"), choices);
        dlg.SetSelection(preselect);
        if (dlg.ShowModal() != wxID_OK)
            return;
        const size_t pick = size_t(dlg.GetSelection());
        if (pick < matches.size()) {
            const Vendors::Spec&      old  = existing[matches[pick]];
            const Vendors::UpdatePlan plan = Vendors::plan_update(old, r.spec);
            if (plan.origin_changed) {
                MessageDialog sure(m_parent, changes_address(plan) + "\n\n" + _L("Update it anyway?"), _L("Import a vendor connector"),
                                   wxYES_NO | wxICON_WARNING);
                sure.SetButtonLabel(wxID_YES, _L("Update"));
                sure.SetButtonLabel(wxID_NO, _L("Cancel"), true);
                if (sure.ShowModal() != wxID_YES)
                    return;
            }
            update_id = old.id;
        }
    }

    if (update_id.empty()) {
        save_connector(r.json); // a new connector: the JSON has no id and no credential
        notice(_u8L("Connector imported. Set its credentials, then Fetch Changes."));
    } else
        update_connector(update_id, r.json);
}

// Replaces the connector `id` with the imported spec. Only its id and its stored secrets carry over
// (the slots the new spec still has); everything else, the settings and the fetched list when it no
// longer fits, comes from the import.
void HomeVendors::update_connector(const std::string& id, const json& imported)
{
    Connector* c = find(id);
    if (c == nullptr)
        return;
    Vendors::Spec spec;
    try {
        spec = Vendors::spec_from_json(imported);
    } catch (const std::exception& e) {
        notice(e.what(), true);
        return;
    }
    spec.id = id;
    const Vendors::UpdatePlan plan = Vendors::plan_update(c->spec, spec);
    for (const std::string& slot : plan.drop_slots)
        set_secret(id, slot, std::string());
    c->spec = spec;
    if (plan.reset_cache) {
        c->cache        = Vendors::Cache();
        c->cache_loaded = true;
        m_thumbs_asked.clear();
        write_atomic(fs::path(cache_dir(id)) / "items.json", Vendors::cache_to_json(c->cache).dump());
    } else if (plan.needs_full) {
        ensure_cache(*c);
        c->cache.needs_full = true;
        write_atomic(fs::path(cache_dir(id)) / "items.json", Vendors::cache_to_json(c->cache).dump(-1, ' ', false, json::error_handler_t::replace));
    }
    save_specs();
    send_state();
    BOOST_LOG_TRIVIAL(info) << "HomeVendors: connector " << id << " updated by an import; kept " << plan.keep_slots.size()
                            << " secret(s), forgot " << plan.drop_slots.size() << (plan.reset_cache ? ", cleared its list" : "");
    notice(plan.reset_cache ? _u8L("Connector updated. Fetch Changes to fetch with the updated connector.") :
           plan.needs_full  ? _u8L("Connector updated. Settings changed: the next Fetch Changes reads every model again.") :
                              _u8L("Connector updated. Its saved credentials and fetched list are kept."));
}

void HomeVendors::export_spec(const std::string& id)
{
    Connector* c = find(id);
    wxFileDialog dlg(m_parent, _L("Export the connector (without credentials)"), wxEmptyString,
                     wxString::FromUTF8(safe_file_name(c->spec.name) + ".json"), "JSON (*.json)|*.json", wxFD_SAVE | wxFD_OVERWRITE_PROMPT);
    if (dlg.ShowModal() != wxID_OK)
        return;
    json j = Vendors::spec_to_json(c->spec);
    j.erase("id");
    if (!write_atomic(into_path(dlg.GetPath()), j.dump(2)))
        notice(_u8L("The file could not be written."), true);
}

void HomeVendors::copy_spec(const std::string& id)
{
    Connector* c = find(id);
    json       j = Vendors::spec_to_json(c->spec);
    j.erase("id");
    if (wxTheClipboard->Open()) {
        wxTheClipboard->SetData(new wxTextDataObject(wxString::FromUTF8(j.dump(2))));
        wxTheClipboard->Close();
        notice(_u8L("Connector JSON copied (without credentials)."));
    } else
        notice(_u8L("The clipboard could not be opened."), true);
}

void HomeVendors::export_csv(const json& keys, size_t max_rows, Vendors::CsvRows rows_mode)
{
    // What the page shows, in its order; grouped per connector for the CSV.
    std::vector<Vendors::CsvGroup> groups;
    std::vector<Connector*>        owners;
    if (keys.is_array())
        for (const json& k : keys) {
            Connector*           c = nullptr;
            const Vendors::Item* i = k.is_string() ? item_of(k.get<std::string>(), &c) : nullptr;
            if (i == nullptr)
                continue;
            if (groups.empty() || owners.back() != c) {
                groups.push_back({c->spec.name, c->spec.vendor, {}});
                owners.push_back(c);
            }
            groups.back().items.push_back(*i);
        }
    if (groups.empty()) {
        notice(_u8L("There is nothing to export."), true);
        return;
    }
    // The files first, so the number of them is known before the file dialog.
    const std::vector<std::string> files = Vendors::to_csv_parts(groups, max_rows, rows_mode);
    const bool                     split = files.size() > 1;
    // One file: the dialog asks before replacing. Several: it would only see the name without a
    // number, so the dialog does not ask and every numbered name is checked below.
    wxFileDialog dlg(m_parent, split ? _L("Export the list as numbered CSV files") : _L("Export the list as CSV"), wxEmptyString,
                     "vendor-models.csv", "CSV (*.csv)|*.csv", split ? wxFD_SAVE : (wxFD_SAVE | wxFD_OVERWRITE_PROMPT));
    if (dlg.ShowModal() != wxID_OK)
        return;
    const std::string chosen = into_u8(dlg.GetPath());
    std::vector<fs::path> targets;
    for (size_t n = 0; n < files.size(); ++n)
        targets.push_back(into_path(wxString::FromUTF8(Vendors::csv_part_path(chosen, n + 1, files.size()))));
    if (split) {
        std::vector<std::string> existing;
        for (const fs::path& t : targets) {
            boost::system::error_code ec;
            if (fs::exists(t, ec))
                existing.push_back(t.filename().string());
        }
        if (!existing.empty()) {
            std::string list;
            for (size_t n = 0; n < existing.size() && n < 5; ++n)
                list += "\n" + existing[n];
            if (existing.size() > 5)
                list += "\n...";
            MessageDialog sure(m_parent,
                               wxString::Format(_L("%d of the %d files already exist and will be replaced:"), int(existing.size()),
                                                int(files.size())) + wxString::FromUTF8(list),
                               _L("Vendors"), wxYES_NO | wxNO_DEFAULT | wxICON_WARNING);
            if (sure.ShowModal() != wxID_YES)
                return;
        }
    }
    size_t written = 0;
    for (size_t n = 0; n < files.size(); ++n) {
        if (!write_atomic(targets[n], files[n])) {
            notice(split ? into_u8(wxString::Format(_L("Could not write %s (%d of %d files were written)."),
                                                    wxString::FromUTF8(targets[n].filename().string()), int(written), int(files.size())))
                         : _u8L("The file could not be written."),
                   true);
            return;
        }
        ++written;
    }
    const int rows = int(Vendors::csv_row_count(groups, rows_mode));
    if (split) {
        const wxString folder = wxString::FromUTF8(targets[0].parent_path().string());
        notice(into_u8(rows_mode == Vendors::CsvRows::Model
                           ? wxString::Format(_L("Exported %d models to %d files in %s."), rows, int(files.size()), folder)
                           : wxString::Format(_L("Exported %d file rows to %d files in %s."), rows, int(files.size()), folder)));
    }
    else
        notice(_u8L("List exported."));
}

// ------------------------------------------------------------------------------ network ----

void HomeVendors::sync(const std::string& id, bool full, bool quiet)
{
    Connector* c = find(id);
    if (c->syncing)
        return;
    ensure_cache(*c);
    c->syncing = true;
    send_state();
    const Vendors::Spec    spec    = c->spec;
    const Vendors::Secrets secrets = secrets_of(spec);
    const Vendors::Cache   cache   = c->cache;
    const std::string      dir     = cache_dir(id);
    std::weak_ptr<bool>    alive   = m_alive;
    auto                   cancel  = m_cancel;
    std::thread([this, alive, cancel, spec, secrets, cache, dir, full, quiet]() {
        Vendors::SyncOptions options;
        options.full = full;
        Vendors::SyncResult r = Vendors::sync(spec, secrets, cache, [](const Vendors::Request& q) { return http_call(q, LIST_LIMIT); },
                                              *cancel, int64_t(std::time(nullptr)), options);
        if (*cancel)
            return;
        if (r.ok || !r.cache.items.empty() || !r.error.empty())
            write_atomic(fs::path(dir) / "items.json", Vendors::cache_to_json(r.cache).dump(-1, ' ', false, json::error_handler_t::replace));
        BOOST_LOG_TRIVIAL(info) << "HomeVendors: synced " << spec.id << ": " << r.cache.items.size() << " items, " << r.requests
                                << " requests" << (r.error.empty() ? std::string() : ", stopped: " + r.error);
        wxGetApp().CallAfter([this, alive, quiet, id = spec.id, r = std::move(r)]() mutable {
            if (alive.expired())
                return;
            Connector* c = find(id);
            if (c == nullptr)
                return; // removed meanwhile
            c->syncing = false;
            c->cache   = std::move(r.cache);
            m_thumbs_asked.clear();
            send_state();
            if (!r.error.empty() && !quiet) // a sync the user did not start only logs (above)
                notice(c->spec.name + ": " + _u8L(r.error), !r.partial);
        });
    }).detach();
}

void HomeVendors::test(const json& spec_json)
{
    Vendors::Spec spec;
    try {
        spec = Vendors::spec_from_json(spec_json);
    } catch (const std::exception& e) {
        notice(e.what(), true);
        return;
    }
    const Vendors::Secrets secrets = secrets_of(spec);
    std::weak_ptr<bool>    alive   = m_alive;
    notice(_u8L("Testing the connection..."));
    std::thread([this, alive, spec, secrets]() {
        const Vendors::TestResult t = Vendors::test_connection(spec, secrets, [](const Vendors::Request& q) { return http_call(q, LIST_LIMIT); });
        wxGetApp().CallAfter([this, alive, t, name = spec.name]() {
            if (alive.expired())
                return;
            if (!t.ok)
                notice(name + ": " + _u8L(t.error), true);
            else {
                std::string text = name + ": " + _u8L("connected.") + " " + std::to_string(t.items) + " " + _u8L("models on the first page");
                if (t.total >= 0)
                    text += ", " + std::to_string(t.total) + " " + _u8L("in all");
                if (!t.quota.limit.empty())
                    text += ". " + _u8L("API calls used:") + " " + t.quota.used + " / " + t.quota.limit;
                notice(text + ".");
            }
        });
    }).detach();
}

void HomeVendors::send_thumbnails(const std::vector<std::string>& keys)
{
    struct Job
    {
        std::string      key, url, dir;
        Vendors::Spec    spec;
        Vendors::Secrets secrets;
    };
    std::vector<Job> jobs;
    for (const std::string& key : keys) {
        if (!m_thumbs_asked.insert(key).second)
            continue;
        Connector*           c = nullptr;
        const Vendors::Item* i = item_of(key, &c);
        if (i == nullptr || i->thumbnail.empty())
            continue;
        Job job;
        job.key = key;
        job.url = i->thumbnail;
        job.dir = cache_dir(c->spec.id);
        job.spec    = c->spec;
        job.secrets = secrets_of(c->spec);
        jobs.push_back(std::move(job));
    }
    if (jobs.empty())
        return;
    std::weak_ptr<bool> alive  = m_alive;
    auto                cancel = m_cancel;
    std::thread([this, alive, cancel, jobs = std::move(jobs)]() {
        const Vendors::HttpFn thumb_http = [](const Vendors::Request& q) { return http_call(q, THUMB_LIMIT); };
        json images = json::object();
        auto flush  = [this, &alive, &images]() { // explicit: MSVC rejects [&] here
            if (images.empty())
                return;
            wxGetApp().CallAfter([this, alive, images]() {
                if (!alive.expired())
                    m_send({{"type", "vendor_thumbs"}, {"images", images}});
            });
            images = json::object();
        };
        // What did not come, by connector: gone for good (a stale URL) or worth asking again later.
        std::map<std::string, int> gone;
        std::map<std::string, int> failed_by_status; // "<connector> <status>" -> count, for the log
        std::vector<std::string>   retry_later;
        for (const Job& job : jobs) {
            if (*cancel)
                return;
            const fs::path file = fs::path(job.dir) / "thumbs" / Library::entry_id(job.url);
            std::string    bytes = read_file(file, THUMB_LIMIT);
            if (bytes.empty()) {
                // Credentials only to the API's own site; a CDN gets a bare request, redirects included.
                Vendors::Response r = Vendors::fetch(job.spec, job.secrets, thumb_http, job.url, true);
                // (Not when the address or a redirect was refused: that answer would not change.)
                const bool refused = r.error.find("allowed") != std::string::npos || r.error.find("redirects") != std::string::npos;
                if (Vendors::thumbnail_retry(r.status) && !refused && !*cancel) {
                    std::this_thread::sleep_for(std::chrono::seconds(2)); // a dropped connection or a busy server: once more
                    r = Vendors::fetch(job.spec, job.secrets, thumb_http, job.url, true);
                }
                if (r.status >= 200 && r.status < 300 && !image_data_uri(r.body).empty()) {
                    bytes = r.body;
                    write_atomic(file, bytes);
                } else {
                    ++failed_by_status[job.spec.id + " " + std::to_string(r.status)];
                    if (Vendors::thumbnail_gone(r.status))
                        ++gone[job.spec.id];
                    else
                        retry_later.push_back(job.key);
                }
            }
            const std::string uri = image_data_uri(bytes);
            if (!uri.empty())
                images[job.key] = uri;
            if (images.size() >= 12)
                flush(); // show them as they come
        }
        flush();
        if (failed_by_status.empty())
            return;
        // Counts and statuses only: a thumbnail URL may carry a token.
        for (const auto& [what, n] : failed_by_status)
            BOOST_LOG_TRIVIAL(warning) << "HomeVendors: thumbnails not shown (connector, HTTP status): " << what << " x" << n;
        wxGetApp().CallAfter([this, alive, gone, retry_later]() {
            if (alive.expired())
                return;
            // Not a stale URL: the page may ask for these again (the next time their cards are drawn).
            for (const std::string& key : retry_later)
                m_thumbs_asked.erase(key);
            // Stale URLs: an incremental sync never reads an unchanged model again, so read the list in
            // full once (at most once per session, and once per GONE_THUMBS_REFRESH_GAP across sessions).
            // That sync clears m_thumbs_asked and the page asks again with the new URLs.
            for (const auto& [id, n] : gone) {
                Connector* c = find(id);
                if (c == nullptr || c->syncing || m_gone_refreshed.count(id) ||
                    !Vendors::refresh_for_gone_thumbnails(c->cache, int64_t(std::time(nullptr))))
                    continue;
                m_gone_refreshed.insert(id);
                BOOST_LOG_TRIVIAL(info) << "HomeVendors: " << id << ": " << n
                                        << " thumbnail address(es) are gone; reading the list in full for new ones";
                sync(id, true, true);
            }
        });
    }).detach();
}

void HomeVendors::download(const std::string& key, const std::string& sub_id, bool open_after)
{
    Connector*           c = nullptr;
    const Vendors::Item* i = item_of(key, &c);
    const Vendors::SubItem* sub = nullptr;
    if (!sub_id.empty()) {
        for (const Vendors::SubItem& s : i->subs)
            if (s.id == sub_id)
                sub = &s;
        if (sub == nullptr)
            return;
    }
    bool              direct = false;
    const std::string url    = Vendors::download_url(c->spec, *i, sub, direct);
    if (url.empty()) {
        notice(_u8L("This connector has no way to download files."), true);
        return;
    }
    const std::string label = i->name + (sub != nullptr && !sub->name.empty() ? " - " + sub->name : std::string());
    if (c->spec.downloads_limited) {
        MessageDialog dlg(m_parent,
                          wxString::Format(_L("%s counts downloads against a limit. Download \"%s\"?"), wxString::FromUTF8(c->spec.name),
                                           wxString::FromUTF8(label)),
                          _L("Vendors"), wxYES_NO | wxYES_DEFAULT | wxICON_QUESTION);
        if (dlg.ShowModal() != wxID_YES)
            return;
    }
    // Into the first Library folder by default, so it shows up there; else the system's Downloads.
    // (Not checked for being reachable: that could block on an offline network drive, and the file
    // dialog copes with a folder that is not there.)
    wxString dir = wxStandardPaths::Get().GetUserDir(wxStandardPaths::Dir_Downloads);
    const std::vector<Library::Folder> folders = Library::folders_from_json(wxGetApp().app_config->get("home_library_folders"));
    if (!folders.empty())
        dir = wxString::FromUTF8(folders.front().path);
    // The extension the address gives, when it is a direct link to the file; else the label's own, else .3mf.
    std::string url_ext;
    if (direct)
        url_ext = Vendors::model_extension(url.substr(0, url.find_first_of("?#")));
    const std::string file_name = Vendors::download_file_name(label, url_ext, safe_file_name);
    const std::string ext       = Vendors::model_extension(file_name);
    wxFileDialog dlg(m_parent, _L("Save the model"), dir, wxString::FromUTF8(file_name), "*" + wxString::FromUTF8(ext),
                     wxFD_SAVE | wxFD_OVERWRITE_PROMPT);
    if (dlg.ShowModal() != wxID_OK)
        return;
    const fs::path target = into_path(dlg.GetPath());
    // Where Download & Open opens the file from once it is saved (nothing opens if it is not).
    const std::string open_path = open_after ? into_u8(dlg.GetPath()) : std::string();
    notice(_u8L("Downloading") + " " + label + "...");

    std::weak_ptr<bool> alive = m_alive;
    auto                cancel = m_cancel;
    std::thread([this, alive, cancel, spec = c->spec, secrets = secrets_of(c->spec), url, direct, target, label, open_path, file_name]() {
        const Vendors::HttpFn file_http = [](const Vendors::Request& q) { return http_call(q, FILE_LIMIT); };
        std::string error;
        std::string file_url = url;
        // Straight to disk as it arrives (a model can be hundreds of MB), then into place.
        const fs::path part = target.string() + ".part";
        bool           wrote = false, write_failed = false, answer_is_file = false;
        std::string    disposition_name;
        boost::nowide::ofstream f;
        auto write = [&](const char* data, size_t size) {
            if (*cancel)
                return false;
            f.write(data, std::streamsize(size));
            wrote = true;
            return bool(f) || !(write_failed = true);
        };
        Vendors::Response r;
        if (!direct) {
            // The endpoint answers with a short-lived link to the file (JSON), or with the file itself.
            // Its answer is not size-capped like a list page: when it is the file it streams to disk.
            const Vendors::EndpointResult e = Vendors::call_download_endpoint(
                spec, secrets, file_http, url,
                [&](const std::string& name) {
                    disposition_name = name;
                    f.open(part.string().c_str(), std::ios::binary | std::ios::trunc);
                    if (!f)
                        write_failed = true;
                    return bool(f);
                },
                write);
            if (e.kind == Vendors::EndpointResult::Kind::Failed)
                error = e.error;
            else if (e.kind == Vendors::EndpointResult::Kind::Link)
                file_url = e.link;
            else {
                answer_is_file = true;
                r.status       = e.status;
                r.error        = e.error;
            }
        }
        bool saved = false;
        fs::path final_target = target;
        std::string final_open = open_path;
        if (error.empty() && !*cancel) {
            if (!answer_is_file) {
                f.open(part.string().c_str(), std::ios::binary | std::ios::trunc);
                if (!f)
                    write_failed = true;
                else
                    r = Vendors::fetch(spec, secrets, file_http, file_url, true, write);
            }
            f.close();
            boost::system::error_code ec;
            if (!write_failed && r.status >= 200 && r.status < 300 && wrote) {
                // The file's own name (Content-Disposition) replaces the suggested one only when the user
                // kept the suggestion, the name is plain ASCII with a model extension, and nothing is there yet.
                if (answer_is_file && !disposition_name.empty() && target.filename().string() == file_name) {
                    const std::string own = safe_file_name(disposition_name);
                    const fs::path    candidate = target.parent_path() / own;
                    if (!own.empty() && !Vendors::model_extension(own).empty() &&
                        std::all_of(own.begin(), own.end(), [](unsigned char ch) { return ch < 0x80; }) && !fs::exists(candidate, ec)) {
                        final_target = candidate;
                        if (!open_path.empty())
                            final_open = open_path.substr(0, open_path.find_last_of("/\\") + 1) + own;
                    }
                    ec.clear();
                }
                fs::rename(part, final_target, ec);
                saved = !ec;
                write_failed = !!ec;
            }
            if (!saved) {
                fs::remove(part, ec);
                error = write_failed ? _u8L("The file could not be written.")
                        : r.status == 0 ? _u8L("The download failed:") + " " + r.error.substr(0, 200)
                        : r.status >= 300 ? _u8L("The download failed with HTTP") + " " + std::to_string(r.status)
                                          : _u8L("The download was empty.");
            }
        }
        wxGetApp().CallAfter([this, alive, saved, error, target = final_target, label, open_path = final_open]() {
            if (alive.expired())
                return;
            if (saved) {
                notice(_u8L("Saved") + " " + label + " " + _u8L("to") + " " + target.parent_path().string());
                if (m_library_changed)
                    m_library_changed();
                if (!open_path.empty() && m_open_file) {
                    if (HomeTab::download_open_kind(open_path) == HomeTab::DownloadOpen::None)
                        notice(label + ": " + _u8L("EdgeSlicer cannot open this kind of file, so it was only saved."), true);
                    else
                        m_open_file(open_path);
                }
            } else
                notice(label + ": " + error, true);
        });
    }).detach();
}

} // namespace GUI
} // namespace Slic3r
