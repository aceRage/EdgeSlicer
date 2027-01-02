#include "PluginAuditManager.hpp"

#include "libslic3r/Utils.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/libslic3r.h" // GCODEVIEWER_APP_KEY, SLIC3R_APP_KEY

#include <boost/algorithm/string/predicate.hpp>
#include <boost/algorithm/string/replace.hpp>
#include <boost/algorithm/string/trim.hpp>
#include <boost/locale.hpp>
#include <boost/locale/encoding_utf.hpp>
#include <boost/filesystem/file_status.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/cstdlib.hpp>
#include <boost/system/error_code.hpp>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <future>
#include <mutex>
#include <memory>
#include <slic3r/GUI/BindDialog.hpp>
#include <slic3r/GUI/GUI_App.hpp>
#include <slic3r/GUI/MsgDialog.hpp>
#include <slic3r/GUI/Widgets/CheckBox.hpp>
#include <slic3r/GUI/Widgets/Label.hpp>
#include <slic3r/GUI/Widgets/StateColor.hpp>
#include <slic3r/plugin/PluginFsUtils.hpp>
#include <slic3r/plugin/PluginImportStaging.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/PluginNetworkHosts.hpp>
#include <slic3r/plugin/PluginPrivatePackages.hpp>
#include <slic3r/plugin/PluginUserFiles.hpp>
#include <slic3r/plugin/ipc/PluginIpcProtocol.hpp>
#include <slic3r/plugin/ipc/PluginLocalhostRelay.hpp>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include <wx/app.h>
#include <wx/cursor.h>
#include <wx/stattext.h>
#include <wx/colour.h>
#include <wx/event.h>
#include <wx/dcclient.h>
#include <wx/gdicmn.h>
#include <wx/html/htmlwin.h>
#include <wx/msgdlg.h>
#include <wx/settings.h>
#include <wx/sizer.h>
#include <wx/string.h>
#include <wx/thread.h>
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/Utils/ASCIIFolding.hpp"
#include "slic3r/plugin/PluginDescriptor.hpp"
#include "slic3r/plugin/EdgePythonInclude.hpp"

namespace Slic3r {

// extensive list of audit events can be found at https://docs.python.org/3/library/audit_events.html
static const std::unordered_map<std::string, AuditEventCategory> audit_event_categories{
    // fsread
    {"glob.glob", AuditEventCategory::FsRead},
    {"glob.glob/2", AuditEventCategory::FsRead},
    {"os.fwalk", AuditEventCategory::FsRead},
    {"os.getxattr", AuditEventCategory::FsRead},
    {"os.listdir", AuditEventCategory::FsRead},
    {"os.listdrives", AuditEventCategory::FsRead},
    {"os.listmounts", AuditEventCategory::FsRead},
    {"os.listvolumes", AuditEventCategory::FsRead},
    {"os.listxattr", AuditEventCategory::FsRead},
    {"os.scandir", AuditEventCategory::FsRead},
    {"os.walk", AuditEventCategory::FsRead},
    {"pathlib.Path.glob", AuditEventCategory::FsRead},
    {"pathlib.Path.rglob", AuditEventCategory::FsRead},

    // fsreadwrite
    {"os.chflags", AuditEventCategory::FsReadWrite},
    {"os.chmod", AuditEventCategory::FsReadWrite},
    {"os.chown", AuditEventCategory::FsReadWrite},
    {"os.removexattr", AuditEventCategory::FsReadWrite},
    {"os.rename", AuditEventCategory::FsReadWrite},
    {"os.setxattr", AuditEventCategory::FsReadWrite},
    {"os.truncate", AuditEventCategory::FsReadWrite},
    {"os.utime", AuditEventCategory::FsReadWrite},
    {"shutil.chown", AuditEventCategory::FsReadWrite},
    {"shutil.copymode", AuditEventCategory::FsReadWrite},
    {"shutil.copystat", AuditEventCategory::FsReadWrite},
    {"shutil.copyfile", AuditEventCategory::FsReadWrite},
    {"shutil.copytree", AuditEventCategory::FsReadWrite},
    {"shutil.make_archive", AuditEventCategory::FsReadWrite},
    {"shutil.move", AuditEventCategory::FsReadWrite},
    {"shutil.unpack_archive", AuditEventCategory::FsReadWrite},

    // fscreate
    {"os.link", AuditEventCategory::FsCreate},
    {"os.mkdir", AuditEventCategory::FsCreate},
    {"os.symlink", AuditEventCategory::FsCreate},
    {"tempfile.mkdtemp", AuditEventCategory::FsCreate},
    {"tempfile.mkstemp", AuditEventCategory::FsCreate},
    {"_winapi.CreateJunction", AuditEventCategory::FsCreate},

    // fsdelete
    {"os.remove", AuditEventCategory::FsDelete},
    {"os.rmdir", AuditEventCategory::FsDelete},
    {"shutil.rmtree", AuditEventCategory::FsDelete},

    // http
    {"http.client.connect", AuditEventCategory::Http},
    {"http.client.send", AuditEventCategory::Http},
    {"urllib.Request", AuditEventCategory::Http},

    // socket
    {"socket.__new__", AuditEventCategory::Socket},
    {"socket.bind", AuditEventCategory::Socket},
    {"socket.connect", AuditEventCategory::Socket},
    {"socket.getaddrinfo", AuditEventCategory::Socket},
    {"socket.gethostbyaddr", AuditEventCategory::Socket},
    {"socket.gethostbyname", AuditEventCategory::Socket},
    {"socket.gethostname", AuditEventCategory::Socket},
    {"socket.getnameinfo", AuditEventCategory::Socket},
    {"socket.getservbyname", AuditEventCategory::Socket},
    {"socket.getservbyport", AuditEventCategory::Socket},
    {"socket.sendmsg", AuditEventCategory::Socket},
    {"socket.sendto", AuditEventCategory::Socket},

    // processcreate
    {"os.fork", AuditEventCategory::ProcessCreate},
    {"os.forkpty", AuditEventCategory::ProcessCreate},
    {"os.posix_spawn", AuditEventCategory::ProcessCreate},
    {"os.spawn", AuditEventCategory::ProcessCreate},
    {"os.system", AuditEventCategory::ProcessCreate},
    {"os.startfile", AuditEventCategory::ProcessCreate},
    {"os.startfile/2", AuditEventCategory::ProcessCreate},
    {"pty.spawn", AuditEventCategory::ProcessCreate},
    {"subprocess.Popen", AuditEventCategory::ProcessCreate},
    {"_winapi.CreateProcess", AuditEventCategory::ProcessCreate},
    {"_posixsubprocess.fork_exec", AuditEventCategory::ProcessCreate},

    // threading
    {"_thread.start_new_thread", AuditEventCategory::Threading},
    // processreplace: exec* replaces the current process image rather than spawning a child
    {"os.exec", AuditEventCategory::ProcessReplace},
};

// Returns the category event_name belongs to, or AuditEventCategory::None when it isn't audited.
static AuditEventCategory event_category(const std::string& event_name)
{
    const auto it = audit_event_categories.find(event_name);
    return it == audit_event_categories.end() ? AuditEventCategory::None : it->second;
}

// Events the 3.12 stdlib raises with sys.audit() inside the function that performs the whole
// operation, so the raising frame bounds everything the operation does. Every other mapped event
// is a primitive raised from C, whose current frame is whatever Python code called it -- possibly
// a library loop over many targets -- so it never marks an operation. glob.glob and glob.glob/2
// are raised in iglob(), which returns its lazy generator before any directory is listed.
static const std::unordered_set<std::string> operation_root_events{
    "urllib.Request",    "http.client.connect", "os.walk",
    "os.fwalk",          "glob.glob",           "glob.glob/2",
    "pathlib.Path.glob", "pathlib.Path.rglob",  "subprocess.Popen",
    "pty.spawn",         "tempfile.mkstemp",    "tempfile.mkdtemp",
    "shutil.copyfile",   "shutil.copymode",     "shutil.copystat",
    "shutil.copytree",   "shutil.chown",        "shutil.move",
    "shutil.rmtree",     "shutil.make_archive", "shutil.unpack_archive",
};

// True for the categories whose targets are filesystem paths, as opposed to a network
// address or a process command line -- the deny-path and allowed-root checks only make sense
// against a path.
static bool is_fs_category(AuditEventCategory category)
{
    switch (category) {
    case AuditEventCategory::FsRead:
    case AuditEventCategory::FsReadWrite:
    case AuditEventCategory::FsCreate:
    case AuditEventCategory::FsDelete: return true;
    default: return false;
    }
}

// HTTP and raw-socket events are governed by the same network permission: a declared host may be
// reached through either layer, and the layers nest for one plugin action (urllib -> http.client
// -> socket).
static bool is_network_category(AuditEventCategory category)
{
    return category == AuditEventCategory::Http || category == AuditEventCategory::Socket;
}

// Create and delete have no persistent grant list. Off the main thread they are denied outright and
// reported with an informational dialog rather than a Yes/No prompt that could not grant anything.
static bool is_create_delete_category(AuditEventCategory category)
{
    return category == AuditEventCategory::FsCreate || category == AuditEventCategory::FsDelete;
}

// ---------------------------------------------------------------------------
// Network permission identity
// ---------------------------------------------------------------------------

// Lowercases A-Z only. A locale-aware lowercase can break the UTF-8 of non-Latin names.
static std::string ascii_lower(std::string value)
{
    for (char& c : value)
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    return value;
}

static std::string trim_ascii_space(std::string value)
{
    boost::algorithm::trim(value);
    return value;
}

// Canonical storage keeps IPv6 literals bracketed (https://[::1]), while a socket address
// exposes the bare literal (::1). Compare them without the brackets.
static std::string without_ipv6_brackets(std::string host)
{
    if (host.size() >= 2 && host.front() == '[' && host.back() == ']')
        host = host.substr(1, host.size() - 2);
    return host;
}

// Returns the host part of a URL authority, dropping userinfo and port. IPv6 literals keep their
// brackets so that a URL and a bare address compare consistently.
static std::string host_from_authority(std::string authority)
{
    const size_t at = authority.rfind('@');
    if (at != std::string::npos)
        authority.erase(0, at + 1);

    if (authority.empty())
        return {};

    if (authority.front() == '[') {
        const size_t close = authority.find(']');
        if (close == std::string::npos)
            return {};
        authority.erase(close + 1);
        return ascii_lower(authority);
    }

    const size_t colon = authority.find(':');
    if (colon != std::string::npos)
        authority.erase(colon);

    if (authority.find_first_of(" \t\r\n/?#@") != std::string::npos)
        return {};

    return ascii_lower(authority);
}

// Extracts a host from a target that is not a URL: "host", "host:443", "[::1]:443", "('host',
// 443)" (the form older releases persisted for socket address events), or "'host'".
static std::string network_host_from_target(const std::string& target)
{
    std::string value = trim_ascii_space(target);
    if (value.empty())
        return {};

    if (value.front() == '(') {
        // Legacy persisted address tuple: ("host", 443) or ("host", 443, 0, 0).
        const size_t quote = value.find_first_of("'\"");
        if (quote != std::string::npos) {
            const char   delimiter = value[quote];
            const size_t end       = value.find(delimiter, quote + 1);
            if (end == std::string::npos)
                return {};
            value = value.substr(quote + 1, end - quote - 1);
        } else {
            value              = value.substr(1);
            const size_t comma = value.find(',');
            if (comma != std::string::npos)
                value.erase(comma);
        }
    } else if (value.front() == '[') {
        const size_t close = value.find(']');
        if (close == std::string::npos)
            return {};
        value.erase(close + 1);
    } else {
        // Strip a ":port" suffix, but leave a bare IPv6 literal ("::1") intact.
        const size_t colon = value.find(':');
        if (colon != std::string::npos && value.find(':', colon + 1) == std::string::npos)
            value.erase(colon);
    }

    value = trim_ascii_space(value);
    if (value.empty() || value.find_first_of(" \t\r\n/?#@") != std::string::npos)
        return {};

    return ascii_lower(value);
}

// Port of a URL authority, or -1 when it has none (or a malformed one).
static int port_from_authority(std::string authority)
{
    const size_t at = authority.rfind('@');
    if (at != std::string::npos)
        authority.erase(0, at + 1);
    std::string port;
    if (!authority.empty() && authority.front() == '[') {
        const size_t close = authority.find(']');
        if (close == std::string::npos || close + 1 >= authority.size() || authority[close + 1] != ':')
            return -1;
        port = authority.substr(close + 2);
    } else {
        const size_t colon = authority.find(':');
        if (colon == std::string::npos || authority.find(':', colon + 1) != std::string::npos)
            return -1;
        port = authority.substr(colon + 1);
    }
    if (port.empty() || port.size() > 5 || port.find_first_not_of("0123456789") != std::string::npos)
        return -1;
    const int value = std::stoi(port);
    return value > 0 && value <= 65535 ? value : -1;
}

// scheme://host:port for a service on this computer (loopback or the PC's own address), as
// canonical grants for those keep their port (owner 2026-12-01: localhost grants name a port).
static bool loopback_endpoint(const std::string& canonical_url, std::string& key)
{
    const size_t scheme_end = canonical_url.find("://");
    if (scheme_end == std::string::npos)
        return false;
    std::string authority = canonical_url.substr(scheme_end + 3);
    std::string host      = authority;
    if (!host.empty() && host.front() == '[')
        host = host.substr(1, host.find(']') == std::string::npos ? std::string::npos : host.find(']') - 1);
    else
        host = host.substr(0, host.find(':'));
    if (!plugin_ipc::relay_is_loopback_host(host))
        return false;
    const int port = port_from_authority(authority);
    if (port <= 0)
        return false;
    key = canonical_url.substr(0, scheme_end) + "://loopback:" + std::to_string(port);
    return true;
}

std::string PluginAuditManager::normalize_network_url(const std::string& url)
{
    const size_t scheme_end = url.find("://");
    if (scheme_end == std::string::npos || scheme_end == 0)
        return {};

    const std::string scheme = ascii_lower(url.substr(0, scheme_end));
    if (scheme != "http" && scheme != "https")
        return {};

    const size_t      authority_start = scheme_end + 3;
    const size_t      authority_end   = url.find_first_of("/?#", authority_start);
    const std::string authority       = url.substr(authority_start,
                                             authority_end == std::string::npos ? std::string::npos : authority_end - authority_start);

    const std::string host = host_from_authority(authority);
    if (host.empty())
        return {};

    // A service on this computer is named with its port (the default one when the URL has none):
    // a grant for one local service must not cover every other one on the PC.
    if (plugin_ipc::relay_is_this_computer(host)) {
        int port = port_from_authority(authority);
        if (port <= 0)
            port = scheme == "https" ? 443 : 80;
        return scheme + "://" + host + ":" + std::to_string(port);
    }
    return scheme + "://" + host;
}

bool PluginAuditManager::network_permission_matches(const std::vector<std::string>& granted, const std::string& target)
{
    if (target.empty())
        return false;

    const bool        target_is_url = target.find("://") != std::string::npos;
    const std::string target_url    = normalize_network_url(target);
    if (target_is_url && target_url.empty()) {
        // A non-http(s) URL has no network identity we can generalize; only an exact grant
        // recorded by an earlier approval stays valid, so an unrelated scheme never matches.
        return std::find(granted.begin(), granted.end(), target) != granted.end();
    }

    const std::string target_host = target_is_url ? std::string{} : without_ipv6_brackets(network_host_from_target(target));
    if (!target_is_url && target_host.empty())
        return false;

    for (const std::string& entry : granted) {
        // Preserve an exact grant recorded by an older release, e.g. a full URL with a query.
        if (entry == target)
            return true;

        const std::string entry_url = normalize_network_url(entry);
        if (target_is_url) {
            // Canonical scheme://host grants are host-wide. Older grants that persisted a full
            // URL remain scoped to that exact URL, preserving the operation-root URL check.
            if (!entry_url.empty() && entry_url == entry && entry_url == target_url)
                return true;
            // Every loopback spelling (localhost, 127.x, ::1) of the same scheme and port is one
            // service, as for the localhost relay.
            std::string entry_key, target_key;
            if (!entry_url.empty() && entry_url == entry && loopback_endpoint(entry_url, entry_key) &&
                loopback_endpoint(target_url, target_key) && entry_key == target_key)
                return true;
            continue;
        }

        if (!entry_url.empty()) {
            // A bare host carries no scheme: only a canonical scheme://host grant is host-wide.
            // A grant that persisted a full URL stays scoped to that URL, so it must not
            // authorize raw socket access to its whole host. Normalization lowercases the scheme
            // and host, so a canonical grant compares equal to its lowercased form.
            if (ascii_lower(entry) == entry_url) {
                // A local service's grant carries its port; the bare-host comparison is by host.
                const std::string entry_host = network_host_from_target(entry_url.substr(entry_url.find("://") + 3));
                if (without_ipv6_brackets(entry_host) == target_host)
                    return true;
            }
        } else if (without_ipv6_brackets(network_host_from_target(entry)) == target_host) {
            // Legacy persisted address tuples, e.g. "('host', 443)".
            return true;
        }
    }

    return false;
}

// The category's name in a saved event grant, e.g. "FsRead" in "FsRead:open".
static const char* category_name(AuditEventCategory category)
{
    switch (category) {
    case AuditEventCategory::FsRead: return "FsRead";
    case AuditEventCategory::FsReadWrite: return "FsReadWrite";
    case AuditEventCategory::FsCreate: return "FsCreate";
    case AuditEventCategory::FsDelete: return "FsDelete";
    case AuditEventCategory::Http: return "Http";
    case AuditEventCategory::Socket: return "Socket";
    case AuditEventCategory::ProcessCreate: return "ProcessCreate";
    case AuditEventCategory::ProcessReplace: return "ProcessReplace";
    case AuditEventCategory::Threading: return "Threading";
    case AuditEventCategory::None: break;
    }
    return "None";
}

// ---------------------------------------------------------------------------
// Path safety
// ---------------------------------------------------------------------------

namespace {

struct PermissionMessage
{
    wxString                               text;
    std::vector<std::pair<size_t, size_t>> targets;
};

class PermissionDialog : public GUI::MsgDialog
{
public:
    PermissionDialog(const PermissionMessage& message, const wxString& title, bool show_tip, bool offer_public_https = false)
        : MsgDialog(nullptr, title, wxEmptyString, wxYES_NO | wxICON_WARNING)
    {
        auto*        html       = new wxHtmlWindow(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxHW_SCROLLBAR_AUTO);
        const wxFont prose      = wxSystemSettings::GetFont(wxSYS_DEFAULT_GUI_FONT);
        const wxFont code       = GUI::wxGetApp().code_font();
        const int    point_size = prose.GetPointSize();
        int          sizes[]    = {point_size, code.GetPointSize(), point_size, point_size, point_size, point_size, point_size};
        html->SetFonts(prose.GetFaceName(), code.GetFaceName(), sizes);
        html->SetBorders(2);

        auto escape = [](const wxString& text, bool fixed) {
            std::string result = xml_escape(text.ToUTF8().data());
            boost::replace_all(result, "\r\n", "\n");
            boost::replace_all(result, "\n", "<br>");
            if (fixed)
                boost::replace_all(result, " ", "&nbsp;");
            return wxString::FromUTF8(result.c_str());
        };
        wxString body;
        size_t   pos = 0;
        for (const auto& range : message.targets) {
            body += escape(message.text.Mid(pos, range.first - pos), false);
            // Add visual separation without changing the translated message or target text.
            // The target list already ends in a newline; surrounding messages may provide
            // their own blank lines, so only add spacing where there isn't one already.
            if (range.first > 0) {
                if (message.text[range.first - 1] != '\n')
                    body += "<br>";
                if (range.first < 2 || message.text[range.first - 2] != '\n')
                    body += "<br>";
            }
            body += "<font size=2><tt>" + escape(message.text.Mid(range.first, range.second), true) + "</tt></font>";
            pos = range.first + range.second;
            if (pos < message.text.length() && message.text[pos] != '\n')
                body += "<br>";
        }
        body += escape(message.text.Mid(pos), false);
        const wxColour foreground = GUI::wxGetApp().get_label_clr_default();
        const wxColour background = GetBackgroundColour();

        wxClientDC dc(this);
        dc.SetFont(prose);
        const int    em     = std::max(dc.GetTextExtent("m").x, FromDIP(10));
        const wxSize extent = dc.GetMultiLineTextExtent(message.text);
        const int    width  = std::min(std::max(extent.x + FromDIP(20), 35 * em), 68 * em);
        // Lay out at the intended width before measuring. wxHtmlWindow computes its virtual
        // size from the rendered cells, including wrapped prose and unbreakable target lines.
        html->SetSize(wxSize(width, 4 * em));
        html->SetPage(wxString::Format("<html><body bgcolor=\"#%02x%02x%02x\"><font color=\"#%02x%02x%02x\">", background.Red(),
                                       background.Green(), background.Blue(), foreground.Red(), foreground.Green(), foreground.Blue()) +
                      body + "</font></body></html>");
        const wxSize virtual_size = html->GetVirtualSize();
        const int    scrollbar    = virtual_size.x > html->GetClientSize().x ? wxSystemSettings::GetMetric(wxSYS_HSCROLL_Y, html) : 0;
        const int    height       = std::min(std::max(virtual_size.y + scrollbar + FromDIP(4), 4 * em), 48 * em);
        html->SetMinSize(wxSize(width, height));
        m_html        = html;
        m_content_dip = ToDIP(wxSize(width, height));
        content_sizer->Add(html, 1, wxEXPAND | wxRIGHT, 8);
        GUI::wxGetApp().UpdateDarkUIWin(html);
        // Unchecked by default; only a Yes with it ticked saves the plugin's public-HTTPS grant.
        // The app's themed checkbox and a clickable label, on their own row in the text column
        // under the message (same left edge as the prose: the html window's 2 px border), above
        // the button row.
        if (offer_public_https) {
            const wxString tooltip = _L("HTTPS requests to public internet hosts will no longer be asked about. Plain http, "
                                        "other ports, devices on your local network and this computer are still asked about. "
                                        "You can turn this off again under the plugin's permissions.");
            m_public_https = new ::CheckBox(this);
            m_public_https->SetValue(false);
            m_public_https->SetToolTip(tooltip);
            auto* label = new wxStaticText(this, wxID_ANY, _L("Allow all public HTTPS requests for this plugin"));
            label->SetFont(::Label::Body_13);
            label->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#323A3D")));
            label->SetToolTip(tooltip);
            label->SetCursor(wxCursor(wxCURSOR_HAND));
            label->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent&) { m_public_https->SetValue(!m_public_https->GetValue()); });
            auto* row = new wxBoxSizer(wxHORIZONTAL);
            row->Add(m_public_https, 0, wxALIGN_CENTER_VERTICAL);
            row->Add(label, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(6));
            content_sizer->Add(row, 0, wxTOP | wxBOTTOM | wxLEFT, FromDIP(2));
            content_sizer->InsertSpacer(content_sizer->GetItemCount() - 1, FromDIP(10));
            content_sizer->AddSpacer(FromDIP(12));
        }
        if (show_tip)
            show_dsa_button(_L("Don't show this tip again"));
        GetSizer()->SetSizeHints(this);
        Layout();
        finalize();
    }

    void on_dpi_changed(const wxRect& suggested_rect) override
    {
        GUI::MsgDialog::on_dpi_changed(suggested_rect);
        if (m_public_https != nullptr)
            m_public_https->Rescale();
        m_html->SetMinSize(FromDIP(m_content_dip));
        GetSizer()->SetSizeHints(this);
        Layout();
        Fit();
    }

    bool public_https_ticked() const { return m_public_https != nullptr && m_public_https->GetValue(); }

private:
    wxHtmlWindow* m_html         = nullptr;
    ::CheckBox*   m_public_https = nullptr;
    wxSize        m_content_dip;
};

// Canonicalize a path for containment comparison.  weakly_canonical resolves symlinks but does
// NOT require the path to exist — it canonicalizes the prefix that exists and appends the
// non-existing tail lexically.
boost::filesystem::path canonical_for_comparison(const boost::filesystem::path& path)
{
    namespace fs = boost::filesystem;

    boost::system::error_code ec;
    fs::path                  canon = fs::weakly_canonical(path, ec);
    if (ec) {
        // Fall back to lexically_normal + absolute
        canon = fs::absolute(path, ec).lexically_normal();
        if (ec)
            canon = path;
    }
    return canon;
}

// True when the final component of `path` is a symlink whose target does not exist.
//
// weakly_canonical() leaves such a link in its lexical tail: it stats the prefix and stops at the
// first non-existing component, and exists() follows the link and reports false for a dangling
// one. A target such as <tree>/link would therefore compare as if it lived inside the tree even
// though a write through it lands at the link's target, which the grant does not describe.
//
// A link whose target exists is not dangling: symlink_status() reports the link itself (it does
// not follow it) while exists() follows it and succeeds. The canonical form of such a candidate is
// already resolved to the target, so this check does not fire for it. An intermediate dangling
// component is not reported here and needs no special case: the open cannot follow it either, so
// nothing is created.
bool ends_in_dangling_symlink(const boost::filesystem::path& path)
{
    namespace fs = boost::filesystem;

    boost::system::error_code ec;
    const fs::file_status     status = fs::symlink_status(path, ec);
    // symlink_status does not follow the link, so a missing target still reports symlink; a path
    // that does not exist at all reports an error instead.
    if (ec || !fs::is_symlink(status))
        return false;

    // exists() follows the link: false means the target is missing.
    return !fs::exists(path, ec);
}

bool same_path_component(const boost::filesystem::path& lhs, const boost::filesystem::path& rhs)
{
#ifdef _WIN32
    return boost::algorithm::iequals(lhs.native(), rhs.native());
#else
    return lhs == rhs;
#endif
}

// True when two canonical paths name the same location: every component must match, using the
// platform's case rule. Unlike suffix_inside_root() this is full equality, so a lookalike that
// merely shares a prefix -- or a file beside the granted one -- can never match.
bool same_canonical_path(const boost::filesystem::path& lhs, const boost::filesystem::path& rhs)
{
    auto lhs_it = lhs.begin(), lhs_end = lhs.end();
    auto rhs_it = rhs.begin(), rhs_end = rhs.end();
    for (; lhs_it != lhs_end && rhs_it != rhs_end; ++lhs_it, ++rhs_it) {
        if (!same_path_component(*lhs_it, *rhs_it))
            return false;
    }
    return lhs_it == lhs_end && rhs_it == rhs_end;
}

// Component-wise containment: the whole of canonical_root must be a prefix of
// canonical_candidate, and the remaining components must not traverse upward. Both arguments are
// expected to come from canonical_for_comparison(). On a match, suffix receives the candidate's
// components below the root (empty when the two paths are equal).
bool suffix_inside_root(const boost::filesystem::path& canonical_candidate,
                        const boost::filesystem::path& canonical_root,
                        boost::filesystem::path&       suffix)
{
    suffix.clear();

    auto cand_it  = canonical_candidate.begin();
    auto cand_end = canonical_candidate.end();
    auto root_it  = canonical_root.begin();
    auto root_end = canonical_root.end();

    // Consume matching components
    while (root_it != root_end && cand_it != cand_end && same_path_component(*root_it, *cand_it)) {
        ++root_it;
        ++cand_it;
    }

    // If we didn't consume the entire root, candidate is not inside it.
    if (root_it != root_end)
        return false;

    // The remaining path components must not traverse upward.
    for (auto it = cand_it; it != cand_end; ++it) {
        if (*it == "..")
            return false;
    }

    for (; cand_it != cand_end; ++cand_it)
        suffix /= *cand_it;
    return true;
}

static bool is_combining_mark(uint32_t cp)
{
    return (cp >= 0x0300 && cp <= 0x036F) || (cp >= 0x1AB0 && cp <= 0x1AFF) || (cp >= 0x1DC0 && cp <= 0x1DFF) ||
           (cp >= 0x20D0 && cp <= 0x20FF) || (cp >= 0xFE20 && cp <= 0xFE2F);
}

// NFC and NFD spellings of data_dir must match. Bundled Boost.Locale's normalize() is a no-op
// (no ICU backend), so compose by stripping combining marks then folding Latin-1 precomposed
// letters to ASCII (café / café → cafe). Fail closed: similar lookalikes under data_dir deny.
std::string ultranet_unicode_fold(const std::string& raw)
{
    try {
        const std::wstring wstr = boost::locale::conv::utf_to_utf<wchar_t>(raw);
        std::wstring       stripped;
        stripped.reserve(wstr.size());
        for (wchar_t c : wstr) {
            if (!is_combining_mark(static_cast<uint32_t>(static_cast<unsigned int>(c))))
                stripped.push_back(c);
        }
        return ascii_lower(fold_utf8_to_ascii(boost::locale::conv::utf_to_utf<char>(stripped)));
    } catch (...) {
        return ascii_lower(raw);
    }
}

std::vector<std::string> ultranet_component_keys(const boost::filesystem::path& component)
{
    std::vector<std::string> keys;
    const std::string        raw = component.string();
    keys.push_back(ascii_lower(raw));
    try {
        const std::string nfc = ascii_lower(normalize_utf8_nfc(raw.c_str()));
        if (nfc != keys.front())
            keys.push_back(nfc);
    } catch (...) {}
    const std::string folded = ultranet_unicode_fold(raw);
    if (std::find(keys.begin(), keys.end(), folded) == keys.end())
        keys.push_back(folded);
    return keys;
}

bool ultranet_components_match(const boost::filesystem::path& lhs, const boost::filesystem::path& rhs)
{
    const auto a = ultranet_component_keys(lhs);
    const auto b = ultranet_component_keys(rhs);
    for (const auto& x : a)
        for (const auto& y : b)
            if (x == y)
                return true;
    return false;
}

// Case-insensitive, NFC-aware containment used only for the UltraNet deny. Grants still use
// same_path_component() (case-insensitive on Windows only). This one fails closed on every
// platform: {data_dir}/Plugins is the same folder as {data_dir}/plugins.
bool ultranet_casefold_inside(const boost::filesystem::path& candidate, const boost::filesystem::path& root)
{
    auto cand_it  = candidate.begin();
    auto cand_end = candidate.end();
    auto root_it  = root.begin();
    auto root_end = root.end();

    while (root_it != root_end && cand_it != cand_end && ultranet_components_match(*root_it, *cand_it)) {
        ++root_it;
        ++cand_it;
    }
    if (root_it != root_end)
        return false;
    for (auto it = cand_it; it != cand_end; ++it) {
        if (*it == "..")
            return false;
    }
    return true;
}

// The folder above `path`, empty at the top. parent_path() alone does not stop there on Windows: above
// "C:\" it gives "C:", which is not the drive but the current folder on it.
boost::filesystem::path folder_above(const boost::filesystem::path& path)
{
    if (path.has_root_directory() && path.relative_path().empty())
        return {};
    boost::filesystem::path parent = path.parent_path();
    return parent == path ? boost::filesystem::path() : parent;
}

boost::filesystem::path nearest_existing_ancestor(const boost::filesystem::path& path)
{
    namespace fs = boost::filesystem;
    boost::system::error_code ec;
    fs::path                  cur = path;
    while (!cur.empty()) {
        // symlink_status does not follow: a dangling link still counts as present so the
        // caller can resolve it lexically instead of skipping the deny.
        const fs::file_status status = fs::symlink_status(cur, ec);
        if (!ec && status.type() != fs::file_not_found && status.type() != fs::status_error)
            return cur;
        cur = folder_above(cur);
    }
    return {};
}

// Walk candidate ancestors (from the nearest existing one) asking equivalent() against the
// UltraNet folder. Covers a not-yet-existing file under an existing plugins directory and a
// same-inode case alias on APFS/NTFS. Does not walk equivalent() against data_dir() itself.
bool ultranet_equivalent_inside(const boost::filesystem::path& candidate, const boost::filesystem::path& ultranet)
{
    namespace fs = boost::filesystem;
    boost::system::error_code ec;
    // Spelled out from the root: "name", "\name" and "C:name" lie below folders their own text does not show.
    fs::path full = fs::system_complete(candidate, ec);
    if (ec)
        full = candidate;
    for (fs::path p = nearest_existing_ancestor(full); !p.empty(); p = folder_above(p)) {
        ec.clear();
        if (fs::equivalent(p, ultranet, ec) && !ec)
            return true;
    }
    return false;
}

boost::filesystem::path lexical_symlink_target(const boost::filesystem::path& link)
{
    namespace fs = boost::filesystem;
    boost::system::error_code ec;
    fs::path                  target = fs::read_symlink(link, ec);
    if (ec)
        return {};
    if (target.is_relative())
        target = link.parent_path() / target;
    return target.lexically_normal();
}

bool is_ultranet_plugins_target(boost::filesystem::path path, const boost::filesystem::path& ultranet, int depth = 0)
{
    namespace fs = boost::filesystem;
    if (path.empty() || ultranet.empty())
        return false;
    if (depth > 8)
        return true; // symlink cycle: fail closed

    const fs::path canonical_path     = canonical_for_comparison(path);
    const fs::path canonical_ultranet = canonical_for_comparison(ultranet);
    if (ultranet_casefold_inside(canonical_path, canonical_ultranet) || ultranet_casefold_inside(path, ultranet))
        return true;
    if (ultranet_equivalent_inside(path, ultranet) || ultranet_equivalent_inside(canonical_path, canonical_ultranet))
        return true;

    // A dangling symlink is left unresolved by weakly_canonical / exists(). Resolve it
    // lexically and deny if the target would land in UltraNet. Grant matching fails closed
    // the other way (not inside), which would skip this deny.
    boost::system::error_code ec;
    const fs::file_status     status = fs::symlink_status(path, ec);
    if (!ec && fs::is_symlink(status) && !fs::exists(path, ec)) {
        const fs::path target = lexical_symlink_target(path);
        if (target.empty() || target == path)
            return true; // cannot resolve: fail closed
        return is_ultranet_plugins_target(target, ultranet, depth + 1);
    }
    const fs::path existing = nearest_existing_ancestor(path);
    if (!existing.empty() && existing != path) {
        const fs::file_status ancestor_status = fs::symlink_status(existing, ec);
        if (!ec && fs::is_symlink(ancestor_status) && !fs::exists(existing, ec)) {
            const fs::path target = lexical_symlink_target(existing);
            if (target.empty())
                return true;
            const fs::path remainder = path.lexically_relative(existing);
            return is_ultranet_plugins_target(target / remainder, ultranet, depth + 1);
        }
    }
    return false;
}

} // namespace

bool is_inside_allowed_root(const boost::filesystem::path& candidate, const boost::filesystem::path& allowed_root)
{
    const boost::filesystem::path canonical_candidate = canonical_for_comparison(candidate);

    // Fail closed on a dangling final symlink instead of comparing the path it is spelled as: the
    // grant describes the link, not the destination a write through it would create. The test is
    // applied to the canonical form, which leaves a dangling link unresolved as its final
    // component, so a trailing separator does not hide it either.
    if (ends_in_dangling_symlink(canonical_candidate))
        return false;

    boost::filesystem::path suffix;
    return suffix_inside_root(canonical_candidate, canonical_for_comparison(allowed_root), suffix);
}

// ---------------------------------------------------------------------------
// ScopedPluginAuditContext
// ---------------------------------------------------------------------------

thread_local std::string              PluginAuditManager::m_current_plugin_key      = "";
thread_local std::string              PluginAuditManager::m_current_capability_name = "";
thread_local std::vector<AllowedRoot> PluginAuditManager::m_scoped_allowed_roots;
thread_local boost::filesystem::path  PluginAuditManager::m_write_pin;
thread_local std::string              PluginAuditManager::m_write_pin_reason;
thread_local std::vector<PyObject*>   PluginAuditManager::m_root_frames;
thread_local int                      PluginAuditManager::m_releasing_frames     = 0;
thread_local bool                     PluginAuditManager::m_audit_denial_pending = false;
thread_local bool                     PluginAuditManager::m_has_last_violation   = false;
thread_local AuditViolation           PluginAuditManager::m_last_violation;
thread_local int                      g_event_loop_socket_permit = 0;
thread_local std::vector<PyObject*>   g_event_loop_bound_socks;

ScopedEventLoopSocketPermit::ScopedEventLoopSocketPermit() { ++g_event_loop_socket_permit; }

ScopedEventLoopSocketPermit::~ScopedEventLoopSocketPermit()
{
    if (g_event_loop_socket_permit > 0)
        --g_event_loop_socket_permit;
    if (g_event_loop_socket_permit == 0) {
        for (PyObject* sock : g_event_loop_bound_socks)
            Py_XDECREF(sock);
        g_event_loop_bound_socks.clear();
    }
}

bool ScopedEventLoopSocketPermit::active() { return g_event_loop_socket_permit > 0; }

ScopedPluginAuditContext::ScopedPluginAuditContext(const std::string& plugin_key, const std::string& capability_name)
    : m_plugin_key(plugin_key)
    , m_capability(capability_name)
    , m_previous_id(PluginAuditManager::instance().current_plugin())
    , m_previous_capability(PluginAuditManager::instance().current_capability())
    , m_previous_scoped_roots(PluginAuditManager::m_scoped_allowed_roots)
    , m_previous_root_frames(std::move(PluginAuditManager::m_root_frames))
{
    PluginAuditManager::instance().set_current_plugin(plugin_key);
    PluginAuditManager::instance().set_current_capability(capability_name);
    PluginAuditManager::m_scoped_allowed_roots.clear();
    PluginAuditManager::m_root_frames.clear();
}

ScopedPluginAuditContext::~ScopedPluginAuditContext()
{
    PluginAuditManager& mgr = PluginAuditManager::instance();

    // Let this scope's root frames go while it is still the current context, and as its own
    // plugin: the trampoline's denial path clears the key before the scope ends, and a finalizer
    // must never be judged as the outer plugin, or bypass the audit when there is none. A
    // finalizer may record a new root frame, so repeat until none is held.
    if (!PluginAuditManager::m_root_frames.empty()) {
        assert(PyGILState_Check());
        mgr.set_current_plugin(m_plugin_key);
        mgr.set_current_capability(m_capability);
        while (!PluginAuditManager::m_root_frames.empty()) {
            std::vector<PyObject*> frames = std::move(PluginAuditManager::m_root_frames);
            PluginAuditManager::m_root_frames.clear();
            mgr.release_frames(frames);
        }
    }

    mgr.set_current_plugin(m_previous_id);
    mgr.set_current_capability(m_previous_capability);
    PluginAuditManager::m_scoped_allowed_roots = std::move(m_previous_scoped_roots);
    PluginAuditManager::m_root_frames          = std::move(m_previous_root_frames);
}

// ---------------------------------------------------------------------------
// PluginAuditManager
// ---------------------------------------------------------------------------

PluginAuditManager& PluginAuditManager::instance()
{
    static PluginAuditManager mgr;
    return mgr;
}

void PluginAuditManager::set_current_plugin(const std::string& plugin_key) { m_current_plugin_key = plugin_key; }

std::string PluginAuditManager::current_plugin() const
{
    // In edge-plugin-host every thread belongs to the one plugin it hosts, including the ones the
    // plugin starts itself (they have no ScopedPluginAuditContext): their host calls and audited
    // events are the plugin's (3D Model Search posts its results from a worker thread).
    if (m_current_plugin_key.empty() && plugin_ipc::in_child_process())
        return plugin_ipc::helper_plugin_key();
    return m_current_plugin_key;
}

void PluginAuditManager::clear_current_plugin() { m_current_plugin_key.clear(); }

void PluginAuditManager::set_current_capability(const std::string& capability_name) { m_current_capability_name = capability_name; }

std::string PluginAuditManager::current_capability() const { return m_current_capability_name; }

void PluginAuditManager::clear_current_capability() { m_current_capability_name.clear(); }

void PluginAuditManager::add_global_allowed_root(const boost::filesystem::path& root, bool allow_write)
{
    if (root.empty())
        return;

    std::lock_guard<std::mutex> lock(m_mutex);
    m_global_allowed_roots.push_back({root, allow_write});
    BOOST_LOG_TRIVIAL(info) << "[AUDIT] Global allowed root: " << root.string() << " allow_write=" << allow_write;
}

void PluginAuditManager::add_scoped_allowed_root(const boost::filesystem::path& root, bool allow_write)
{
    if (root.empty())
        return;

    m_scoped_allowed_roots.push_back({root, allow_write});
    BOOST_LOG_TRIVIAL(info) << "[AUDIT] Scoped allowed root for plugin " << current_plugin() << ": " << root.string()
                            << " allow_write=" << allow_write;
}

void PluginAuditManager::pin_writes_to(const boost::filesystem::path& root, const std::string& reason)
{
    m_write_pin        = root;
    m_write_pin_reason = reason;
}

void PluginAuditManager::clear_write_pin()
{
    m_write_pin.clear();
    m_write_pin_reason.clear();
}

// ---------------------------------------------------------------------------
// Denied filenames
// ---------------------------------------------------------------------------

void PluginAuditManager::add_denied_filename(const std::string& filename)
{
    if (filename.empty())
        return;

    std::lock_guard<std::mutex> lock(m_mutex);
    m_denied_filenames.push_back(filename);
    BOOST_LOG_TRIVIAL(info) << "[AUDIT] Denied filename: " << filename;
}

std::vector<std::string> PluginAuditManager::default_denied_filenames()
{
    // AppConfig::config_path() picks .conf vs .ini on the USE_JSON_CONFIG ifdef and the app key
    // on its mode, and is a non-static member we cannot call without an instance. Denying all
    // four names is cheaper and more robust than replicating that; the two unused names cost one
    // string comparison each. Keep the plugin install-state sidecar and trust.json here too: they
    // control which packages load and which Run anyway overrides survive, and must remain
    // host-managed. Single-sourced so install_hook() and the tests seed from the same list and
    // cannot drift apart.
    return {
        SLIC3R_APP_KEY ".conf",     GCODEVIEWER_APP_KEY ".conf", SLIC3R_APP_KEY ".ini",
        GCODEVIEWER_APP_KEY ".ini", ".install_state.json",       "trust.json",
    };
}

bool PluginAuditManager::is_denied_filename(const boost::filesystem::path& candidate) const
{
    // Match on the base name alone, with no path resolution.  Traversal is handled for free,
    // because filename() of data_dir()/plugins/../OrcaSlicer.conf is already "OrcaSlicer.conf",
    // and the prefix rule covers the .bak/.tmp companions that hold the same secrets plus Windows
    // alternate data streams ("OrcaSlicer.conf:stream").  A plugin that launders a denied file
    // through a symlink, a hardlink, a subprocess, or a Windows 8.3 short name is out of scope
    // (see the design doc): this blocks direct access, not an actively evasive plugin.
    const std::string filename = candidate.filename().string();
    if (filename.empty())
        return false;

    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto& denied : m_denied_filenames) {
        if (boost::algorithm::istarts_with(filename, denied))
            return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Denied path keywords
// ---------------------------------------------------------------------------

void PluginAuditManager::add_denied_path_keyword(const std::string& keyword)
{
    if (keyword.empty())
        return;

    const std::string lower = ascii_lower(keyword);

    std::lock_guard<std::mutex> lock(m_mutex);
    m_denied_path_keywords.push_back(lower);
    BOOST_LOG_TRIVIAL(info) << "[AUDIT] Denied path keyword: " << lower;
}

std::vector<std::string> PluginAuditManager::default_denied_path_keywords()
{
    // Broad, categorical rules on top of the exact-name is_denied_filename registry: a plugin
    // must never be able to reach a secret, a certificate, or a configuration file just because
    // it happens to live inside an otherwise-allowed root (e.g. the bundled TLS client cert at
    // resources_dir()/cert/..., which would become reachable the moment resources_dir() is
    // granted as a read-only allowed root). Match as whole path components, not substrings, so
    // imports such as numpy/__config__.py and stdlib configparser.py remain usable. Inside
    // data_dir() they match below that root only; see is_denied_path_keyword().
    return {"secret", "secrets", "cert", "certs", "certificate", "certificates", "conf", "config"};
}

static bool has_denied_config_extension(std::string name)
{
    const size_t stream_pos = name.find(':');
    if (stream_pos != std::string::npos)
        name.erase(stream_pos);

    const boost::filesystem::path path(name);
    const std::string             extension = path.extension().string();
    return extension == ".conf" || extension == ".ini";
}

bool PluginAuditManager::is_denied_path_keyword(const boost::filesystem::path& candidate) const
{
    namespace fs = boost::filesystem;

    const fs::path canon = canonical_for_comparison(candidate);

    // The app's data folder can itself sit below a component named like one of the keywords
    // without being one: Flatpak keeps it under <home>/.var/app/<app-id>/config/OrcaSlicer, and
    // the sandbox's home layout is not ours to change.  A keyword above data_dir() therefore says
    // nothing about what a plugin may reach inside it, so inside data_dir() the keywords apply to
    // the suffix below data_dir() only.  Everywhere else -- resources_dir() with the bundled
    // certificates, a plugin's own folders, arbitrary files -- the whole path is still checked,
    // and so is a keyword under data_dir() itself.
    fs::path canonical_data_dir;
    if (!data_dir().empty())
        canonical_data_dir = canonical_for_comparison(data_dir());

    fs::path scope = canon;
    fs::path suffix;
    if (!canonical_data_dir.empty() && suffix_inside_root(canon, canonical_data_dir, suffix))
        scope = suffix;

    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_denied_path_keywords.empty())
        return false;

    for (const auto& component : scope) {
        const std::string name = ascii_lower(component.string());
        if (name.empty())
            continue;
        for (const auto& keyword : m_denied_path_keywords) {
            if (name == keyword || (keyword == "conf" && has_denied_config_extension(name)))
                return true;
        }
    }
    return false;
}

bool PluginAuditManager::is_ultranet_plugins_path(const boost::filesystem::path& candidate) const
{
    if (candidate.empty())
        return false;
    const std::string data = data_dir();
    if (data.empty())
        return false;

    boost::filesystem::path path = candidate;
    if (path.filename() == "*" || path.filename().empty())
        path = path.parent_path();
    if (path.empty())
        return false;

    const boost::filesystem::path ultranet = boost::filesystem::path(data) / "plugins";
    return is_ultranet_plugins_target(path, ultranet);
}

bool PluginAuditManager::is_denied_path(const boost::filesystem::path& candidate) const
{
    return is_denied_filename(candidate) || is_denied_path_keyword(candidate) || is_ultranet_plugins_path(candidate) ||
           is_secret_store_path(candidate);
}

std::vector<boost::filesystem::path> PluginAuditManager::secret_store_paths()
{
    namespace fs = boost::filesystem;
    std::vector<fs::path> out;
    const std::string     data = data_dir();
    if (!data.empty()) {
        const fs::path d(data);
        // "mcp": the MCP endpoint's bearer token and its inbox (Mcp/McpToken.hpp); whoever holds the
        // token drives EdgeSlicer's own window, the plugin switches included.
        for (const char* name :
             {"hub", "plugins", "plugin_host_acl", "go2rtc.yaml", "simplyprint_oauth.json", "FlashNetwork", "cameratools", "mcp"})
            out.push_back(d / name);
        // Packages of plugins that run without the sandbox (PluginPrivatePackages.hpp): what a sandboxed
        // plugin put there would run with the user's rights.
        out.push_back(d / "python" / "packages_private");
        out.push_back(d / "orca_plugins" / "trust.json");
        // Consented dependency locks (PluginDependencyLock): a plugin that could edit its own lock
        // would get other wheels installed outside the sandbox without a prompt.
        out.push_back(d / "orca_plugins" / "dependency_locks");
        for (const std::string& name : default_denied_filenames())
            if (!name.empty() && name.front() != '.' && name != "trust.json")
                out.push_back(d / name); // <app>.conf / .ini (and the G-code viewer's)
    }
    // Crash reports (sentry-native database), outside data_dir: SentryWrapper.cpp.
#ifdef _WIN32
    if (const char* local = boost::nowide::getenv("LOCALAPPDATA"); local != nullptr && *local != '\0')
        out.push_back(fs::path(local) / SLIC3R_APP_KEY);
#elif defined(__APPLE__)
    if (const char* home = boost::nowide::getenv("HOME"); home != nullptr && *home != '\0')
        out.push_back(fs::path(home) / "Library" / "Application Support" / SLIC3R_APP_KEY / "SentryData");
#endif
    // Files plugins hand over for the plate are copied here and checked (PluginImportStaging):
    // no plugin may read or change them, under any grant (on Windows the crash-report entry
    // above already covers %LOCALAPPDATA%/EdgeSlicer; macOS and Linux need this one).
    if (const fs::path imports = plugin_import::imports_root(); !imports.empty())
        out.push_back(imports);
    return out;
}

PluginAuditManager::PluginFolderReach PluginAuditManager::plugin_folder_reach(const boost::filesystem::path& candidate,
                                                                              const std::string&             plugin_key)
{
    namespace fs           = boost::filesystem;
    const std::string data = data_dir();
    if (data.empty() || candidate.empty())
        return PluginFolderReach::Any;
    fs::path path = candidate;
    if (path.filename() == "*" || path.filename().empty())
        path = path.parent_path();
    const fs::path plugins     = fs::path(data) / "orca_plugins";
    const fs::path plugin_data = plugins / PLUGIN_DATA_DIR;
    // The same comparison as for the secret stores: links resolved, any case on Windows.
    if (is_ultranet_plugins_target(path, plugin_data)) {
        fs::path own;
        try {
            if (!plugin_key.empty())
                own = PluginManager::instance().get_storage_dir(plugin_key);
        } catch (...) {
            // Not registered (being installed or removed): a local plugin's folder has its key's name.
            const fs::path name(plugin_key);
            if (name.has_filename() && !name.has_parent_path() && !name.has_root_path() && plugin_key != "." && plugin_key != "..")
                own = plugin_data / name;
        }
        return !own.empty() && is_inside_allowed_root(path, own) ? PluginFolderReach::Any : PluginFolderReach::NoAccess;
    }
    if (is_ultranet_plugins_target(path, plugins) || is_ultranet_plugins_target(path, fs::path(data) / "python"))
        return PluginFolderReach::NoWrite;
    return PluginFolderReach::Any;
}

bool PluginAuditManager::is_secret_store_path(const boost::filesystem::path& candidate) const
{
    if (candidate.empty())
        return false;
    boost::filesystem::path path = candidate;
    if (path.filename() == "*" || path.filename().empty())
        path = path.parent_path();
    if (path.empty())
        return false;
    for (const boost::filesystem::path& secret : secret_store_paths())
        if (is_ultranet_plugins_target(path, secret)) // "inside or equal", with the UltraNet rules
            return true;
    return false;
}

bool PluginAuditManager::grant_contains_secret_store(const boost::filesystem::path& root)
{
    if (root.empty())
        return false;
    boost::filesystem::path path = root;
    if (path.filename() == "*" || path.filename().empty())
        path = path.parent_path();
    if (path.empty())
        return false;
    for (const boost::filesystem::path& secret : secret_store_paths())
        if (is_ultranet_plugins_target(secret, path))
            return true;
    return false;
}

bool PluginAuditManager::grant_reaches_secret_store(const boost::filesystem::path& root)
{
    return PluginAuditManager::instance().is_secret_store_path(root) || grant_contains_secret_store(root);
}

// ---------------------------------------------------------------------------
// Policy checks
// ---------------------------------------------------------------------------

AuditDecision PluginAuditManager::check_path_access(const boost::filesystem::path& path, bool is_write)
{
    if (path.empty())
        return {true, ""};

    std::string plugin_key = current_plugin();
    if (plugin_key.empty())
        return {true, ""}; // not running inside a plugin context

    // Denied filenames/keywords are checked before the allowed roots.  The app config and the
    // cloud refresh token live directly inside data_dir(), which is a global allowed root, and
    // the bundled TLS client cert lives inside resources_dir(), a read-only global allowed
    // root, so a deny placed any lower would be unreachable.
    if (is_denied_filename(path)) {
        BOOST_LOG_TRIVIAL(warning) << "[AUDIT] block path=" << path.string() << " is_write=" << is_write << " plugin=" << plugin_key
                                   << " reason=denied filename";
        return {false, "denied filename"};
    }
    if (is_denied_path_keyword(path)) {
        BOOST_LOG_TRIVIAL(warning) << "[AUDIT] block path=" << path.string() << " is_write=" << is_write << " plugin=" << plugin_key
                                   << " reason=denied path keyword";
        return {false, "denied path keyword"};
    }
    if (is_ultranet_plugins_path(path)) {
        BOOST_LOG_TRIVIAL(warning) << "[AUDIT] block path=" << path.string() << " is_write=" << is_write << " plugin=" << plugin_key
                                   << " reason=denied ultranet path";
        return {false, "denied ultranet path"};
    }
    if (is_secret_store_path(path)) {
        BOOST_LOG_TRIVIAL(warning) << "[AUDIT] block path=" << path.string() << " is_write=" << is_write << " plugin=" << plugin_key
                                   << " reason=EdgeSlicer secret store";
        return {false, "denied secret store"};
    }

    namespace fs       = boost::filesystem;
    fs::path candidate = path;

    // Resolve relative paths against the current working directory
    if (candidate.is_relative()) {
        boost::system::error_code ec;
        fs::path                  absolute_candidate = fs::absolute(candidate, ec);
        if (!ec)
            candidate = absolute_candidate;
    }

    // Importing Python modules reads their source and may inspect package directories. These
    // reads are normal interpreter work, not plugin data access; keep the exemption read-only
    // and exclude third-party packages from the stdlib roots.
    if (!is_write && is_stdlib_path(candidate))
        return {true, ""};

    if (is_write && !m_write_pin.empty() && !is_inside_allowed_root(candidate, m_write_pin)) {
        const std::string reason = m_write_pin_reason.empty() ? std::string("outside allowed root") : m_write_pin_reason;
        BOOST_LOG_TRIVIAL(warning) << "[AUDIT] block path=" << candidate.string() << " is_write=1 plugin=" << plugin_key
                                   << " reason=" << reason;
        return {false, reason};
    }

    // A root that doesn't allow writes only matches a read-shaped request; a write/create/
    // delete-shaped one falls through to "outside allowed root" for that root even though the
    // path is physically inside it.
    for (const auto& root : m_scoped_allowed_roots) {
        if ((!is_write || root.allow_write) && is_inside_allowed_root(candidate, root.path)) {
            return {true, ""};
        }
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& root : m_global_allowed_roots) {
            if ((!is_write || root.allow_write) && is_inside_allowed_root(candidate, root.path)) {
                return {true, ""};
            }
        }
    }

    BOOST_LOG_TRIVIAL(warning) << "[AUDIT] block path=" << candidate.string() << " is_write=" << is_write << " plugin=" << plugin_key;
    return {false, "outside allowed root"};
}

AuditDecision PluginAuditManager::check_open(const std::string& path_str, const std::string& mode)
{
    const bool is_write = mode.find('w') != std::string::npos || mode.find('a') != std::string::npos ||
                          mode.find('+') != std::string::npos || mode.find('x') != std::string::npos;
    return check_path_access(boost::filesystem::path(path_str), is_write);
}

namespace {

// A complete sentence of its own, so a translator can place it independently of the request
// body. Informational only: a prompt never navigates to, or opens, the Plugins dialog.
void append_permission_dialog_tip(wxString& message)
{
    message += "\n\n";
    message += _L("Tip: You can review and change this plugin's saved permissions from Home > Plugins, using Permissions.");
}

// The preference affects only the explanatory tip, never the permission decision.
// Must run on the GUI thread.
// With `public_https` set, the dialog offers the "Allow all public HTTPS requests" checkbox and
// stores whether it was ticked (meaningful only for a Yes).
bool show_permission_dialog(PermissionMessage message, const wxString& title, bool* public_https = nullptr)
{
    auto*      config   = GUI::wxGetApp().app_config;
    const bool show_tip = config == nullptr || config->get("hide_plugin_permission_tip") != "1";
    if (show_tip)
        append_permission_dialog_tip(message.text);

    PermissionDialog dialog(message, title, show_tip, public_https != nullptr);
    const int        result = dialog.ShowModal();
    if (public_https != nullptr)
        *public_https = result == wxID_YES && dialog.public_https_ticked();
    if (show_tip && config != nullptr && (result == wxID_YES || result == wxID_NO) && dialog.get_checkbox_state()) {
        config->set("hide_plugin_permission_tip", "1");
        config->save();
    }
    return result == wxID_YES;
}

} // namespace

bool PluginAuditManager::request_network_permissions(const std::string& plugin_key, const std::vector<std::string>& urls)
{
    if (plugin_key.empty() || urls.empty())
        return true;

    // Reduce every request to scheme://host before comparing or persisting it, so a URL with a
    // path or query cannot create a second grant for the same host.
    PluginPermissions requested;
    for (const std::string& url : urls) {
        const std::string normalized = normalize_network_url(url);
        if (normalized.empty()) {
            BOOST_LOG_TRIVIAL(warning) << "[AUDIT] Invalid network permission request for plugin " << plugin_key << ": " << url;
            return false;
        }
        if (std::find(requested.network_http.begin(), requested.network_http.end(), normalized) == requested.network_http.end())
            requested.network_http.push_back(normalized);
    }

    // network_permission_matches() also applies the recorded host grant to raw socket events, so
    // one HTTP grant covers both event layers without prompting for each list separately.
    return request_permissions(plugin_key, requested);
}

// A grant stored by an audit prompt can change what an existing Plugins dialog shows. Post a
// refresh to the GUI thread: the grant may be persisted by a plugin-load or slicing worker, and
// neither the notification manager nor the webview is thread safe. Never creates, shows or raises
// the dialog; GUI_App checks the live pointer on the GUI thread, and the dialog clears that
// pointer from its destroy handler.
void post_permission_changed_notification(const std::string& plugin_key)
{
    if (wxTheApp == nullptr)
        return;

    GUI::GUI_App* app = &GUI::wxGetApp();
    if (app->is_closing())
        return;

    app->CallAfter([app, plugin_key]() {
        if (wxTheApp == nullptr || app->is_closing())
            return;
        app->notify_plugin_permissions_changed(plugin_key);
    });
}

void PluginAuditManager::report_violation(const AuditViolation& violation)
{
    m_last_violation       = violation;
    m_has_last_violation   = true;
    m_audit_denial_pending = true;

    BOOST_LOG_TRIVIAL(warning) << "[AUDIT BLOCKED] plugin=" << violation.plugin_key << " event=" << violation.event_name
                               << " reason=" << violation.reason;
}

bool PluginAuditManager::audit_denial_pending() const { return m_audit_denial_pending; }

void PluginAuditManager::clear_audit_denial() { m_audit_denial_pending = false; }

void PluginAuditManager::clear_last_violation()
{
    m_has_last_violation = false;
    m_last_violation     = AuditViolation{};
}

bool PluginAuditManager::last_violation(AuditViolation& violation) const
{
    if (!m_has_last_violation)
        return false;

    violation = m_last_violation;
    return true;
}

// ---------------------------------------------------------------------------
// The C-level audit hook
// ---------------------------------------------------------------------------

namespace PluginAuditDetail {

PyObject* tuple_item(PyObject* args, Py_ssize_t index)
{
    if (!args || !PyTuple_Check(args) || index < 0 || index >= PyTuple_GET_SIZE(args))
        return nullptr;
    return PyTuple_GET_ITEM(args, index);
}

std::string python_unicode(PyObject* object)
{
    if (!object || !PyUnicode_Check(object))
        return {};
    const char* text = PyUnicode_AsUTF8(object);
    if (!text) {
        PyErr_Clear();
        return {};
    }
    return text;
}

// Converts a str/bytes leaf to text, clearing a failed conversion. Returns false when `object` is
// neither str nor bytes, so callers can apply their own fallback.
bool python_text(PyObject* object, std::string& out)
{
    if (PyUnicode_Check(object)) {
        out = python_unicode(object);
        return true;
    }
    if (PyBytes_Check(object)) {
        const char* value = PyBytes_AsString(object);
        if (!value) {
            PyErr_Clear();
            out.clear();
            return true;
        }
        out = value;
        return true;
    }
    return false;
}

std::string python_path(PyObject* object)
{
    if (!object)
        return {};

    PyObject* path_object = PyOS_FSPath(object);
    if (!path_object) {
        PyErr_Clear();
        return {};
    }

    std::string result;
    python_text(path_object, result);
    Py_DECREF(path_object);
    return result;
}

// Host-owned asyncio loop construction. POSIX: socketpair → socket.__new__ only.
// Windows SelectorEventLoop emulates socketpair with a TCP bind+connect; those extra
// relaxations are Windows-only and live only while ScopedEventLoopSocketPermit is
// active. This does not grant network, and it does not survive the permit's destructor.
bool parse_sock_address(PyObject* address, std::string& host, long& port)
{
    if (address == nullptr || address == Py_None)
        return false;
    if (!PyTuple_Check(address) && !PyList_Check(address))
        return false;
    const Py_ssize_t n = PySequence_Size(address);
    if (n < 2) {
        if (n < 0)
            PyErr_Clear();
        return false;
    }
    PyObject* host_obj = PySequence_GetItem(address, 0);
    PyObject* port_obj = PySequence_GetItem(address, 1);
    if (host_obj == nullptr || port_obj == nullptr) {
        Py_XDECREF(host_obj);
        Py_XDECREF(port_obj);
        PyErr_Clear();
        return false;
    }
    const bool host_ok = python_text(host_obj, host);
    port               = PyLong_AsLong(port_obj);
    const bool port_ok = port != -1 || !PyErr_Occurred();
    if (PyErr_Occurred())
        PyErr_Clear();
    Py_DECREF(host_obj);
    Py_DECREF(port_obj);
    return host_ok && port_ok;
}

bool event_loop_permit_allows(const std::string& event_name, PyObject* args)
{
    if (event_name == "socket.__new__") {
#ifdef _WIN32
        PyObject* family_obj = tuple_item(args, 1);
        PyObject* type_obj   = tuple_item(args, 2);
        if (family_obj == nullptr || type_obj == nullptr || !PyLong_Check(family_obj) || !PyLong_Check(type_obj))
            return false;
        const long family = PyLong_AsLong(family_obj);
        const long type   = PyLong_AsLong(type_obj);
        if (PyErr_Occurred()) {
            PyErr_Clear();
            return false;
        }
        constexpr long k_af_inet  = 2;
        constexpr long k_af_inet6 = 23; // Windows AF_INET6
        constexpr long k_stream   = 1;  // SOCK_STREAM
        return (family == k_af_inet || family == k_af_inet6) && type == k_stream;
#else
        (void) args;
        return true;
#endif
    }
#ifndef _WIN32
    (void) args;
    return false;
#else
    if (event_name != "socket.bind" && event_name != "socket.connect")
        return false;
    PyObject*   address = tuple_item(args, 1);
    std::string host;
    long        port = -1;
    if (!parse_sock_address(address, host, port))
        return false;
    if (event_name == "socket.bind") {
        if ((host != "127.0.0.1" && host != "::1") || port != 0)
            return false;
        PyObject* sock = tuple_item(args, 0);
        if (sock == nullptr)
            return false;
        Py_INCREF(sock);
        g_event_loop_bound_socks.push_back(sock);
        return true;
    }
    for (PyObject* sock : g_event_loop_bound_socks) {
        PyObject* name = PyObject_CallMethod(sock, "getsockname", nullptr);
        if (name == nullptr) {
            PyErr_Clear();
            continue;
        }
        std::string bound_host;
        long        bound_port = -1;
        const bool  ok         = parse_sock_address(name, bound_host, bound_port);
        Py_DECREF(name);
        if (ok && bound_host == host && bound_port == port)
            return true;
    }
    return false;
#endif
}

std::string python_str(PyObject* object)
{
    if (!object)
        return {};

    PyObject* str_object = PyObject_Str(object);
    if (!str_object) {
        PyErr_Clear();
        return {};
    }

    const std::string result = python_unicode(str_object);
    Py_DECREF(str_object);
    return result;
}

// The interpreter's stdlib folders, and the site-packages folders inside them that hold
// third-party code, both resolved. Set by install_hook(); like the verdict cache below, only
// touched while the GIL is held.
static std::vector<boost::filesystem::path>  s_stdlib_dirs;
static std::vector<boost::filesystem::path>  s_site_package_dirs;
static std::unordered_map<std::string, bool> s_stdlib_file_verdicts; // co_filename -> is stdlib

void collect_stdlib_dirs()
{
    s_stdlib_dirs.clear();
    s_site_package_dirs.clear();
    s_stdlib_file_verdicts.clear();

    PyObject* sysconfig = PyImport_ImportModule("sysconfig");
    PyObject* paths     = sysconfig ? PyObject_CallMethod(sysconfig, "get_paths", nullptr) : nullptr;
    if (paths && PyDict_Check(paths)) {
        const auto collect = [paths](const char* key, std::vector<boost::filesystem::path>& out) {
            const std::string dir = python_unicode(PyDict_GetItemString(paths, key)); // borrowed
            if (dir.empty())
                return;
            boost::system::error_code     ec;
            const boost::filesystem::path resolved = boost::filesystem::weakly_canonical(dir, ec);
            out.push_back(ec ? boost::filesystem::path(dir) : resolved);
        };
        collect("stdlib", s_stdlib_dirs);
        collect("platstdlib", s_stdlib_dirs);
        collect("purelib", s_site_package_dirs);
        collect("platlib", s_site_package_dirs);
    }
    Py_XDECREF(paths);
    Py_XDECREF(sysconfig);
    if (PyErr_Occurred()) {
        PyErr_Clear();
        BOOST_LOG_TRIVIAL(error) << "[AUDIT] Failed to read the stdlib folders from sysconfig";
    }
}

bool is_stdlib_frame(PyObject* frame)
{
    PyCodeObject*     code     = PyFrame_GetCode(reinterpret_cast<PyFrameObject*>(frame)); // new reference
    const std::string filename = python_unicode(code->co_filename);
    Py_DECREF(code);
    return PluginAuditManager::is_stdlib_file(filename);
}

// The frames on this thread's Python stack, innermost first. The pointers stay valid while the
// caller runs, because a running activation keeps its frame object alive.
std::vector<PyObject*> stack_frames()
{
    std::vector<PyObject*> frames;
    PyFrameObject*         frame = PyEval_GetFrame(); // borrowed reference
    Py_XINCREF(frame);                                // normalize to an owned reference for the loop below
    while (frame) {
        frames.push_back(reinterpret_cast<PyObject*>(frame));
        PyFrameObject* back = PyFrame_GetBack(frame); // new reference, or nullptr at the top of the stack
        Py_DECREF(frame);
        frame = back;
    }
    return frames;
}

// Moves the held root frames whose operation has returned from `held` to `dropped`. A suspended
// generator's frame (os.walk between two items) is off the stack, but its operation resumes, so
// it stays held until the scope ends.
void take_returned_frames(std::vector<PyObject*>& held, std::vector<PyObject*>& dropped)
{
    if (held.empty())
        return;

    const std::vector<PyObject*> stack   = stack_frames();
    const auto                   running = [&stack](PyObject* frame) {
        if (std::find(stack.begin(), stack.end(), frame) != stack.end())
            return true;
        // NULL once the generator has finished or been deleted: its frame then owns its own data.
        PyObject*  generator = PyFrame_GetGenerator(reinterpret_cast<PyFrameObject*>(frame)); // new reference
        const bool suspended = generator != nullptr;
        Py_XDECREF(generator);
        return suspended;
    };
    const auto returned = std::stable_partition(held.begin(), held.end(), running);
    dropped.insert(dropped.end(), returned, held.end());
    held.erase(returned, held.end());
}

static const std::unordered_set<std::string> two_path_fs_events{
    "os.rename",       "os.link",         "os.symlink",  "shutil.copyfile",       "shutil.copytree",
    "shutil.copymode", "shutil.copystat", "shutil.move", "shutil.unpack_archive", "_winapi.CreateJunction",
};

static const std::unordered_map<std::string, std::vector<Py_ssize_t>> audit_target_arg_indices{
    {"http.client.connect", {1}},
    {"urllib.Request", {0}},

    {"socket.connect", {1}},
    {"socket.bind", {1}},
    {"socket.getaddrinfo", {0}},
    {"socket.gethostbyname", {0}},
    {"socket.gethostbyaddr", {0}},
    {"socket.getnameinfo", {0}},
    {"socket.getservbyname", {0}},
    {"socket.getservbyport", {0}},
    {"socket.sendto", {1}},
    {"socket.sendmsg", {1}},

    {"os.system", {0}},
    {"subprocess.Popen", {1, 0}},
    {"os.posix_spawn", {1, 0}},
    {"os.spawn", {2, 1}},
    {"os.startfile", {0}},
    {"os.startfile/2", {0}},
    {"pty.spawn", {0}},
    {"_winapi.CreateProcess", {1, 0}},
    {"_posixsubprocess.fork_exec", {0}},
    {"os.exec", {0}},
};

AuditEventCategory open_category(PyObject* args)
{
    const std::string mode = python_unicode(tuple_item(args, 1));
    if (!mode.empty() && mode.find_first_of("wax+") == std::string::npos)
        return AuditEventCategory::FsRead;
    return AuditEventCategory::FsReadWrite;
}

std::vector<std::string> audit_targets(const std::string& event_name, AuditEventCategory category, PyObject* args)
{
    std::vector<std::string> targets;

    switch (category) {
    case AuditEventCategory::FsRead:
    case AuditEventCategory::FsReadWrite:
    case AuditEventCategory::FsCreate:
    case AuditEventCategory::FsDelete: {
        const Py_ssize_t path_count = two_path_fs_events.count(event_name) ? 2 : 1;
        for (Py_ssize_t index = 0; index < path_count; ++index) {
            const std::string path = python_path(tuple_item(args, index));
            if (!path.empty())
                targets.push_back(path);
        }
        return targets;
    }
    case AuditEventCategory::Threading:
        // Thread creation exposes no user-supplied target. Use a fixed sentinel so the grant
        // persists per plugin: the permission list matches targets by exact string, and the
        // started function's repr embeds an address that changes every run.
        targets.emplace_back(kThreadPermissionTarget);
        return targets;
    default: break;
    }

    const auto it = audit_target_arg_indices.find(event_name);
    if (it != audit_target_arg_indices.end()) {
        for (const Py_ssize_t index : it->second) {
            // None is an argument left out (sendmsg without an address), not a target named "None".
            PyObject* const item = tuple_item(args, index);
            if (item == Py_None)
                continue;
            std::string value = python_str(item);
            if (!value.empty()) {
                targets.push_back(std::move(value));
                break;
            }
        }
    }

    return targets;
}

// The saved list that grants an event: its category's target list, or the event-grant list for
// an event with no target. Kept apart, so that no grant doubles as a target of the same name (an
// os.fork grant is not an os.exec of a command named "os.fork").
std::vector<std::string>* permission_list_for(AuditEventCategory category, bool by_event, PluginPermissions& permissions)
{
    if (by_event)
        return &permissions.events;

    switch (category) {
    case AuditEventCategory::FsRead: return &permissions.fs_read;
    case AuditEventCategory::FsReadWrite: return &permissions.fs_readwrite;
    case AuditEventCategory::Http: return &permissions.network_http;
    case AuditEventCategory::Socket: return &permissions.network_socket;
    case AuditEventCategory::ProcessCreate: return &permissions.process;
    case AuditEventCategory::ProcessReplace: return &permissions.process;
    // Threading is a boolean rather than a target list; decide_audited_event and persist_grant
    // handle it directly.
    case AuditEventCategory::Threading: return nullptr;
    default: return nullptr;
    }
}

// An event with no target is granted by its effective category and name, e.g. "FsRead:open"
// for a read of a file descriptor, which does not grant a write of one ("FsReadWrite:open").
std::string event_grant_key(AuditEventCategory category, const std::string& event_name)
{
    return std::string(category_name(category)) + ":" + event_name;
}

// The directory named by a directory-tree grant, i.e. "<dir>/*". "*" is the only wildcard, and
// only as the grant's final path component; any other "*" is an ordinary character, so a grant
// can never widen into a pattern the plugin did not spell out. Returns false for a grant that is
// not a tree grant.
bool tree_grant_root(const std::string& grant, boost::filesystem::path& root)
{
    if (grant.size() < 2 || grant.back() != '*' || grant.find('*') != grant.size() - 1)
        return false;

    const boost::filesystem::path path(grant);
    if (path.filename() != "*")
        return false;

    const boost::filesystem::path parent = path.parent_path();
    if (parent.empty())
        return false;

    // Never resolve ".." here: a grant shown to the user as "/a/../*" must not silently become
    // the root or another ancestor. Without a wildcard the string still matches verbatim.
    for (const boost::filesystem::path& component : parent) {
        if (component == "..")
            return false;
    }

    // Rebuild from the components so "." and duplicate separators do not affect the canonical
    // comparison below.
    boost::filesystem::path normalized;
    for (const boost::filesystem::path& component : parent.lexically_normal()) {
        if (!component.empty())
            normalized /= component;
    }
    root = std::move(normalized);
    return !root.empty();
}

// The grant to display and store for a permission request: a recognized tree grant is resolved
// against the working directory when the request is made, so a relative "<dir>/*" names the
// directory it actually covers. Grants that are already absolute, exact (non-tree) grants, and
// the non-filesystem buckets are returned unchanged: re-rendering them would change the string
// the user approved, and an exact grant is matched by path equivalence (see exact_grant_covers)
// rather than by that spelling alone.
std::string absolute_tree_grant(const std::string& grant)
{
    boost::filesystem::path root;
    if (!tree_grant_root(grant, root) || root.is_absolute())
        return grant;

    boost::system::error_code     ec;
    const boost::filesystem::path absolute_root = boost::filesystem::absolute(root, ec);
    if (ec || !absolute_root.is_absolute())
        return grant;

    return (absolute_root.lexically_normal() / "*").string();
}

// True when an exact (non-tree) grant names the same file as `target`. A verbatim match is
// accepted first, unchanged. Otherwise an absolute grant is compared with the target's canonical
// path: "." / ".." and repeated separators are resolved, a relative target is resolved against
// the current working directory, and symlinks are followed on both sides. The grant is therefore
// treated as naming the file rather than the exact spelling the user approved, so another path or
// a symlink alias reaching that file matches too; that is a deliberate slight broadening of an
// exact grant. A link to a different file, a sibling, or a lookalike name still does not match:
// the comparison is full path equality, not containment, so an exact grant never becomes a tree
// grant.
//
// The grant must be absolute. A relative grant only matches verbatim: which directory it names
// depends on the working directory at check time, which a plugin can steer with os.chdir().
//
// Canonicalization errors fail closed instead of falling back to lexical normalization, which
// could equate different files across unresolved symlinks and "..". A target whose final
// component is a dangling symlink is not matched by equivalence, and neither is a grant ending in
// one. Windows compares case-insensitively and accepts either separator; POSIX stays
// case-sensitive and treats "\" as an ordinary name character. Hardlinks, 8.3 short names and
// extended-length paths remain distinct paths.
bool exact_grant_covers(const std::string& grant, const std::string& target)
{
    if (grant == target)
        return true;

    namespace fs = boost::filesystem;

    const fs::path grant_path(grant);
    if (!grant_path.is_absolute())
        return false;

    boost::system::error_code ec;
    const fs::path            target_path(target);
    const fs::path            absolute_target = target_path.is_absolute() ? target_path : fs::absolute(target_path, ec);
    if (ec || !absolute_target.is_absolute())
        return false;

    // Check the spelled path as well as its canonical form: a trailing separator can hide a
    // dangling final link from the spelled form, and weakly_canonical() may either leave such a
    // link as the path's tail or resolve it to the missing name.
    if (ends_in_dangling_symlink(grant_path) || ends_in_dangling_symlink(absolute_target))
        return false;

    const fs::path canonical_grant = fs::weakly_canonical(grant_path, ec);
    if (ec || !canonical_grant.is_absolute() || ends_in_dangling_symlink(canonical_grant))
        return false;

    const fs::path canonical_target = fs::weakly_canonical(absolute_target, ec);
    if (ec || !canonical_target.is_absolute() || ends_in_dangling_symlink(canonical_target))
        return false;

    return same_canonical_path(canonical_grant, canonical_target);
}

// True when a filesystem grant covers a target: the exact string, an equivalent spelling of the
// same file for an exact grant, or -- for a tree grant -- the granted folder itself and every path
// beneath it, at any depth. Components are compared one by one, so "/root/*" covers "/root/a/b" but
// not "/root-other/file". A tree grant's root must be absolute; a relative root never authorizes,
// because the directory it names depends on the process working directory. That applies to an
// exact spelling of the entry too: "foo/*" must not match the relative target "foo/*", which is
// still a plugin-chosen path.
//
// A tree grant and its target are both canonicalized before the comparison, so a symlink inside
// the granted folder cannot launder access to a path outside it, and a grant rooted at a symlink
// applies to the symlink's target. weakly_canonical keeps a write target whose tail does not
// exist yet matchable: it canonicalizes the existing prefix and appends the rest lexically. A
// dangling final symlink is not covered at all: containment fails closed, because a write through
// it would land at its target rather than at the granted path.
//
// An exact grant keeps its verbatim match -- legacy entries behave as before -- and additionally
// matches an equivalent spelling of the one file it names; see exact_grant_covers().
bool fs_grant_covers(const std::string& grant, const std::string& target)
{
    if (target.empty())
        return false;

    boost::filesystem::path root;
    if (!tree_grant_root(grant, root))
        return exact_grant_covers(grant, target);

    // A relative root names whatever directory the process happens to be in, which differs
    // between runs and which a plugin could otherwise steer. Fail closed for the whole entry,
    // exact match included.
    if (!root.is_absolute())
        return false;

    return grant == target || is_inside_allowed_root(boost::filesystem::path(target), root);
}

// True when `granted` already covers `target`. Only the filesystem buckets accept a tree grant,
// and their exact entries may name the target file by an equivalent path spelling: an event
// grant ("FsRead:open") and the non-filesystem buckets (URLs, socket addresses, commands) are
// matched verbatim, as before.
bool has_permission(AuditEventCategory category, bool by_event, const std::vector<std::string>& granted, const std::string& target)
{
    const bool fs_bucket = !by_event && (category == AuditEventCategory::FsRead || category == AuditEventCategory::FsReadWrite);
    for (const auto& grant : granted) {
        // fs_grant_covers also owns the exact match, so that a relative tree entry cannot match
        // by spelling alone.
        if (fs_bucket ? fs_grant_covers(grant, target) : grant == target)
            return true;
    }
    return false;
}

// A declared or previously approved network grant may live in either network list: an HTTP grant
// covers the sockets the same request opens, and a raw socket grant covers a later HTTP call to
// the same host.
bool has_network_permission(const PluginPermissions& permissions, const std::string& target)
{
    return PluginAuditManager::network_permission_matches(permissions.network_http, target) ||
           PluginAuditManager::network_permission_matches(permissions.network_socket, target);
}

// A targetless network event names no host the grant could be matched against: http.client.send
// writes to a connection that was already opened. Any recorded network grant covers it, the
// public-HTTPS grant included: the connection itself was judged when it was opened.
bool has_any_network_permission(const PluginPermissions& permissions)
{
    return !permissions.network_http.empty() || !permissions.network_socket.empty() || permissions.network_public_https;
}

// A sandbox plugin may not have a sidecar yet. Seed the small amount of install metadata the
// writer needs so clicking Yes still creates the JSON file.
void seed_install_metadata(const PluginDescriptor& descriptor, PluginInstallState& state)
{
    if (!state.plugin_name.empty())
        return;

    state.installed_from    = descriptor.is_cloud_plugin() ? "cloud" : "local";
    state.installed_version = !descriptor.installed_version.empty() ? descriptor.installed_version : descriptor.version;
    state.plugin_name       = descriptor.name;
    state.cloud_uuid        = descriptor.cloud_uuid();
    state.enabled           = true;
}

// Serialize the sidecar read-modify-write against every other writer. The lock is taken before
// the descriptor lookup, keeping the shared install-state -> PluginManager::m_mutex order.
bool persist_permission(const std::string& plugin_key, AuditEventCategory category, bool by_event, const std::string& target)
{
    std::lock_guard<std::mutex> state_lock(install_state_mutex());

    PluginDescriptor descriptor;
    if (!PluginManager::instance().try_get_plugin_descriptor(plugin_key, descriptor) || descriptor.plugin_root.empty())
        return false;

    const boost::filesystem::path root(descriptor.plugin_root);
    PluginInstallState            state;
    // A missing sidecar is a discovered plugin that has not been given one yet: seed it below. An
    // existing sidecar that cannot be read must not be replaced, or its grants would be lost.
    if (read_install_state_status(root, state) == InstallStateReadStatus::Unreadable)
        return false;
    seed_install_metadata(descriptor, state);

    std::vector<std::string>* permission_list = permission_list_for(category, by_event, state.permissions);
    if (!permission_list)
        return false;

    if (!has_permission(category, by_event, *permission_list, target))
        permission_list->push_back(target);
    return write_install_state(root, state);
}

// Threading and "all public HTTPS" are boolean grants, so they have no target list to append to.
bool persist_boolean_grant(const std::string& plugin_key, bool PluginPermissions::*grant)
{
    std::lock_guard<std::mutex> state_lock(install_state_mutex());

    PluginDescriptor descriptor;
    if (!PluginManager::instance().try_get_plugin_descriptor(plugin_key, descriptor) || descriptor.plugin_root.empty())
        return false;

    const boost::filesystem::path root(descriptor.plugin_root);
    PluginInstallState            state;
    // Same rule as persist_permission: seed a missing sidecar, never replace an unreadable one.
    if (read_install_state_status(root, state) == InstallStateReadStatus::Unreadable)
        return false;
    seed_install_metadata(descriptor, state);
    state.permissions.*grant = true;
    return write_install_state(root, state);
}

int report_denied(PluginAuditManager& mgr, const std::string& event_name, const AuditDecision& decision, const std::string& target = {})
{
    AuditViolation violation;
    violation.plugin_key = mgr.current_plugin();
    violation.event_name = event_name;
    violation.reason     = decision.reason;
    mgr.report_violation(violation);

    std::string message = "Plugin attempted audited operation \"" + event_name + "\" without permission";
    if (!decision.reason.empty())
        message += ": " + decision.reason;
    if (!target.empty())
        message += ": " + target;

    PyErr_SetString(PyExc_PermissionError, message.c_str());
    return -1;
}

wxString audit_message(
    AuditEventCategory category, const wxString& plugin_name, const wxString& event_name, const wxString& target_list, size_t target_count)
{
    if (target_list.IsEmpty())
        return wxString::Format(_L("Plugin \"%s\" is requesting permission for the Python audit event \"%s\".\n\n"
                                   "This operation does not expose a target the audit hook can display."),
                                plugin_name, event_name);

    switch (category) {
    case AuditEventCategory::FsRead:
        return wxString::Format(_L_PLURAL("Plugin \"%s\" is requesting to read the following file:\n%s",
                                          "Plugin \"%s\" is requesting to read the following files:\n%s", target_count),
                                plugin_name, target_list);
    case AuditEventCategory::FsReadWrite:
        return wxString::Format(_L_PLURAL("Plugin \"%s\" is requesting to read/write the following file:\n%s",
                                          "Plugin \"%s\" is requesting to read/write the following files:\n%s", target_count),
                                plugin_name, target_list);
    // Creating and deleting have no persistent grant list, so the inline prompt says a Yes covers
    // this operation only. Off the main thread they use the informational denial instead. The
    // sentence is part of each msgid rather than appended: a translator must be able to reorder
    // it inside the message.
    case AuditEventCategory::FsCreate:
        return wxString::Format(_L_PLURAL("Plugin \"%s\" is requesting to create the following file:\n%s\n\n"
                                          "This approval applies only to this operation and is not remembered.",
                                          "Plugin \"%s\" is requesting to create the following files:\n%s\n\n"
                                          "This approval applies only to this operation and is not remembered.",
                                          target_count),
                                plugin_name, target_list);
    case AuditEventCategory::FsDelete:
        return wxString::Format(_L_PLURAL("Plugin \"%s\" is requesting to delete the following file:\n%s\n\n"
                                          "This approval applies only to this operation and is not remembered.",
                                          "Plugin \"%s\" is requesting to delete the following files:\n%s\n\n"
                                          "This approval applies only to this operation and is not remembered.",
                                          target_count),
                                plugin_name, target_list);
    case AuditEventCategory::Http:
        return wxString::Format(_L("Plugin \"%s\" is requesting network access to:\n%s\n\n"
                                   "Approval covers HTTP or HTTPS access and raw network connections to the listed hosts. "
                                   "It does not restrict ports. A URL with a path, query or port is covered only for that "
                                   "exact URL."),
                                plugin_name, target_list);
    case AuditEventCategory::Socket:
        return wxString::Format(_L("Plugin \"%s\" is requesting network access to:\n%s\n\n"
                                   "Approval covers raw network connections to the listed hosts. It does not restrict ports."),
                                plugin_name, target_list);
    case AuditEventCategory::ProcessCreate:
        return wxString::Format(_L_PLURAL("Plugin \"%s\" is requesting to run the following command:\n%s",
                                          "Plugin \"%s\" is requesting to run the following commands:\n%s", target_count),
                                plugin_name, target_list);
    case AuditEventCategory::Threading:
        return wxString::Format(_L("Plugin \"%s\" is requesting permission to create a thread."), plugin_name);
    case AuditEventCategory::ProcessReplace:
        return wxString::Format(_L("Plugin \"%s\" is requesting to replace the running application with:\n%s"), plugin_name, target_list);
    default:
        return wxString::Format(_L("Plugin \"%s\" is requesting permission for the Python audit event \"%s\"."), plugin_name, event_name);
    }
}

// Format with a placeholder first so translated messages can put the target list anywhere.
PermissionMessage formatted_audit_message(
    AuditEventCategory category, const wxString& plugin_name, const wxString& event_name, const wxString& targets, size_t count)
{
    if (targets.empty())
        return {audit_message(category, plugin_name, event_name, targets, count), {}};

    wxString marker = "__ORCA_PERMISSION_TARGETS__";
    while (plugin_name.Contains(marker) || event_name.Contains(marker) || targets.Contains(marker))
        marker += "_";
    PermissionMessage message{audit_message(category, plugin_name, event_name, marker, count), {}};
    const size_t      pos = message.text.find(marker);
    if (pos != wxString::npos) {
        message.text.replace(pos, marker.length(), targets);
        message.targets.emplace_back(pos, targets.length());
    }
    return message;
}

// The "Allow all public HTTPS requests for this plugin" checkbox is offered on a network prompt
// that names a host (owner 2026-12-03).
bool offers_public_https(AuditEventCategory category, const std::vector<std::string>& shown)
{
    return is_network_category(category) && !shown.empty();
}

// Builds and shows the modal permission prompt. Must run on the GUI thread. With `public_https`
// set (a network prompt with a host), the checkbox is offered and whether a Yes ticked it is
// stored there.
bool prompt_for_targets(AuditEventCategory              category,
                        const std::string&              plugin_name,
                        const std::string&              event_name,
                        const std::vector<std::string>& unresolved,
                        bool*                           public_https = nullptr)
{
    wxString target_list;
    for (const auto& target : unresolved)
        target_list += wxString::FromUTF8(target.c_str()) + "\n";

    PermissionMessage message = formatted_audit_message(category, wxString::FromUTF8(plugin_name.c_str()),
                                                        wxString::FromUTF8(event_name.c_str()), target_list, unresolved.size());
    return show_permission_dialog(message, _L("Plugin permission request"), public_https);
}

// Shows a prompt whose body may cover several permission buckets. Must run on the GUI thread.
bool prompt_for_permission_message(const PermissionMessage& message) { return show_permission_dialog(message, _L("Plugin permissions")); }

// Builds the informational message shown when an off-main-thread create/delete event is denied.
// There is no Yes/No choice: that path cannot grant create/delete permission, so the dialog must
// not imply that approving it would make a later attempt succeed.
wxString permission_denied_message(AuditEventCategory category,
                                   const wxString&    plugin_name,
                                   const wxString&    target_list,
                                   size_t             target_count)
{
    if (target_list.IsEmpty())
        return wxString::Format(
            _L("Plugin \"%s\" tried to perform a file operation that requires permission.\n\n"
               "The operation was denied. Use an allowed location or enable Full access for this plugin if you trust it."),
            plugin_name);

    switch (category) {
    case AuditEventCategory::FsCreate:
        return wxString::Format(
            _L_PLURAL("Plugin \"%s\" tried to create the following file:\n%s\n\n"
                      "The operation was denied. Use an allowed location or enable Full access for this plugin if you trust it.",
                      "Plugin \"%s\" tried to create the following files:\n%s\n\n"
                      "The operation was denied. Use an allowed location or enable Full access for this plugin if you trust it.",
                      target_count),
            plugin_name, target_list);
    case AuditEventCategory::FsDelete:
        return wxString::Format(
            _L_PLURAL("Plugin \"%s\" tried to delete the following file:\n%s\n\n"
                      "The operation was denied. Use an allowed location or enable Full access for this plugin if you trust it.",
                      "Plugin \"%s\" tried to delete the following files:\n%s\n\n"
                      "The operation was denied. Use an allowed location or enable Full access for this plugin if you trust it.",
                      target_count),
            plugin_name, target_list);
    default:
        return wxString::Format(
            _L("Plugin \"%s\" tried to perform a file operation that requires permission.\n\n"
               "The operation was denied. Use an allowed location or enable Full access for this plugin if you trust it."),
            plugin_name);
    }
}

// Shows the informational denial for a create/delete event whose prompt had to be handled off the
// main thread. Must run on the GUI thread.
void show_permission_denied_dialog(AuditEventCategory category, const std::string& plugin_name, const std::vector<std::string>& targets)
{
    wxString target_list;
    for (const auto& target : targets)
        target_list += wxString::FromUTF8(target.c_str()) + "\n";

    const wxString message = permission_denied_message(category, wxString::FromUTF8(plugin_name.c_str()), target_list, targets.size());
    GUI::MessageDialog(nullptr, message, _L("Plugin operation denied"), wxOK | wxICON_WARNING).ShowModal();
}

// Records a grant in the plugin's sidecar so it is not asked again. Each persist helper re-reads
// the sidecar under the shared lock, because the async prompt outlives the caller's copy of it.
// Returns true when at least one write succeeded, and only then notifies an existing Plugins
// dialog: a failed write leaves its Permissions tab accurate as it stands.
bool persist_grant(const std::string& plugin_key, AuditEventCategory category, bool by_event, const std::vector<std::string>& keys)
{
    bool persisted = false;
    if (category == AuditEventCategory::Threading) {
        persisted = persist_boolean_grant(plugin_key, &PluginPermissions::threading);
    } else {
        for (const auto& key : keys) {
            if (persist_permission(plugin_key, category, by_event, key))
                persisted = true;
        }
    }

    if (persisted)
        post_permission_changed_notification(plugin_key);
    return persisted;
}

// Saves the "all public HTTPS" grant ticked on a prompt the user said Yes to.
void persist_public_https_grant(const std::string& plugin_key)
{
    BOOST_LOG_TRIVIAL(info) << "[AUDIT] plugin=" << plugin_key << " allowed all public HTTPS requests";
    if (persist_boolean_grant(plugin_key, &PluginPermissions::network_public_https))
        post_permission_changed_notification(plugin_key);
}

static PluginAuditManager::PermissionPrompt        s_permission_prompt_for_testing;
static PluginAuditManager::PermissionMessagePrompt s_permission_message_prompt_for_testing;
static PluginAuditManager::FullAccessPrompt        s_full_access_prompt_for_testing;
static std::atomic<bool>                           s_public_https_ticked_for_testing{false};

// The testing prompt's stand-in for the checkbox: a Yes on a prompt that offers it saves the grant.
bool testing_prompt_ticks_public_https(AuditEventCategory category, const std::vector<std::string>& shown)
{
    return s_public_https_ticked_for_testing.load() && offers_public_https(category, shown);
}

static const char* audit_category_name(AuditEventCategory category)
{
    switch (category) {
    case AuditEventCategory::FsRead: return "FsRead";
    case AuditEventCategory::FsReadWrite: return "FsReadWrite";
    case AuditEventCategory::FsCreate: return "FsCreate";
    case AuditEventCategory::FsDelete: return "FsDelete";
    case AuditEventCategory::Http: return "Http";
    case AuditEventCategory::Socket: return "Socket";
    case AuditEventCategory::ProcessCreate: return "ProcessCreate";
    case AuditEventCategory::ProcessReplace: return "ProcessReplace";
    case AuditEventCategory::Threading: return "Threading";
    default: return "None";
    }
}

// Asks the user to grant an audited event, returning true when they approve an inline prompt.
// `keys` are what a Yes saves: the unresolved targets, or the event-grant key when the event has
// no target (by_event), which the prompt does not show as a target.
//
// An audited event can fire on a thread the UI thread may itself be blocked waiting on: the
// SlicingPipeline hook runs on the slicing worker thread (see PluginHooks.cpp), and
// BackgroundSlicingProcess::stop()/stop_internal() park the UI thread until that worker stops.
// Blocking the worker on a marshaled modal -- which is safe for the plugin-load worker that
// request_permissions runs on -- would therefore deadlock the application (the
// invariant PluginHostUi.cpp documents for slicing-hook UI calls). Off the main thread the prompt
// is therefore posted asynchronously and the current event denied (fail closed, like an unanswered
// prompt); the grant is persisted once the user accepts, so a later attempt succeeds without
// re-prompting.
//
// Create and delete are the exception: they have no persistent grant to save, so an off-main-
// thread request is denied and only an informational denial is shown. Showing a Yes/No prompt
// would falsely imply that accepting it could authorize the operation or a later retry.
bool request_permission(AuditEventCategory              category,
                        const std::string&              plugin_key,
                        const std::string&              plugin_name,
                        const std::string&              event_name,
                        bool                            by_event,
                        const std::vector<std::string>& keys)
{
    const std::vector<std::string> shown        = by_event ? std::vector<std::string>{} : keys;
    std::string                    targets_text = by_event ? "<none>" : "";
    for (const auto& target : shown) {
        if (!targets_text.empty())
            targets_text += ", ";
        targets_text += target;
    }

    BOOST_LOG_TRIVIAL(info) << "[AUDIT PROMPT] plugin=" << plugin_key << " event=" << event_name
                            << " category=" << audit_category_name(category) << " targets=[" << targets_text << "]"
                            << (by_event && !keys.empty() ? " grant=" + keys.front() : std::string{});

    const bool offer_public_https = offers_public_https(category, shown);

    if (s_permission_prompt_for_testing) {
        const bool yes = s_permission_prompt_for_testing(event_name, shown);
        if (yes && testing_prompt_ticks_public_https(category, shown))
            persist_public_https_grant(plugin_key);
        return yes;
    }

    if (wxTheApp == nullptr || GUI::wxGetApp().is_closing())
        return false;

    // One question per plugin and target at a time, and a No is not asked again for a while
    // (library retries). Only for the lists a Yes is saved in; create/delete have none.
    const std::string gate_key = plugin_net::PromptGate::key(plugin_key, static_cast<int>(category), keys);
    const bool        gated    = !is_create_delete_category(category);

    if (wxIsMainThread()) {
        if (!gated)
            return prompt_for_targets(category, plugin_name, event_name, shown);
        bool       ticked = false;
        const bool yes    = plugin_net::PromptGate::instance().ask(
            gate_key, [&] { return prompt_for_targets(category, plugin_name, event_name, shown, offer_public_https ? &ticked : nullptr); },
            {}, /*wait_if_open=*/false);
        if (yes && ticked)
            persist_public_https_grant(plugin_key);
        return yes;
    }

    if (is_create_delete_category(category)) {
        GUI::wxGetApp().CallAfter([category, plugin_name, shown]() {
            if (wxTheApp == nullptr || GUI::wxGetApp().is_closing())
                return;
            show_permission_denied_dialog(category, plugin_name, shown);
        });
        return false;
    }

    // Already on screen (or just answered No): do not post a second dialog.
    if (!plugin_net::PromptGate::instance().begin_posted(gate_key))
        return false;
    GUI::wxGetApp().CallAfter([category, plugin_key, plugin_name, event_name, by_event, keys, shown, gate_key, offer_public_https]() {
        bool yes = false;
        if (wxTheApp != nullptr && !GUI::wxGetApp().is_closing()) {
            bool ticked = false;
            yes         = prompt_for_targets(category, plugin_name, event_name, shown, offer_public_https ? &ticked : nullptr);
            if (yes)
                persist_grant(plugin_key, category, by_event, keys);
            if (yes && ticked)
                persist_public_https_grant(plugin_key);
        }
        plugin_net::PromptGate::instance().finish_posted(gate_key, yes);
    });
    return false;
}

// True when the plugin's "all public HTTPS" grant covers a network event that names a host. A
// host name is resolved here; with `release_gil` the GIL is let go meanwhile (in-process audit
// hook: a DNS answer can take a while).
bool public_https_grant_covers(const PluginPermissions&            permissions,
                               AuditEventCategory                  category,
                               bool                                by_event,
                               const plugin_net::HttpsDestination& destination,
                               bool                                release_gil)
{
    if (!permissions.network_public_https || !is_network_category(category) || by_event || !destination.https || destination.port != 443)
        return false;
    bool covered = false;
    if (release_gil) {
        Py_BEGIN_ALLOW_THREADS
        try {
            covered = plugin_net::public_https_allows(destination);
        } catch (...) {}
        Py_END_ALLOW_THREADS
    } else {
        try {
            covered = plugin_net::public_https_allows(destination);
        } catch (...) {}
    }
    return covered;
}

// Decides an event that no allowed root or running operation covers: a saved grant allows it,
// otherwise the user is asked. A Yes is saved when the category has a persistent grant list;
// create/delete has none and off the main thread only reports the denial.
int decide_audited_event(PluginAuditManager&                 mgr,
                         PluginInstallState&                 state,
                         const std::string&                  plugin_key,
                         const std::string&                  plugin_name,
                         const std::string&                  event_name,
                         AuditEventCategory                  category,
                         const std::vector<std::string>&     targets,
                         const plugin_net::HttpsDestination& destination = {})
{
    // Full access turns permission auditing off for this plugin, so no grant or prompt applies.
    // This is reached only after audit_plugin_event's unconditional denied-path loop: the
    // install-state sidecar, the app config, EdgeSlicer's network plug-in folder
    // ({data_dir}/plugins), and the other denied names stay blocked even here.
    // It is a Python audit-hook policy only; the plugin still runs in the host process, so other
    // processes are not restricted.
    if (state.permissions.full_access)
        return 0;

    const bool                     by_event = targets.empty();
    const std::vector<std::string> keys     = by_event ? std::vector<std::string>{event_grant_key(category, event_name)} : targets;
    const bool                     threading_category = category == AuditEventCategory::Threading;
    std::vector<std::string>*      permission_list    = permission_list_for(category, by_event, state.permissions);

    // A fresh vector (not clear()+reassign into leftover capacity): libc++ ASan annotates the
    // old allocation and reports a container-overflow on the copy-assign after clear().
    std::vector<std::string> unresolved;
    if (permission_list || is_network_category(category) || threading_category) {
        if (threading_category) {
            // Threading is a boolean grant rather than a target list. The event still reports the
            // fixed sentinel target so it is not treated as a targetless event grant.
            if (!state.permissions.threading)
                unresolved = std::vector<std::string>(keys);
        } else {
            for (const auto& key : keys) {
                // A network grant authorizes a specific host, except for a targetless event such as
                // http.client.send, which names no host: any network grant covers that.
                const bool granted_network = is_network_category(category) && (by_event ? has_any_network_permission(state.permissions) :
                                                                                          has_network_permission(state.permissions, key));
                if (!(permission_list && has_permission(category, by_event, *permission_list, key)) && !granted_network)
                    unresolved.push_back(key);
            }
        }
        if (unresolved.empty())
            return 0;
    } else {
        unresolved = std::vector<std::string>(keys);
    }

    // Letting a root frame go runs finalizers inside a scope destructor or another event's hook,
    // where no dialog may open: what they do must already be granted.
    if (mgr.releasing_frames())
        return report_denied(mgr, event_name, {false, "audit permission required"});

    // "Allow all public HTTPS requests": an https request or a port-443 connect / lookup to a public
    // host needs no per-host grant. In edge-plugin-host EdgeSlicer decides it (below), from the
    // sidecar it re-reads, so a revoke reaches the helper on its next audited call.
    if (!plugin_ipc::in_child_process() && public_https_grant_covers(state.permissions, category, by_event, destination, /*release_gil=*/true))
        return 0;

    // edge-plugin-host has no UI and cannot write the sidecar: EdgeSlicer asks and saves the grant
    // (before, the helper always denied here, silently: 3D Model Search's worker thread never
    // started, owner hand test 2026-12-01). Threading, network and processes only: a read
    // outside the allowed roots stays a local, silent denial (the interpreter lists folders on
    // sys.path while importing; asking about those would be noise), and writes are already
    // decided by EdgeSlicer (rpc_audit_check above).
    if (plugin_ipc::in_child_process() && !is_fs_category(category)) {
        const AuditDecision d = plugin_ipc::rpc_audit_decide(event_name, static_cast<int>(category),
                                                             by_event ? std::vector<std::string>{} : unresolved, destination);
        if (!d.allowed)
            return report_denied(mgr, event_name, {false, d.reason.empty() ? std::string("audit permission required") : d.reason});
        return 0;
    }

    if (!request_permission(category, plugin_key, plugin_name, event_name, by_event, unresolved))
        return report_denied(mgr, event_name, {false, "audit permission required"});

    if (threading_category || permission_list) {
        persist_grant(plugin_key, category, by_event, unresolved);
    }
    return 0;
}

// A port argument as Python passes it: an int, a numeric string, or the service name "https" /
// "http". -1 when absent or anything else.
int python_port(PyObject* object)
{
    if (object == nullptr || object == Py_None)
        return -1;
    if (PyLong_Check(object)) {
        const long port = PyLong_AsLong(object);
        if (PyErr_Occurred()) {
            PyErr_Clear();
            return -1;
        }
        return port >= 0 && port <= 65535 ? static_cast<int>(port) : -1;
    }
    std::string text = ascii_lower(trim_ascii_space(python_unicode(object)));
    if (text == "https")
        return 443;
    if (text == "http")
        return 80;
    if (text.empty() || text.size() > 5 || text.find_first_not_of("0123456789") != std::string::npos)
        return -1;
    return std::stoi(text);
}

// True when `connection` is an http.client.HTTPSConnection (or a subclass). Looked up in
// sys.modules, so nothing is imported (an import inside the audit hook would raise more events).
bool is_https_connection(PyObject* connection)
{
    if (connection == nullptr)
        return false;
    PyObject* const modules = PyImport_GetModuleDict();
    PyObject* const module  = modules != nullptr ? PyDict_GetItemString(modules, "http.client") : nullptr; // borrowed
    if (module == nullptr)
        return false;
    PyObject* const https_type = PyObject_GetAttrString(module, "HTTPSConnection");
    if (https_type == nullptr) {
        PyErr_Clear();
        return false;
    }
    const int is_https = PyType_Check(https_type) ? PyObject_IsInstance(connection, https_type) : 0;
    Py_DECREF(https_type);
    if (is_https < 0) {
        PyErr_Clear();
        return false;
    }
    return is_https == 1;
}

// The destination the "all public HTTPS" grant judges for a network event: urllib.Request's URL,
// http.client.connect's host and port on an HTTPS connection, and socket.connect /
// socket.getaddrinfo with their port. Everything else (bind, sendto, other lookups) has none.
plugin_net::HttpsDestination https_destination(const std::string&              event_name,
                                               AuditEventCategory              category,
                                               PyObject*                       args,
                                               const std::vector<std::string>& targets)
{
    plugin_net::HttpsDestination destination;
    if (!is_network_category(category) || targets.size() != 1)
        return destination;
    const std::string& target = targets.front();
    const auto         bare   = [](std::string host) {
        if (host.size() >= 2 && host.front() == '[' && host.back() == ']')
            host = host.substr(1, host.size() - 2);
        return ascii_lower(trim_ascii_space(host));
    };

    if (event_name == "urllib.Request") {
        const size_t scheme_end = target.find("://");
        if (scheme_end == std::string::npos)
            return destination;
        const std::string scheme          = ascii_lower(target.substr(0, scheme_end));
        const size_t      authority_start = scheme_end + 3;
        const size_t      authority_end   = target.find_first_of("/?#", authority_start);
        const std::string authority       = target.substr(authority_start, authority_end == std::string::npos ? std::string::npos :
                                                                                                         authority_end - authority_start);
        destination.https = scheme == "https";
        destination.host  = bare(host_from_authority(authority));
        const int port    = port_from_authority(authority);
        destination.port  = port > 0 ? port : (destination.https ? 443 : 80);
        // An authority with a port that does not parse ("host:abc") is not judged as the default.
        const size_t      at        = authority.rfind('@');
        const std::string host_port = at == std::string::npos ? authority : authority.substr(at + 1);
        const bool        has_port  = !host_port.empty() && host_port.front() == '[' ? host_port.find("]:") != std::string::npos :
                                                                                         host_port.find(':') != std::string::npos;
        if (port <= 0 && has_port)
            destination.port = -1;
        return destination;
    }
    if (event_name == "http.client.connect") {
        destination.host  = bare(target);
        destination.port  = python_port(tuple_item(args, 2));
        destination.https = is_https_connection(tuple_item(args, 0)) && destination.port == 443;
        return destination;
    }
    if (event_name == "socket.connect") {
        std::string host;
        int         port = -1;
        if (!plugin_net::parse_socket_address(target, host, port))
            return destination;
        destination.host  = host;
        destination.port  = port;
        destination.https = port == 443;
        return destination;
    }
    if (event_name == "socket.getaddrinfo") {
        destination.host  = bare(target);
        destination.port  = python_port(tuple_item(args, 1));
        destination.https = destination.port == 443;
        return destination;
    }
    return destination;
}

// Judges an audited event raised while a plugin context is active.
// The host name this thread looked up last (socket.getaddrinfo / gethostbyname): a connect to
// one of its addresses that the host map does not know yet is checked against it.
static thread_local std::string t_last_resolved_host;

static bool is_name_lookup_event(const std::string& event_name)
{
    return event_name == "socket.getaddrinfo" || event_name == "socket.gethostbyname";
}

// bind to 127.0.0.1 / ::1 port 0 reaches nothing: urllib3 does it at import to find out whether
// IPv6 works, and asking about it was one more question with an address in it.
static bool is_loopback_probe_bind(const std::string& event_name, const std::vector<std::string>& targets)
{
    if (event_name != "socket.bind" || targets.size() != 1)
        return false;
    std::string host;
    int         port = -1;
    return plugin_net::parse_socket_address(targets.front(), host, port) && port == 0 && (host == "127.0.0.1" || host == "::1");
}

// Resolves an allowed host name for the host map (GIL released: a DNS answer can take a while).
static void record_name_lookup(const std::string& plugin_key, const std::string& host)
{
    std::string name;
    int         port = -1;
    if (!plugin_net::parse_socket_address(host, name, port) || plugin_net::is_ip_literal(name))
        return;
    t_last_resolved_host = name;
    std::size_t count    = 0;
    Py_BEGIN_ALLOW_THREADS
    try {
        count = plugin_net::record_resolution(plugin_key, name);
    } catch (...) {}
    Py_END_ALLOW_THREADS
    BOOST_LOG_TRIVIAL(debug) << "[AUDIT] plugin=" << plugin_key << " resolved " << name << " -> " << count << " address(es)";
}

int audit_plugin_event(PluginAuditManager& mgr, const std::string& event_name, AuditEventCategory event_type, PyObject* args)
{
    const bool               fs_category = is_fs_category(event_type);
    std::vector<std::string> targets     = audit_targets(event_name, event_type, args);

    if (is_loopback_probe_bind(event_name, targets))
        return 0;

    // open(3, "w"), os.fdopen() after tempfile.mkstemp(): the descriptor is open already, and
    // opening it was judged by its path then. The event names no path to judge now. In the helper
    // only, where the operating system confines what can be open at all; in EdgeSlicer's own process
    // the question stays.
    if (event_name == "open" && plugin_ipc::in_child_process()) {
        PyObject* const file = tuple_item(args, 0);
        if (file != nullptr && PyLong_Check(file))
            return 0;
    }

    // Creating a socket reaches nothing: connect, bind, sendto and name lookups are still judged
    // with their host. Asking about socket.__new__ was a question with nothing to show (owner
    // 2026-12-03: too esoteric for a prompt).
    if (event_name == "socket.__new__")
        return 0;

    // Unconfined helper (the user chose "Run without the sandbox", D3 a): no prompts and no grants.
    // The secret-store deny-list still answers no to Python-level opens; best effort only (a plain
    // process can bypass a Python hook, and EdgeSlicer says so).
    if (plugin_ipc::child_unconfined()) {
        if (fs_category) {
            for (const auto& target : targets) {
                const boost::filesystem::path path(target);
                // Its own packages live in a secret store of the sandboxed ones.
                if (mgr.is_denied_path(path) && !plugin_ipc::in_child_private_folder(path))
                    return report_denied(mgr, event_name, {false, "denied path"}, target);
            }
        }
        return 0;
    }

    // Where the event goes, for the "all public HTTPS" grant: taken before a connect's address
    // target is replaced by the name it was looked up as, since the grant judges the address
    // itself and its port.
    const plugin_net::HttpsDestination destination = https_destination(event_name, event_type, args, targets);

    // A connect to a public address the plugin got from a name lookup is judged, asked about and
    // saved as that name (owner 2026-12-02: one question per site, not per address).
    std::vector<std::string> connect_hosts;
    if ((event_name == "socket.connect" || event_name == "socket.sendto") && targets.size() == 1)
        connect_hosts = plugin_net::connect_host_candidates(mgr.current_plugin(), targets.front(), t_last_resolved_host);

    // Phase 7: write-shaped filesystem events in the child are decided on the Edge side so
    // write-root and UltraNet denies cannot be skipped by a modified child. Reads stay local so
    // CPython can still import the bundled stdlib (the child's python/ tree is not an Edge
    // allowed root).
    if (fs_category && plugin_ipc::in_child_process() && event_type != AuditEventCategory::FsRead) {
        const AuditDecision decision = plugin_ipc::rpc_audit_check(event_name, targets, true, std::to_string(static_cast<int>(event_type)));
        if (!decision.allowed)
            return report_denied(mgr, event_name, decision, targets.empty() ? std::string() : targets.front());
        return 0;
    }

    // A plugin imported in EdgeSlicer's own process has its packages in a secret store of the
    // sandboxed ones (PluginPrivatePackages.hpp). Its imports read them; nothing here writes there.
    if (event_type == AuditEventCategory::FsRead && !targets.empty() &&
        std::all_of(targets.begin(), targets.end(),
                    [](const std::string& target) { return plugin_private::in_app_folder(boost::filesystem::path(target)); }))
        return 0;

    // A denied path (secrets, certificates, config files -- see is_denied_path) is an
    // unconditional block: checked before the running-operation check below, so no granted
    // operation can launder access to one, and before the allowed-root shortcut further down,
    // so an allowed root (e.g. the read-only resources folder) cannot make a denied path
    // underneath it reachable.
    if (fs_category) {
        for (const auto& target : targets) {
            if (mgr.is_denied_path(boost::filesystem::path(target)))
                return report_denied(mgr, event_name, {false, "denied path"}, target);
        }
    }

    // A nested event of an operation already granted, e.g. socket.connect inside an approved
    // urlopen(), is not asked again. urllib.Request is always judged on its own URL, so a
    // redirect or a nested urlopen() inside a running request is not covered by it.
    if (event_name != "urllib.Request" && mgr.covered_by_root_frame())
        return 0;

    // A filesystem target that resolves entirely inside a pre-determined allowed root -- the
    // plugin system's own data_dir() tree (which holds each plugin's storage folder and the
    // installed/system profile cache), the read-only bundled resources folder, or a per-call
    // scoped root such as the current G-code folder -- is part of the plugin system's normal
    // workflow and does not need a prompt.
    if (fs_category && !targets.empty()) {
        const bool is_write                = event_type != AuditEventCategory::FsRead;
        const bool all_inside_allowed_root = std::all_of(targets.begin(), targets.end(), [&](const std::string& target) {
            return mgr.check_path_access(boost::filesystem::path(target), is_write).allowed;
        });
        if (all_inside_allowed_root)
            return 0;
    }

    // Sidecar grants (and a revoke) are re-read for each new top-level event. A nested event
    // already covered by a recorded root frame is not re-checked, so a revoke takes effect on
    // the next audited call, not on an operation already in flight.
    PluginInstallState state;
    const bool         have_install_state = PluginManager::instance().get_install_state(mgr.current_plugin(), state);
    if (!have_install_state) {
        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << " Failed to get install state for " << mgr.current_plugin();
    }

    const std::string plugin_name = state.plugin_name.empty() ? mgr.current_plugin() : state.plugin_name;

    if (!connect_hosts.empty()) {
        // A name already granted wins; otherwise the one this thread looked up last, else the first.
        std::string chosen;
        for (const std::string& host : connect_hosts)
            if (has_network_permission(state.permissions, host)) {
                chosen = host;
                break;
            }
        if (chosen.empty())
            chosen = std::find(connect_hosts.begin(), connect_hosts.end(), t_last_resolved_host) != connect_hosts.end() ?
                         t_last_resolved_host :
                         connect_hosts.front();
        BOOST_LOG_TRIVIAL(debug) << "[AUDIT] plugin=" << mgr.current_plugin() << " " << event_name << " " << targets.front()
                                 << " judged as " << chosen;
        targets = {chosen};
    }

    const int result = decide_audited_event(mgr, state, mgr.current_plugin(), plugin_name, event_name, event_type, targets, destination);

    if (result == 0 && is_name_lookup_event(event_name) && targets.size() == 1)
        record_name_lookup(mgr.current_plugin(), targets.front());

    // A granted operation covers its nested events while it runs. A targetless grant names no
    // operation, so it covers nothing else.
    if (result == 0 && !targets.empty() && operation_root_events.count(event_name))
        mgr.record_root_frame();
    return result;
}

// EdgeSlicer side of rpc_audit_decide: same grant rules as decide_audited_event. A missing grant
// is asked for; with may_wait the question is answered before this returns (the helper waits),
// otherwise (a slicing step: the UI thread may be waiting on it) it is posted and this call
// denied, as in-process off the main thread.
AuditDecision decide_hosted_event(PluginAuditManager&                 mgr,
                                  const std::string&                  event_name,
                                  AuditEventCategory                  category,
                                  const std::vector<std::string>&     targets,
                                  bool                                may_wait,
                                  const plugin_net::HttpsDestination& destination)
{
    const std::string plugin_key = mgr.current_plugin();
    if (plugin_key.empty())
        return {false, "no plugin context"};
    for (const auto& target : targets)
        if (is_fs_category(category) && mgr.is_denied_path(boost::filesystem::path(target)))
            return {false, "denied path"};
    if (is_fs_category(category) && !targets.empty()) {
        const bool is_write = category != AuditEventCategory::FsRead;
        const bool inside   = std::all_of(targets.begin(), targets.end(), [&](const std::string& target) {
            return mgr.check_hosted_path_access(boost::filesystem::path(target), is_write).allowed;
        });
        if (inside)
            return {true, ""};
    }
    PluginInstallState state;
    if (!PluginManager::instance().get_install_state(plugin_key, state))
        return {false, "the plugin's install state could not be read"};
    if (state.permissions.full_access)
        return {true, ""};
    const std::string              plugin_name = state.plugin_name.empty() ? plugin_key : state.plugin_name;
    const bool                     by_event    = targets.empty();
    const std::vector<std::string> keys        = by_event ? std::vector<std::string>{event_grant_key(category, event_name)} : targets;
    std::vector<std::string>*      list        = permission_list_for(category, by_event, state.permissions);
    std::vector<std::string>       unresolved;
    if (category == AuditEventCategory::Threading) {
        if (!state.permissions.threading)
            unresolved = keys;
    } else {
        for (const auto& key : keys) {
            const bool granted_network = is_network_category(category) && (by_event ? has_any_network_permission(state.permissions) :
                                                                                      has_network_permission(state.permissions, key));
            if (!(list && has_permission(category, by_event, *list, key)) && !granted_network)
                unresolved.push_back(key);
        }
    }
    if (unresolved.empty())
        return {true, ""};
    // Same rule as in-process. The helper's audit hook holds its own GIL, not this process's.
    if (public_https_grant_covers(state.permissions, category, by_event, destination, /*release_gil=*/false))
        return {true, ""};

    // Several of the plugin's threads can wait on the same site (3D Model Search asks four portals
    // at once, and its HTTP library retries): one question per plugin and target, a No is kept.
    const std::string gate_key = plugin_net::PromptGate::key(plugin_key, static_cast<int>(category), unresolved);
    if (plugin_net::PromptGate::instance().recently_denied(gate_key))
        return {false, "audit permission required (denied a moment ago)"};

    BOOST_LOG_TRIVIAL(info) << "[AUDIT PROMPT] hosted plugin=" << plugin_key << " event=" << event_name
                            << " category=" << audit_category_name(category) << " targets=" << unresolved.size()
                            << (by_event || unresolved.empty() ? std::string() : " first=" + unresolved.front());
    if (s_permission_prompt_for_testing) {
        const std::vector<std::string> asked = by_event ? std::vector<std::string>{} : unresolved;
        if (!plugin_net::PromptGate::instance().ask(gate_key, [&] { return s_permission_prompt_for_testing(event_name, asked); }))
            return {false, "audit permission required"};
        if (category == AuditEventCategory::Threading || list)
            persist_grant(plugin_key, category, by_event, unresolved);
        if (testing_prompt_ticks_public_https(category, asked))
            persist_public_https_grant(plugin_key);
        return {true, ""};
    }
    if (wxTheApp == nullptr || GUI::wxGetApp().is_closing())
        return {false, "audit permission required"};
    if (!may_wait || is_create_delete_category(category)) {
        // Posted (or, for create/delete, only reported) like an in-process event off the main thread.
        (void) request_permission(category, plugin_key, plugin_name, event_name, by_event, unresolved);
        return {false, "EdgeSlicer is asking for permission; try again after answering"};
    }
    const std::vector<std::string> shown       = by_event ? std::vector<std::string>{} : unresolved;
    const bool                     offer       = offers_public_https(category, shown);
    const auto                     ticked      = std::make_shared<std::atomic<bool>>(false);
    const auto                     app_running = [] { return wxTheApp != nullptr && !GUI::wxGetApp().is_closing(); };
    const auto                     ask         = [&]() -> bool {
        if (wxIsMainThread()) {
            bool       tick = false;
            const bool ok   = prompt_for_targets(category, plugin_name, event_name, shown, offer ? &tick : nullptr);
            ticked->store(ok && tick);
            return ok;
        }
        auto answer = std::make_shared<std::promise<bool>>();
        auto future = answer->get_future();
        GUI::wxGetApp().CallAfter([answer, ticked, offer, category, plugin_name, event_name, shown]() {
            bool ok = false;
            try {
                if (wxTheApp != nullptr && !GUI::wxGetApp().is_closing()) {
                    bool tick = false;
                    ok        = prompt_for_targets(category, plugin_name, event_name, shown, offer ? &tick : nullptr);
                    ticked->store(ok && tick);
                }
            } catch (...) {}
            answer->set_value(ok);
        });
        while (future.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready) {
            if (!app_running())
                return false;
        }
        return future.get();
    };
    const bool yes = plugin_net::PromptGate::instance().ask(gate_key, ask, app_running, /*wait_if_open=*/!wxIsMainThread());
    if (!app_running())
        return {false, "EdgeSlicer is closing"};
    if (!yes)
        return {false, "audit permission required"};
    if (category == AuditEventCategory::Threading || list)
        persist_grant(plugin_key, category, by_event, unresolved);
    if (ticked->load())
        persist_public_https_grant(plugin_key);
    return {true, ""};
}

} // namespace PluginAuditDetail

AuditDecision PluginAuditManager::decide_hosted_event(const std::string&                  event_name,
                                                      int                                 category,
                                                      const std::vector<std::string>&     targets,
                                                      bool                                may_wait,
                                                      const plugin_net::HttpsDestination& destination)
{
    if (category <= static_cast<int>(AuditEventCategory::None) || category > static_cast<int>(AuditEventCategory::Threading))
        return {false, "unknown audit category"};
    try {
        return PluginAuditDetail::decide_hosted_event(*this, event_name, static_cast<AuditEventCategory>(category), targets, may_wait,
                                                      destination);
    } catch (const std::exception& ex) {
        return {false, std::string("audit check failed: ") + ex.what()};
    }
}

bool PluginAuditManager::sidecar_covers_path(const boost::filesystem::path& path, bool is_write) const
{
    const std::string plugin_key = current_plugin();
    if (plugin_key.empty())
        return false;

    PluginInstallState state;
    if (!PluginManager::instance().get_install_state(plugin_key, state))
        return false;

    const PluginFolderReach reach = plugin_folder_reach(path, plugin_key);
    if (reach == PluginFolderReach::NoAccess || (is_write && reach == PluginFolderReach::NoWrite))
        return false;

    const std::string target = path.string();
    // Same split as decide_audited_event: a write grant never covers a read, or the reverse.
    if (is_write)
        return PluginAuditDetail::has_permission(AuditEventCategory::FsReadWrite, /*by_event=*/false, state.permissions.fs_readwrite,
                                                 target);
    return PluginAuditDetail::has_permission(AuditEventCategory::FsRead, /*by_event=*/false, state.permissions.fs_read, target);
}

bool PluginAuditManager::saved_grant_covers_path(const boost::filesystem::path& path) const
{
    if (path.empty() || is_denied_path(path))
        return false;
    return sidecar_covers_path(path, /*is_write=*/false) || sidecar_covers_path(path, /*is_write=*/true);
}

bool PluginAuditManager::saved_grant_covers_path(const boost::filesystem::path& path, bool is_write) const
{
    return !path.empty() && !is_denied_path(path) && sidecar_covers_path(path, is_write);
}

const std::string& PluginAuditManager::hosted_write_outside_storage_reason()
{
    static const std::string k = "EdgeSlicer lets a plugin write only inside its own storage folder, orca.host.plugin.storage() "
                                 "(and folders the user granted); save downloads there";
    return k;
}

AuditDecision PluginAuditManager::check_hosted_path_access(const boost::filesystem::path& candidate, bool is_write)
{
    if (const std::string key = current_plugin(); !key.empty() && plugin_folder_reach(candidate, key) == PluginFolderReach::NoAccess) {
        BOOST_LOG_TRIVIAL(warning) << "[AUDIT] block path=" << candidate.string() << " plugin=" << key << " reason=another plugin's data";
        return {false, "another plugin's data"};
    }
    const AuditDecision d = check_path_access(candidate, is_write);
    if (d.allowed) {
        // D9 (tests/design_plugin_downloads.md): the helper's OS sandbox lets a plugin write only
        // its own storage folder (a scoped root here), its write pin, and the folders the user
        // granted. The data_dir() global root would let anything else in the data folder through
        // this check, only for the OS to refuse it with a bare "access denied". Say why instead.
        if (is_write && !current_plugin().empty() && !candidate.empty()) {
            namespace fs                = boost::filesystem;
            fs::path absolute_candidate = candidate;
            if (absolute_candidate.is_relative()) {
                boost::system::error_code ec;
                const fs::path            abs = fs::absolute(absolute_candidate, ec);
                if (!ec)
                    absolute_candidate = abs;
            }
            bool covered = !m_write_pin.empty() && is_inside_allowed_root(absolute_candidate, m_write_pin);
            for (const auto& root : m_scoped_allowed_roots)
                if (!covered && root.allow_write && is_inside_allowed_root(absolute_candidate, root.path))
                    covered = true;
            if (!covered && !sidecar_covers_path(candidate, /*is_write=*/true)) {
                BOOST_LOG_TRIVIAL(warning) << "[AUDIT] block hosted write path=" << absolute_candidate.string()
                                           << " plugin=" << current_plugin() << " reason=outside plugin storage";
                return {false, hosted_write_outside_storage_reason()};
            }
        }
        return d;
    }
    if (d.reason == "outside allowed root" && sidecar_covers_path(candidate, is_write))
        return {true, ""};
    return d;
}

bool PluginAuditManager::request_permissions(const std::string& plugin_key, const PluginPermissions& asked)
{
    PluginPermissions requested = asked;
    if (plugin_key.empty())
        return true;

    // D3: in the helper the plugin is being imported for EdgeSlicer, which owns the sidecar and
    // the prompt. The helper cannot write the sidecar (plugin_root is read-only to it) and has
    // no UI, so the request goes to EdgeSlicer, which honours it only during that import.
    // An unconfined helper (the user's choice) needs no grants and asks nothing (D3 a). Nothing is
    // stored, so the plugin asks again if the user puts it back in the sandbox, and nothing here can
    // switch the mode (full_access stays its own install-state field, never set by this).
    if (plugin_ipc::child_unconfined())
        return true;
    if (plugin_ipc::in_child_process())
        return plugin_ipc::rpc_request_permissions(plugin_key, requested);

    PluginDescriptor descriptor;
    if (!PluginManager::instance().try_get_plugin_descriptor(plugin_key, descriptor) || descriptor.plugin_root.empty())
        return false;

    PluginInstallState     state;
    InstallStateReadStatus state_status;
    {
        std::lock_guard<std::mutex> state_lock(install_state_mutex());
        state_status = read_install_state_status(boost::filesystem::path(descriptor.plugin_root), state);
    }

    // An existing sidecar that cannot be read is never replaced: its grants and capability choices
    // would be lost, and the flag below cannot be trusted either. A missing sidecar is a plugin
    // that has not been given one yet and is seeded when the grant is saved.
    if (state_status == InstallStateReadStatus::Unreadable)
        return false;

    // Full access is an explicit opt-out of auditing: a declaration neither prompts nor adds a
    // grant. Only a readable sidecar that stores the flag counts, so a missing file is never
    // mistaken for an opt-out.
    if (state.permissions.full_access)
        return true;

    // Plugins may request Full access during load. "No" is the default. Declining it does not
    // abort the rest of the declaration: remaining buckets are still prompted.
    if (requested.full_access) {
        if (prompt_enable_full_access(descriptor.name.empty() ? plugin_key : descriptor.name)) {
            bool persisted = false;
            {
                std::lock_guard<std::mutex> state_lock(install_state_mutex());
                PluginInstallState          latest_state;
                InstallStateReadStatus      latest_status = read_install_state_status(boost::filesystem::path(descriptor.plugin_root),
                                                                                      latest_state);
                if (latest_status == InstallStateReadStatus::Unreadable)
                    return false;
                if (latest_status == InstallStateReadStatus::Absent && state_status == InstallStateReadStatus::Readable)
                    return false;
                PluginAuditDetail::seed_install_metadata(descriptor, latest_state);
                latest_state.permissions.full_access = true;
                persisted                            = write_install_state(boost::filesystem::path(descriptor.plugin_root), latest_state);
            }
            if (persisted)
                post_permission_changed_notification(plugin_key);
            return persisted;
        }
    }

    bool wants_slices = false;
    try {
        const boost::filesystem::path storage(PluginManager::instance().get_storage_dir(plugin_key));
        wants_slices = plugin_files::take_slice_targets(storage, requested.fs_read);
        wants_slices = plugin_files::take_slice_targets(storage, requested.fs_readwrite) || wants_slices;
    } catch (...) {}

    // Per bucket, keep only the targets that no earlier grant already covers. Dropping these
    // before prompting keeps a repeated declaration from asking again for what is on disk.
    struct MissingBucket
    {
        AuditEventCategory       category;
        std::vector<std::string> targets;
    };
    std::vector<MissingBucket> missing_buckets;

    // A network target counts as granted when either network list covers it, matched the same
    // way the audit hook matches it (canonical scheme://host, bare host, legacy address tuple),
    // so a declaration that is already reachable is not asked for again.
    const auto collect_missing = [&missing_buckets, &state](AuditEventCategory category, const std::vector<std::string>& requested_targets,
                                                            const std::vector<std::string>& granted_targets) {
        // Only the filesystem buckets accept a tree grant. Network targets match by host and the
        // remaining buckets verbatim.
        const bool    tree_grant_bucket = category == AuditEventCategory::FsRead || category == AuditEventCategory::FsReadWrite;
        MissingBucket bucket{category, {}};
        for (const std::string& requested_target : requested_targets) {
            if (requested_target.empty())
                continue;
            // A relative wildcard names a directory relative to the working directory the request
            // is made in, while the audit hook reports absolute targets. Resolve it once, here, so
            // the prompt shows and the sidecar stores the scope the grant actually covers.
            const std::string target = tree_grant_bucket ? PluginAuditDetail::absolute_tree_grant(requested_target) : requested_target;
            // Every filesystem target: exact files ({data_dir}/Plugins/lib.dylib) as well as
            // /* trees, including case variants. Dropped before prompting so they are neither
            // shown nor saved.
            if (tree_grant_bucket && PluginAuditManager::instance().is_ultranet_plugins_path(boost::filesystem::path(target))) {
                BOOST_LOG_TRIVIAL(warning) << "[AUDIT] dropping a declared grant covering UltraNet " << "{data_dir}/plugins: " << target;
                continue;
            }
            // A saved wildcard already covers a more specific request. Deduplicate inside the
            // request verbatim only: two requested entries may cover different sets.
            const bool already_granted = is_network_category(category) ?
                                             PluginAuditDetail::has_network_permission(state.permissions, target) :
                                             PluginAuditDetail::has_permission(category, /*by_event=*/false, granted_targets, target);

            if (!already_granted && std::find(bucket.targets.begin(), bucket.targets.end(), target) == bucket.targets.end())
                bucket.targets.push_back(target);
        }
        if (!bucket.targets.empty())
            missing_buckets.push_back(std::move(bucket));
    };

    collect_missing(AuditEventCategory::FsRead, requested.fs_read, state.permissions.fs_read);
    collect_missing(AuditEventCategory::FsReadWrite, requested.fs_readwrite, state.permissions.fs_readwrite);
    collect_missing(AuditEventCategory::Http, requested.network_http, state.permissions.network_http);
    collect_missing(AuditEventCategory::Socket, requested.network_socket, state.permissions.network_socket);
    collect_missing(AuditEventCategory::ProcessCreate, requested.process, state.permissions.process);
    // Threading is a single boolean grant: ask once when requested and not yet granted. The fixed
    // sentinel gives the prompt a target even though thread creation exposes none.
    if (requested.threading && !state.permissions.threading)
        missing_buckets.push_back({AuditEventCategory::Threading, {kThreadPermissionTarget}});
    // Orca's folder of sliced files: never the folder (other sessions are in it), only this session's
    // files, read only, whatever kind of access was asked for (PluginUserFiles.hpp).
    const bool ask_slices = wants_slices && !state.permissions.slice_files;

    if (missing_buckets.empty() && !ask_slices)
        return true;

    const auto build_message = [ask_slices](const std::string& plugin_name, const std::vector<MissingBucket>& buckets) {
        PermissionMessage message;
        for (const MissingBucket& bucket : buckets) {
            wxString targets;
            for (const std::string& target : bucket.targets)
                targets += wxString::FromUTF8(target.c_str()) + "\n";

            if (!message.text.IsEmpty())
                message.text += "\n\n";
            PermissionMessage part = PluginAuditDetail::formatted_audit_message(bucket.category, wxString::FromUTF8(plugin_name.c_str()),
                                                                                wxEmptyString, targets, bucket.targets.size());
            for (const auto& range : part.targets)
                message.targets.emplace_back(message.text.length() + range.first, range.second);
            message.text += part.text;
        }
        if (ask_slices) {
            if (!message.text.IsEmpty())
                message.text += "\n\n";
            message.text += wxString::Format(_L("Plugin \"%s\" wants to read the sliced files (G-code) of the project that is open in "
                                                "EdgeSlicer.\n\nAllow it?"),
                                             wxString::FromUTF8(plugin_name.c_str()));
        }
        return message;
    };

    bool granted = false;
    if (PluginAuditDetail::s_permission_message_prompt_for_testing) {
        // Tests run without a wxApp to host the dialog: hand the seam the message it would show.
        wxString message = build_message(descriptor.name, missing_buckets).text;
        append_permission_dialog_tip(message);
        granted = PluginAuditDetail::s_permission_message_prompt_for_testing(message.utf8_string());
    } else if (wxTheApp == nullptr || GUI::wxGetApp().is_closing()) {
        return false;
    } else if (wxIsMainThread()) {
        granted = PluginAuditDetail::prompt_for_permission_message(build_message(descriptor.name, missing_buckets));
    } else {
        auto result = std::make_shared<std::promise<bool>>();
        auto future = result->get_future();
        GUI::wxGetApp().CallAfter([result, plugin_name = descriptor.name, missing_buckets, build_message]() {
            result->set_value(PluginAuditDetail::prompt_for_permission_message(build_message(plugin_name, missing_buckets)));
        });
        granted = future.get();
    }

    if (!granted)
        return false;

    // The dialog can stay open while another grant is persisted; take the shared lock and re-read
    // before saving so this request adds to the current state instead of replacing it.
    bool persisted = false;
    {
        std::lock_guard<std::mutex> state_lock(install_state_mutex());
        PluginInstallState          latest_state;
        InstallStateReadStatus latest_status = read_install_state_status(boost::filesystem::path(descriptor.plugin_root), latest_state);
        // A malformed file is never replaced. A sidecar that was readable when prompting started
        // must not be recreated if it disappears meanwhile: that is lost state, not a new install.
        // Only a sidecar absent at both reads is seeded.
        if (latest_status == InstallStateReadStatus::Unreadable)
            return false;
        if (latest_status == InstallStateReadStatus::Absent && state_status == InstallStateReadStatus::Readable)
            return false;
        state = std::move(latest_state);

        PluginAuditDetail::seed_install_metadata(descriptor, state);

        if (ask_slices)
            state.permissions.slice_files = true;
        for (const MissingBucket& bucket : missing_buckets) {
            if (bucket.category == AuditEventCategory::Threading) {
                state.permissions.threading = true;
                continue;
            }
            std::vector<std::string>* permission_list = PluginAuditDetail::permission_list_for(bucket.category, /*by_event=*/false,
                                                                                               state.permissions);
            if (!permission_list)
                continue;
            for (const std::string& target : bucket.targets)
                if (std::find(permission_list->begin(), permission_list->end(), target) == permission_list->end())
                    permission_list->push_back(target);
        }

        persisted = write_install_state(boost::filesystem::path(descriptor.plugin_root), state);
    }

    // Only a stored grant changes what the dialog would read back; a failed write changed nothing.
    if (persisted)
        post_permission_changed_notification(plugin_key);
    return persisted;
}

void PluginAuditManager::record_root_frame()
{
    PyObject* frame = reinterpret_cast<PyObject*>(PyEval_GetFrame()); // borrowed reference
    if (!frame || !PluginAuditDetail::is_stdlib_frame(frame))
        return;
    if (std::find(m_root_frames.begin(), m_root_frames.end(), frame) != m_root_frames.end())
        return; // glob.glob and glob.glob/2 share a frame
    Py_INCREF(frame);
    m_root_frames.push_back(frame);
}

bool PluginAuditManager::covered_by_root_frame() const
{
    if (m_root_frames.empty())
        return false;

    // Only stdlib frames may sit between the event and the operation: plugin or library code
    // the operation calls back into (an os.walk onerror, a urllib handler) acts on its own.
    for (PyObject* frame : PluginAuditDetail::stack_frames()) {
        if (std::find(m_root_frames.begin(), m_root_frames.end(), frame) != m_root_frames.end())
            return true;
        if (!PluginAuditDetail::is_stdlib_frame(frame))
            return false;
    }
    return false;
}

bool PluginAuditManager::releasing_frames() const { return m_releasing_frames > 0; }

bool PluginAuditManager::is_stdlib_file(const std::string& filename)
{
    // Frozen stdlib modules (os, posixpath, codecs, ...) carry a pseudo filename.
    if (boost::algorithm::starts_with(filename, "<frozen "))
        return true;
    if (filename.empty() || filename.front() == '<')
        return false;

    // Both sides are resolved: co_filename follows the Python home as it was given, which may
    // be a symlink.
    const auto [it, inserted] = PluginAuditDetail::s_stdlib_file_verdicts.try_emplace(filename, false);
    if (inserted) {
        const boost::filesystem::path file(filename);
        const auto                    inside_any = [&file](const std::vector<boost::filesystem::path>& dirs) {
            return std::any_of(dirs.begin(), dirs.end(),
                                                  [&file](const boost::filesystem::path& dir) { return is_inside_allowed_root(file, dir); });
        };
        it->second = inside_any(PluginAuditDetail::s_stdlib_dirs) && !inside_any(PluginAuditDetail::s_site_package_dirs);
    }
    return it->second;
}

bool PluginAuditManager::is_stdlib_path(const boost::filesystem::path& path)
{
    if (path.empty())
        return false;

    const auto inside_any = [&path](const std::vector<boost::filesystem::path>& dirs) {
        return std::any_of(dirs.begin(), dirs.end(),
                           [&path](const boost::filesystem::path& dir) { return is_inside_allowed_root(path, dir); });
    };
    return inside_any(PluginAuditDetail::s_stdlib_dirs) && !inside_any(PluginAuditDetail::s_site_package_dirs);
}

void PluginAuditManager::release_frames(std::vector<PyObject*>& frames)
{
    if (frames.empty())
        return;

    // A finalizer's own denial must neither replace the PermissionError of the event being
    // decided nor leave a stale denial behind for the next call.
    PyObject* const      error          = PyErr_GetRaisedException();
    const bool           denial_pending = m_audit_denial_pending;
    const bool           has_violation  = m_has_last_violation;
    const AuditViolation violation      = m_last_violation;

    std::vector<PyObject*> released;
    released.swap(frames);
    ++m_releasing_frames;
    for (PyObject* frame : released)
        Py_DECREF(frame);
    --m_releasing_frames;

    m_audit_denial_pending = denial_pending;
    m_has_last_violation   = has_violation;
    m_last_violation       = violation;
    PyErr_SetRaisedException(error);
}

void PluginAuditManager::set_permission_prompt_for_testing(PermissionPrompt prompt)
{
    PluginAuditDetail::s_permission_prompt_for_testing = std::move(prompt);
}

void PluginAuditManager::set_public_https_checkbox_for_testing(bool ticked)
{
    PluginAuditDetail::s_public_https_ticked_for_testing.store(ticked);
}

void PluginAuditManager::set_permission_message_prompt_for_testing(PermissionMessagePrompt prompt)
{
    PluginAuditDetail::s_permission_message_prompt_for_testing = std::move(prompt);
}

void PluginAuditManager::set_full_access_prompt_for_testing(FullAccessPrompt prompt)
{
    PluginAuditDetail::s_full_access_prompt_for_testing = std::move(prompt);
}

bool PluginAuditManager::prompt_enable_full_access(const std::string& plugin_name)
{
    if (PluginAuditDetail::s_full_access_prompt_for_testing)
        return PluginAuditDetail::s_full_access_prompt_for_testing(plugin_name);

    const wxString name = wxString::FromUTF8(plugin_name.c_str());
    const wxString body = wxString::Format(_L("Enable full access for \"%s\"?\n\n"
                                              "Full access turns off permission auditing for this plugin: its file system, network, "
                                              "process, thread and event permissions are no longer checked. The plugin can read and "
                                              "write most files your user account can access, including startup scripts, SSH keys "
                                              "and a writable EdgeSlicer installation. Modifying startup or application files can "
                                              "let code run outside these checks. Direct Python access to EdgeSlicer's "
                                              "configuration, certificate and install-state paths stays blocked, but "
                                              "subprocesses are not restricted. Full access is not a sandbox.\n\n"
                                              "Only enable this for a plugin you trust."),
                                           name);

    auto show = [](const wxString& message) {
        GUI::MessageDialog dialog(nullptr, message, _L("Full access"), wxYES_NO | wxNO_DEFAULT | wxICON_WARNING);
        // MsgDialog builds its own buttons in a fixed order and always gives Yes the initial focus;
        // wxNO_DEFAULT does not change that. Focus No explicitly so Enter cannot grant full access.
        dialog.SetButtonLabel(wxID_NO, _L("No"), /*set_focus=*/true);
        return dialog.ShowModal() == wxID_YES;
    };

    if (wxTheApp == nullptr || GUI::wxGetApp().is_closing())
        return false;
    if (wxIsMainThread())
        return show(body);

    auto result = std::make_shared<std::promise<bool>>();
    auto future = result->get_future();
    GUI::wxGetApp().CallAfter([result, body, show]() {
        if (wxTheApp == nullptr || GUI::wxGetApp().is_closing())
            result->set_value(false);
        else
            result->set_value(show(body));
    });
    return future.get();
}

int PluginAuditManager::audit_hook(const char* event, PyObject* args, void* user_data)
{
    auto* mgr = static_cast<PluginAuditManager*>(user_data);
    if (!mgr)
        return 0;

    std::string event_name(event ? event : "");

    if (event_name.empty())
        return 0;

    // Verbose logging of every audit event (can be noisy)
    if (mgr->verbose_events) {
        BOOST_LOG_TRIVIAL(debug) << "[AUDIT EVENT] " << event_name;
    }

    if (mgr->current_plugin().empty()) {
        BOOST_LOG_TRIVIAL(trace) << "[AUDIT] event=" << event_name << " bypassed (no plugin context)";
        return 0;
    }

    // Host-owned asyncio loop construction. POSIX: socket.__new__ only. Windows: AF_INET/
    // AF_INET6 SOCK_STREAM, bind 127.0.0.1/::1 port 0, connect to a sockname bound in this
    // permit. See event_loop_permit_allows.
    if (ScopedEventLoopSocketPermit::active() && PluginAuditDetail::event_loop_permit_allows(event_name, args))
        return 0;

    // the open function can take in different flags that determine if it is a read or readwrite.
    const AuditEventCategory event_type = event_name == "open" ? PluginAuditDetail::open_category(args) : event_category(event_name);
    if (event_type == AuditEventCategory::None)
        return 0;
    // A thread with no audit context of its own in edge-plugin-host (one the plugin started, or
    // the interpreter's own work between requests) runs as the hosted plugin for what needs a
    // decision: writes, threads, network, processes. Its reads stay unchecked as before (checking
    // every stdlib file the import machinery opens made a helper start seconds slower).
    if (m_current_plugin_key.empty() && event_type == AuditEventCategory::FsRead)
        return 0;

    // Root frames whose operation has returned are let go once this event is decided, so that a
    // finalizer they run re-enters a hook whose held frames are already consistent.
    std::vector<PyObject*> returned_frames;
    PluginAuditDetail::take_returned_frames(m_root_frames, returned_frames);
    int result = -1;
    // A C++ exception must not unwind through the interpreter that raised the event, so a check
    // that throws denies the event, like an unanswered prompt.
    try {
        result = PluginAuditDetail::audit_plugin_event(*mgr, event_name, event_type, args);
    } catch (const std::exception& error) {
        BOOST_LOG_TRIVIAL(error) << "[AUDIT] event=" << event_name << " denied, its check failed: " << error.what();
        result = PluginAuditDetail::report_denied(*mgr, event_name, {false, "audit check failed"});
    } catch (...) {
        BOOST_LOG_TRIVIAL(error) << "[AUDIT] event=" << event_name << " denied, its check failed";
        result = PluginAuditDetail::report_denied(*mgr, event_name, {false, "audit check failed"});
    }
    mgr->release_frames(returned_frames);
    return result;
}

void PluginAuditManager::install_hook()
{
    // Identifies stdlib frames for operation roots and stdlib paths for read-only access.
    PluginAuditDetail::collect_stdlib_dirs();

    // data_dir() is the primary globally-allowed root during plugin execution: read+write. It
    // covers the plugin system's own workflow needs -- each plugin's storage folder
    // (data_dir()/orca_plugins) and the installed/system profile cache (data_dir()/system) --
    // without a separate, narrower grant for either (G-code plugins additionally get the temp
    // G-code folder via a scoped root, see SlicingPipelinePluginCapabilityTrampoline).
    add_global_allowed_root(data_dir());

    // resources_dir() holds the app's bundled, shared assets (installed system profiles, the
    // bundled TLS client cert, web assets). Plugins may read from it -- e.g. inspecting bundled
    // profiles -- but must never write into the shared, potentially multi-user app install, so
    // it is granted read-only. The bundled cert itself stays unreachable regardless, via the
    // "cert" denied-path keyword seeded below.
    add_global_allowed_root(resources_dir(), /*allow_write=*/false);

    // The user's app config and cloud credentials live directly inside data_dir(), and plugin
    // install state lives beneath it, so the root just granted would otherwise expose them to
    // plugins. Deny them by name.
    //
    // Seeded here rather than by each secret's owner because install_hook() runs during lazy
    // interpreter init and therefore provably precedes any plugin bytecode, whereas
    // OrcaCloudServiceAgent::set_config_dir runs during networking init — neither strictly
    // precedes the other, and if Orca cloud never initializes an owner-registered token deny
    // would never exist at all.  default_denied_filenames() is the single source of that list
    // (see its comment for why all four config names are denied); the tests seed from it too.
    for (const auto& name : default_denied_filenames())
        add_denied_filename(name);

    // Categorical denies on top of the exact-name list above: a path a plugin reaches must not
    // have a "secret", "cert"(ificate), or "conf"(ig) component below data_dir() -- or anywhere
    // in the path outside data_dir(), whose own location may legitimately contain one (Flatpak
    // keeps it under .../config/OrcaSlicer). This holds regardless of which allowed root the
    // path happens to sit inside. default_denied_path_keywords() is the single source of this
    // list; the tests seed from it too.
    for (const auto& keyword : default_denied_path_keywords())
        add_denied_path_keyword(keyword);

    if (PySys_AddAuditHook(audit_hook, this) < 0) {
        BOOST_LOG_TRIVIAL(error) << "[AUDIT] Failed to install CPython audit hook";
        return;
    }
    BOOST_LOG_TRIVIAL(info) << "[AUDIT] CPython audit hook installed successfully";
}

} // namespace Slic3r
