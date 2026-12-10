#include "MultiAceSend.hpp"
#include "libslic3r/AsciiCtype.hpp"

#include <algorithm>
#include <cctype>

#include <boost/algorithm/string.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/log/trivial.hpp>
#include <nlohmann/json.hpp>

#include "Http.hpp"
#include "libslic3r/UploadName.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/SnapmakerLan.hpp"

namespace Slic3r {
namespace MultiAce {

namespace {

const char* const INBOX_PATH = "/multiace/api/preflight/inbox";
const char* const PAGE_PATH  = "/multiace/";
const size_t      DETAIL_MAX = 300;

std::string lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(Slic3r::ascii_tolower(c)); });
    return s;
}

// One line, trimmed, capped.
std::string one_line(std::string s)
{
    for (char& c : s)
        if (c == '\r' || c == '\n' || c == '\t')
            c = ' ';
    boost::trim(s);
    std::string out;
    for (char c : s)
        if (!(c == ' ' && !out.empty() && out.back() == ' '))
            out += c;
    if (out.size() > DETAIL_MAX) {
        size_t cut = DETAIL_MAX;
        // Never split a UTF-8 sequence.
        while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80)
            --cut;
        out = out.substr(0, cut) + "...";
    }
    return out;
}

bool looks_like_html(const std::string& body)
{
    const size_t first = body.find_first_not_of(" \t\r\n");
    return first != std::string::npos && body[first] == '<';
}

} // namespace

// ---- addresses ----

std::string origin_of(const std::string& address_in)
{
    std::string address = address_in;
    boost::trim(address);
    if (address.empty())
        return {};
    std::string scheme = "http";
    const size_t sep    = address.find("://");
    if (sep != std::string::npos) {
        scheme = lower(address.substr(0, sep));
        if (scheme != "http" && scheme != "https")
            return {};
        address = address.substr(sep + 3);
    }
    // The authority only: no path, query or fragment, and no user:password@ (none is ever sent).
    const size_t end = address.find_first_of("/?#");
    if (end != std::string::npos)
        address = address.substr(0, end);
    const size_t at = address.rfind('@');
    if (at != std::string::npos)
        address = address.substr(at + 1);
    if (address.empty() || address.find_first_of(" \t\\\"<>") != std::string::npos)
        return {};
    // A bare IPv6 literal gets its brackets; one with brackets keeps them (and its port).
    if (address.front() != '[' && std::count(address.begin(), address.end(), ':') > 1)
        address = "[" + address + "]";
    // Something must be left of a port.
    if (address.front() == ':')
        return {};
    return scheme + "://" + address;
}

std::string inbox_url(const std::string& origin) { return origin + INBOX_PATH; }
std::string preflight_page_url(const std::string& origin) { return origin + PAGE_PATH; }

namespace {

// An address the person typed, as the address box shows it: "192.168.1.50", "127.0.0.1:8765", "https://u1.local". A web
// port of their own is kept (a test server, a proxy); Moonraker's 7125 is not, as multiACE is never served there.
std::string typed_address(const std::string& typed, const std::string& host)
{
    std::string origin = origin_of(typed);
    if (origin.empty())
        return host;
    if (boost::istarts_with(origin, "http://"))
        origin = origin.substr(7);
    const size_t colon = origin.rfind(':');
    const size_t close = origin.rfind(']');
    if (colon == std::string::npos || (close != std::string::npos && colon < close))
        return origin; // no port
    const std::string port = origin.substr(colon + 1);
    if (port == "7125" && origin.find("://") == std::string::npos)
        return host;
    return origin;
}

} // namespace

std::vector<std::string> address_candidates(const std::vector<std::string>& sources, size_t typed)
{
    std::vector<std::string> out;
    for (size_t i = 0; i < sources.size(); ++i) {
        const std::string& s    = sources[i];
        const std::string  host = GUI::SnapmakerLan::host_of(s);
        if (host.empty() || !GUI::SnapmakerLan::is_lan_host(host))
            continue;
        const std::string address = i < typed ? typed_address(s, host) : host;
        if (std::find_if(out.begin(), out.end(), [&](const std::string& o) { return boost::iequals(o, address); }) != out.end())
            continue;
        out.push_back(address);
    }
    return out;
}

// ---- the file ----

std::string inbox_file_name(const std::string& name_in)
{
    // No folder: the inbox is one slot, not a file tree.
    std::string name = name_in;
    const size_t slash = name.find_last_of("/\\");
    if (slash != std::string::npos)
        name = name.substr(slash + 1);
    name = sanitize_upload_filename(name, UploadNameRules{ "#*;\\/:\"<>|?", false }, "plate_1");
    boost::trim(name);
    // A sliced 3mf's name ("plate.gcode.3mf", "plate.3mf") loses its archive extension first.
    for (const char* ext : { ".gcode.3mf", ".3mf", ".bgcode" })
        if (boost::iends_with(name, ext)) {
            name = name.substr(0, name.size() - std::char_traits<char>::length(ext));
            break;
        }
    // The extension multiACE takes, kept as written; anything else gets ".gcode".
    std::string ext = ".gcode";
    for (const char* e : { ".gcode", ".gco", ".g" })
        if (boost::iends_with(name, e)) {
            const size_t n = std::char_traits<char>::length(e);
            ext            = name.substr(name.size() - n);
            name           = name.substr(0, name.size() - n);
            break;
        }
    boost::trim(name);
    if (name.empty() || name.find_first_not_of(" .") == std::string::npos)
        name = "plate_1";
    return name + ext;
}

// ---- the conversation ----

Request probe_request(const std::string& origin)
{
    Request r;
    r.method = Request::Method::Get;
    r.url    = inbox_url(origin);
    return r;
}

Request upload_request(const std::string& origin, const std::string& file_path, const std::string& file_name)
{
    Request r;
    r.method    = Request::Method::Post;
    r.url       = inbox_url(origin);
    r.field     = "file";
    r.file_path = file_path;
    r.file_name = inbox_file_name(file_name);
    return r;
}

std::string detail_of(const std::string& body)
{
    if (body.empty() || looks_like_html(body))
        return {};
    const nlohmann::json j = nlohmann::json::parse(body, nullptr, false);
    if (j.is_discarded())
        return one_line(body);
    if (!j.is_object())
        return j.is_string() ? one_line(j.get<std::string>()) : std::string();
    for (const char* key : { "detail", "error", "message" }) {
        auto it = j.find(key);
        if (it == j.end())
            continue;
        if (it->is_string())
            return one_line(it->get<std::string>());
        // A list of {"msg": ...} (a validation error), or an {"message": ...} object.
        if (it->is_array()) {
            for (const auto& e : *it) {
                if (e.is_string())
                    return one_line(e.get<std::string>());
                if (e.is_object() && e.contains("msg") && e["msg"].is_string())
                    return one_line(e["msg"].get<std::string>());
            }
        }
        if (it->is_object() && it->contains("message") && (*it)["message"].is_string())
            return one_line((*it)["message"].get<std::string>());
    }
    return {};
}

Verdict classify_probe(const Reply& reply)
{
    Verdict v;
    v.status = reply.status;
    if (reply.cancelled) {
        v.outcome = Outcome::Cancelled;
        return v;
    }
    if (reply.status == 0) {
        v.outcome = Outcome::NetworkError;
        v.error   = reply.error;
        return v;
    }
    if (reply.status == 404) {
        v.outcome = Outcome::NoInbox;
        v.detail  = detail_of(reply.body);
        return v;
    }
    v.outcome = Outcome::Ok;
    if (reply.status >= 200 && reply.status < 300) {
        const nlohmann::json j = nlohmann::json::parse(reply.body, nullptr, false);
        if (j.is_object()) {
            auto p = j.find("pending");
            v.pending = p != j.end() && ((p->is_boolean() && p->get<bool>()) || (p->is_number() && p->get<double>() != 0));
            auto n = j.find("name");
            if (v.pending && n != j.end() && n->is_string())
                v.pending_name = one_line(n->get<std::string>());
        }
    }
    return v;
}

Verdict classify_upload(const Reply& reply)
{
    Verdict v;
    v.status = reply.status;
    if (reply.cancelled) {
        v.outcome = Outcome::Cancelled;
        return v;
    }
    if (reply.status == 0) {
        v.outcome = Outcome::NetworkError;
        v.error   = reply.error;
        return v;
    }
    v.detail = detail_of(reply.body);
    if (reply.status >= 200 && reply.status < 300) {
        const nlohmann::json j = nlohmann::json::parse(reply.body, nullptr, false);
        if (j.is_object()) {
            auto ok = j.find("ok");
            if (ok != j.end() && ok->is_boolean() && !ok->get<bool>()) {
                v.outcome = Outcome::HttpError;
                return v;
            }
            auto n = j.find("name");
            if (n != j.end() && n->is_string())
                v.name = one_line(n->get<std::string>());
            auto s = j.find("size");
            if (s != j.end() && s->is_number_integer())
                v.size = s->get<long long>();
        }
        v.outcome = Outcome::Ok;
        v.detail.clear();
        return v;
    }
    switch (reply.status) {
    case 400: v.outcome = Outcome::BadFile; break;
    case 404: v.outcome = Outcome::NoInbox; break;
    case 409: v.outcome = Outcome::AlreadyProcessed; break;
    case 413: v.outcome = Outcome::TooLarge; break;
    default:  v.outcome = Outcome::HttpError; break;
    }
    return v;
}

Verdict send(const std::string& origin, const std::string& file_path, const std::string& file_name, const Transport& transport,
             const UploadProgressFn& progress, Verdict* probe_out)
{
    const Verdict probe = classify_probe(transport(probe_request(origin), UploadProgressFn()));
    if (probe_out != nullptr)
        *probe_out = probe;
    if (probe.outcome != Outcome::Ok)
        return probe;
    return classify_upload(transport(upload_request(origin, file_path, file_name), progress));
}

Transport http_transport()
{
    return [](const Request& r, const UploadProgressFn& progress) -> Reply {
        Reply reply;
        auto  http = r.method == Request::Method::Get ? Http::get(r.url) : Http::post(r.url);
        http.tls_policy(Http::TlsPolicy::PrintHost) // a printer on the LAN: plain HTTP as documented
            .timeout_connect(5)
            .on_complete([&reply](std::string body, unsigned status) {
                reply.status = status;
                reply.body   = std::move(body);
            })
            .on_error([&reply](std::string body, std::string error, unsigned status) {
                reply.status = status;
                reply.body   = std::move(body);
                reply.error  = std::move(error);
            });
        if (r.method == Request::Method::Get) {
            http.timeout_max(15);
        } else {
            http.form_add_file(r.field, boost::filesystem::path(r.file_path), r.file_name);
            http.on_progress([&reply, &progress](Http::Progress p, bool& cancel) {
                if (progress)
                    progress(p.ulnow, p.ultotal, cancel);
                if (cancel)
                    reply.cancelled = true;
            });
        }
        http.perform_sync();
        return reply;
    };
}

// ---- the print host ----

Host::Host(std::string origin, Transport transport)
    : m_origin(std::move(origin)), m_transport(transport ? std::move(transport) : http_transport())
{}

bool Host::test(wxString& msg) const
{
    const Verdict v = classify_probe(m_transport(probe_request(m_origin), UploadProgressFn()));
    if (v.outcome == Outcome::Ok)
        return true;
    msg = message_for(v);
    return false;
}

wxString Host::get_test_ok_msg() const { return _L("multiACE answered: its slicer inbox is ready."); }

wxString Host::get_test_failed_msg(wxString& msg) const
{
    return _L("Could not reach the multiACE slicer inbox.") + "\n\n" + msg;
}

wxString Host::message_for(const Verdict& v) const
{
    const wxString where  = wxString::FromUTF8(m_origin.c_str());
    const wxString detail = v.detail.empty() ? wxString() : "\n\n" + _L("multiACE says:") + " " + wxString::FromUTF8(v.detail.c_str());
    switch (v.outcome) {
    case Outcome::Ok: return {};
    case Outcome::Cancelled: return _L("The upload was cancelled.");
    case Outcome::NoInbox:
        return wxString::Format(_L("There is no multiACE slicer inbox at %s. Either multiACE is not installed on this printer, or its "
                                   "version is too old to take files from a slicer. Install or update multiACE on the printer, or "
                                   "export the G-code and upload it in the multiACE web page."),
                                where) + detail;
    case Outcome::BadFile:
        return _L("multiACE refused the file: the file name, its extension or its content is not valid. It takes a G-code file "
                  "(.gcode) that is not empty.") + detail;
    case Outcome::AlreadyProcessed:
        return _L("multiACE has already processed this file. Send the original export from EdgeSlicer again (slice and send "
                  "the plate), not a file saved from multiACE.") + detail;
    case Outcome::TooLarge:
        return _L("The file is too large for the multiACE inbox. The size limit is a setting of multiACE on the printer.") + detail;
    case Outcome::NetworkError: {
        // The print hosts' own wording for a timeout or a name that does not resolve.
        const wxString why = format_error(std::string(), v.error, 0);
        return wxString::Format(_L("Could not reach multiACE at %s. Check that the printer is on and on the same network as "
                                   "this computer."),
                                where) + (why.empty() ? wxString() : "\n\n" + why);
    }
    case Outcome::HttpError:
        return wxString::Format(_L("multiACE did not take the file (HTTP %u)."), v.status) + detail;
    }
    return {};
}

wxString Host::success_message(const Verdict& upload, const Verdict& probe) const
{
    wxString text = wxString::Format(_L("Sent %s to multiACE."), wxString::FromUTF8(upload.name.c_str()));
    if (probe.pending && !probe.pending_name.empty() && probe.pending_name != upload.name)
        text += " " + wxString::Format(_L("It replaced %s, which was waiting."), wxString::FromUTF8(probe.pending_name.c_str()));
    text += " " + _L("Open the multiACE preflight on the printer to match the spools and start the print.");
    return text;
}

bool Host::upload(PrintHostUpload upload_data, ProgressFn progress_fn, ErrorFn error_fn, InfoFn /*info_fn*/) const
{
    const std::string source = upload_data.source_path.string();
    const std::string name   = inbox_file_name(upload_data.upload_path.filename().string());
    BOOST_LOG_TRIVIAL(info) << "multiACE: sending " << name << " to " << Http::url_for_log(inbox_url(m_origin));

    std::string    empty;
    Verdict        probe;
    const Verdict  v = send(m_origin, source, name, m_transport,
                           [&](size_t ulnow, size_t ultotal, bool& cancel) {
                               if (progress_fn)
                                   progress_fn(Http::Progress(0, 0, ultotal, ulnow, empty), cancel);
                           },
                           &probe);
    if (v.outcome == Outcome::Cancelled) {
        BOOST_LOG_TRIVIAL(info) << "multiACE: upload cancelled";
        return false;
    }
    if (v.outcome != Outcome::Ok) {
        BOOST_LOG_TRIVIAL(error) << "multiACE: send failed, HTTP " << v.status << " " << v.error << " " << v.detail;
        if (error_fn)
            error_fn(message_for(v));
        return false;
    }
    Verdict accepted = v;
    if (accepted.name.empty())
        accepted.name = name;
    BOOST_LOG_TRIVIAL(info) << "multiACE: accepted " << accepted.name << " (" << accepted.size << " bytes)";
    if (on_accepted)
        on_accepted(success_message(accepted, probe), preflight_page_url(m_origin));
    return true;
}

} // namespace MultiAce
} // namespace Slic3r
