#ifndef slic3r_GUI_RemoteTimelapse_hpp_
#define slic3r_GUI_RemoteTimelapse_hpp_

// The phone's timelapse routes on a slicer instance (RemoteAccess), proxied by the hub as
// /r/<token>/i/<pid>/api/printers/{id}/timelapses...:
//
//   GET .../timelapses                         the list (JSON)
//   GET .../timelapses/thumbnail?name={file}   one video's preview picture
//   GET .../timelapses/video?name={file}[&download=1]
//                                              the video, with a single-range Range header honoured
//                                              (206 / 416), Accept-Ranges: bytes, so a phone can
//                                              stream, seek and resume
//
// A Snapmaker U1 (sm:{id}) or any Moonraker print host ("host", "ph:{id}", "connect") is read
// through Moonraker's `timelapse` file root and its video is proxied byte for byte with the Range
// header passed on. A Bambu printer is read through the storage tunnel the Device tab uses
// (PrinterTimelapse.hpp); that protocol has no ranged download, so the first request for a video
// copies it to a per-process folder in the system temp directory while the phone is already being
// served from the part that has arrived, and later requests (a seek, a resume, a replay) are
// answered from that copy. Nothing is ever held in memory beyond one read buffer.
//
// Every failure is {"error": text, "code": code}: no_printer 404, no_file 404, no_thumbnail 404,
// offline 409, no_storage 409, no_lan 409, busy 409, unsupported 501, no_tunnel 501,
// printer_error 502/504.

#include <boost/asio/ip/tcp.hpp>

#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace RemoteTimelapse {

struct Answer
{
    int         status { 200 };
    std::string type { "application/json" };
    std::string body;
    std::string headers; // extra "Name: value\r\n" lines
};

// Request threads only (they ask the GUI thread for what they need and wait for it).
Answer list(const std::string& printer);
Answer thumbnail(const std::string& printer, const std::string& name);
// Writes the whole HTTP answer to `client` itself, streaming. `range` is the request's Range
// header value ("" when it had none).
void   video(boost::asio::ip::tcp::socket& client, const std::string& printer, const std::string& name,
             const std::string& range, bool download);

// ---- a Bambu printer's storage, for skip objects P2 (SkipObjectsFetch.hpp) ----

enum class StorageAccess { Ok, SlicerBusy, NoPrinter, NoTunnel, NotConnected, NoLan, NoBrowsing, Downloading, NoStorage };
struct BambuStorage
{
    std::string              name;     // the printer's name (for logs)
    std::string              url;      // the tunnel URL (Ok only). Carries the access code: never logged
    std::vector<std::string> storages; // "" = the SD card, "internal" on a printer that prints from it
};
// Request / worker thread, never the GUI one (it asks the GUI thread). The printer's LAN storage, with
// the timelapse routes' refusals: no tunnel library, not connected, no LAN address or access code,
// firmware without storage browsing, busy downloading, no storage at all.
StorageAccess                     bambu_storage(const std::string& printer, BambuStorage& out);
// The lock every storage conversation of this process with that printer holds (the timelapse routes'
// own), so a fetch never opens a second one beside a timelapse list or download.
std::shared_ptr<std::timed_mutex> bambu_session_lock(const std::string& printer);

// Forget the cached Bambu copies of this process (best effort; files still being read stay).
void   shutdown();

}}} // namespace Slic3r::GUI::RemoteTimelapse

#endif // slic3r_GUI_RemoteTimelapse_hpp_
