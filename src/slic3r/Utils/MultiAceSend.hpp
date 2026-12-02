#pragma once

// "Send to multiACE" (docs/wiki/U1-multiACE.md, step 2): the plate's G-code goes to the slicer inbox of multiACE+, the
// filament changer add-on that runs on a Snapmaker U1. multiACE is separate software with its own licence; EdgeSlicer
// talks to it over its published HTTP interface only and contains none of its code.
//
// The interface, as multiACE documents it for slicers:
//   GET  http://<printer>/multiace/api/preflight/inbox   is there an inbox (404: no multiACE, or one too old for it)
//   POST http://<printer>/multiace/api/preflight/inbox   multipart/form-data, field "file", a .gcode/.gco/.g name
//        200 accepted, 400 bad name / extension / empty file, 409 a file multiACE already processed,
//        413 too large (the limit is a setting on the printer); 409 and 413 explain themselves in "detail".
// No credential is sent. The inbox holds one file: a newer upload replaces the waiting one. Nothing prints until the
// person opens the preflight page on the printer (http://<printer>/multiace/) and starts it there.
//
// The rules below (addresses, file name, what each answer means) are free of wx windows and sockets, so the Catch2
// suite (tests/slic3rutils/multiace_send_tests.cpp) puts them through every case with a fake transport.

#include <functional>
#include <string>
#include <vector>

#include "PrintHost.hpp"

namespace Slic3r {
namespace MultiAce {

// ---- addresses ----

// The web origin multiACE is served on, from what the person typed or what a printer record holds:
// "192.168.1.50" -> "http://192.168.1.50". A URL keeps its scheme and an explicit port ("http://u1.local:8080");
// any path is dropped. Empty when there is no usable host (empty, spaces inside, a bare scheme).
std::string origin_of(const std::string& address);
// The inbox endpoint and the page the person opens to pick the file up.
std::string inbox_url(const std::string& origin);
std::string preflight_page_url(const std::string& origin);

// Where the dialog's address list comes from, best first. Every entry is a bare host (SnapmakerLan::host_of): a
// print_host such as "192.168.1.50:7125" points at Moonraker's own port, and multiACE is served by the printer's web
// server on the default port, so a remembered port would reach the wrong server and read as "no multiACE".
// Cloud endpoints (the Device tab records the Snapmaker cloud broker as a cloud-bound U1's "ip") are dropped, and
// so are duplicates.
// The first `typed` sources are addresses the person typed (the remembered [multiace] host): they keep a web port of
// their own ("127.0.0.1:8765", the fake multiACE server in tools/multiace_fake) and an https scheme; 7125 is dropped
// there too.
std::vector<std::string> address_candidates(const std::vector<std::string>& sources, size_t typed = 0);

// ---- the file ----

// The name the file is sent under: no folder, the characters a host refuses removed, and an extension multiACE takes
// (.gcode, .gco, .g; anything else, a sliced ".3mf" included, becomes ".gcode"). Never empty.
std::string inbox_file_name(const std::string& name);

// ---- the conversation ----

struct Request
{
    enum class Method { Get, Post };
    Method      method { Method::Get };
    std::string url;
    // Post only: the multipart field, the file on disk and the name it is sent under.
    std::string field;
    std::string file_path;
    std::string file_name;
};

Request probe_request(const std::string& origin);
Request upload_request(const std::string& origin, const std::string& file_path, const std::string& file_name);

// What came back. status 0 with `error` set: the request never completed (no route, refused, timeout).
struct Reply
{
    unsigned    status { 0 };
    std::string body;
    std::string error;
    bool        cancelled { false };
};

enum class Outcome {
    Ok,               // probe: the inbox is there; upload: accepted
    NoInbox,          // 404: multiACE missing, or a version without the slicer inbox
    BadFile,          // 400
    AlreadyProcessed, // 409
    TooLarge,         // 413
    NetworkError,     // no answer at all
    HttpError,        // any other answer
    Cancelled,
};

struct Verdict
{
    Outcome     outcome { Outcome::HttpError };
    unsigned    status { 0 };
    std::string detail;       // the server's explanation, plain text only (never an HTML error page)
    std::string error;        // NetworkError: the transport's own text
    // Upload accepted: the name and size multiACE stored.
    std::string name;
    long long   size { -1 };
    // Probe: a file already waiting, which this upload will replace.
    bool        pending { false };
    std::string pending_name;
};

// The server's "detail" text from a reply body: a JSON {"detail": "..."} (or the first "msg" of a list of them), else
// a short plain-text body. Empty for an HTML page (a web server's own 404 / 413) or anything unreadable. One line,
// at most 300 characters.
std::string detail_of(const std::string& body);

Verdict classify_probe(const Reply& reply);
Verdict classify_upload(const Reply& reply);

// The transport: performs one request, reporting upload progress (the callback may set cancel). The print host below
// uses Http; the tests pass a fake.
using UploadProgressFn = std::function<void(size_t ulnow, size_t ultotal, bool& cancel)>;
using Transport  = std::function<Reply(const Request&, const UploadProgressFn&)>;

// Probe, then upload: the probe keeps a large file from being sent to a printer that has no inbox. A probe that is
// neither 200 nor 404 (an older web server answering 405 to GET, say) lets the upload decide. `probe` receives the
// probe's verdict (for the waiting file it reports).
Verdict send(const std::string& origin, const std::string& file_path, const std::string& file_name, const Transport& transport,
             const UploadProgressFn& progress, Verdict* probe = nullptr);

Transport http_transport();

// ---- the print host ----

// The job the print-host queue runs for a multiACE send (Plater::send_gcode_legacy): progress, cancel and the error
// dialog are the queue's. Not a host_type: it is made for a multiACE printer preset's send only, and never stored.
class Host : public PrintHost
{
public:
    // `origin` as origin_of() returns it. `transport` empty: Http.
    explicit Host(std::string origin, Transport transport = {});
    ~Host() override = default;

    const char* get_name() const override { return "multiACE"; }
    bool        test(wxString& curl_msg) const override;
    wxString    get_test_ok_msg() const override;
    wxString    get_test_failed_msg(wxString& msg) const override;
    bool        upload(PrintHostUpload upload_data, ProgressFn progress_fn, ErrorFn error_fn, InfoFn info_fn) const override;
    bool        has_auto_discovery() const override { return false; }
    bool        can_test() const override { return true; }
    PrintHostPostUploadActions get_post_upload_actions() const override { return {}; }
    std::string get_host() const override { return m_origin; }

    // What the person reads for a verdict that is not Ok (the error dialog), and for an accepted upload (the notice).
    wxString message_for(const Verdict& verdict) const;
    wxString success_message(const Verdict& upload, const Verdict& probe) const;

    // Called on the queue's thread after an accepted upload, with the notice text and the preflight page. Set by the
    // GUI to show a notification with an "Open multiACE preflight" link; empty in tests.
    std::function<void(const wxString& text, const std::string& page_url)> on_accepted;

private:
    std::string m_origin;
    Transport   m_transport;
};

} // namespace MultiAce
} // namespace Slic3r
