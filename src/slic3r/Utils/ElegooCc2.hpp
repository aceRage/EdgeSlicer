#ifndef slic3r_ElegooCc2_hpp_
#define slic3r_ElegooCc2_hpp_

// The Elegoo Centauri Carbon 2 (and the Centauri 2) on the LAN. They share the "Elegoo Link" host type
// with the Centauri Carbon 1 but none of its protocol: no SDCP websocket on :3030, no
// POST /uploadFile/upload. Instead:
//
//   HTTP :80   GET  /system/info?X-Token=<code>   {"error_code":0,"system_info":{"sn":...}}
//              PUT  /upload                        chunks with Content-Range, X-File-Name,
//                                                  X-File-MD5 (lower-case hex) and X-Token;
//                                                  each answers {"error_code":0}
//   MQTT :1883 user "elegoo", password = the access code (default "123456")
//              elegoo/<sn>/api_register                 <- {"client_id","request_id"}
//              elegoo/<sn>/<request_id>/register_response -> {"client_id","error":"ok"}
//              elegoo/<sn>/<client_id>/api_request       <- {"id":n,"method":m,"params":{...}}
//              elegoo/<sn>/<client_id>/api_response      -> {"id":n,"method":m,"result":{"error_code":0,...}}
//   methods    1002 status (result.machine_status.status), 2005 CANVAS (result.canvas_info),
//              1020 start print {"storage_media":"local","filename":..,"config":{"delay_video",
//              "printer_check","print_layout":"A"|"B","bedlevel_force","slot_map":[{t,canvas_id,tray_id}]}}
//
// Facts from upstream OrcaSlicer's ElegooLink.cpp (system/info, the chunked PUT, the default token)
// and Elegoo's elegoo-link library (Apache-2.0: the MQTT topics, registration, method numbers and
// field names), as used by ElegooSlicer. No code of elegoo-link is copied.
//
// The CANVAS is optional on this printer (the "Combo" is the CC2 sold with one). Whether one is there
// is decided at run time from the 2005 answer, as ElegooSlicer does: no connected unit means no
// mapping step and an empty slot_map.
//
// Everything in this header except the functions marked "networking" is pure and is exercised by
// tests/slic3rutils/elegoo_cc2_tests.cpp with a scripted MQTT transport.

#include <functional>
#include <map>
#include <string>
#include <vector>

#include "ElegooCanvas.hpp"

namespace Slic3r {
namespace ElegooCc2 {

constexpr int         MQTT_PORT     = 1883;
constexpr const char* MQTT_USER     = "elegoo";
constexpr const char* DEFAULT_TOKEN = "123456";

constexpr int METHOD_GET_ATTRIBUTES = 1001;
constexpr int METHOD_GET_STATUS     = 1002;
constexpr int METHOD_START_PRINT    = 1020;
constexpr int METHOD_PAUSE_PRINT    = 1021;
constexpr int METHOD_STOP_PRINT     = 1022;
// elegoo-link's LAN table lists 1023 "Resume print" but leaves it commented out; its CC2 status table
// has the pause / resume sub-states. Unverified on a real CC2 (the owner has none).
constexpr int METHOD_RESUME_PRINT   = 1023;
constexpr int METHOD_SET_AUTO_REFILL = 2004;
constexpr int METHOD_GET_CANVAS     = 2005;
// The printer's own status push on elegoo/<sn>/api_status: {"id":n,"method":6000,"result":{delta}}.
constexpr int METHOD_STATUS_PUSH    = 6000;

// Error codes the printer answers in result.error_code (elegoo-link's table).
constexpr int ERR_FILAMENT_RUNOUT       = 109;
constexpr int ERR_ACCESS_DENIED         = 1000;
constexpr int ERR_INVALID_PARAMETER     = 1001;
constexpr int ERR_INVALID_PARAMETER2    = 1003;
constexpr int ERR_BUSY                  = 1009;
constexpr int ERR_FILE_NOT_FOUND        = 1021;
constexpr int ERR_MISSING_BED_LEVELING  = 1026;
// Upload errors, named as ElegooSlicer's bundled LAN web client names them.
constexpr int ERR_UPLOAD_OFFSET_MISMATCH = 9000;
constexpr int ERR_UPLOAD_MD5_FAILED      = 9004; // MD5CheckFailed: the printer's checksum of the stored file differs from X-File-MD5
constexpr int ERR_UPLOAD_PATH_MISSING    = 9007;
constexpr int ERR_UPLOAD_SAME_NAME       = 9010; // UploadDeleteSameNameFileFailed

// "Elegoo Centauri Carbon 2" and "Elegoo Centauri 2" (any case, surrounding blanks ignored), the two
// models that speak this protocol. Not the Centauri Carbon 1, not anything else.
bool is_cc2_model(const std::string& printer_model);

// Whether a print-host device is drawn by the shared device page in the Device tab (owner D6): an
// Elegoo Link device with an address whose model - its own, else the preset's - is a CC2. Nothing
// else counts: the API key (empty = the factory access code) and the serial are not looked at.
bool wants_shared_device_page(const std::string& host_type, const std::string& address, const std::string& device_model,
                              const std::string& preset_model);

// The access code the printer wants as X-Token and MQTT password: the preset's API key, else the
// printer's factory default.
std::string token_or_default(const std::string& apikey);

// The host part of a print_host value ("http://h:80/x" -> "h").
std::string host_of(const std::string& address);

// ---- HTTP answers ----

// /system/info: true and the serial number when error_code is 0 and system_info.sn is there.
bool parse_system_info(const std::string& body, std::string& serial, std::string& error);
// One /upload chunk: true when error_code is 0.
bool parse_upload_reply(const std::string& body, std::string& error);
// A failed /upload answer as one line for the user: the error text plus whatever the printer reported
// (offset, checksum compared with ours, message). Empty when the answer is not a JSON error.
std::string describe_upload_failure(const std::string& body, const std::string& our_md5, size_t total);
// X-File-Name as ElegooSlicer's web client sends it: JavaScript encodeURIComponent of the UTF-8 name
// (everything but A-Z a-z 0-9 - _ . ! ~ * ' ( ) becomes %XX, so a space is %20 and "+" is %2B).
std::string encode_file_name_header(const std::string& name);
// Extra tries of one chunk after a failed answer, and the wait between them (the web client: 3 and 200 ms).
constexpr int    UPLOAD_CHUNK_RETRIES  = 3;
constexpr int    UPLOAD_CHUNK_RETRY_MS = 200;
// HTTP 429 (the printer's web server limiting requests; its answer is an HTML page): how many times a
// chunk is sent again, how long to wait before the next try (Retry-After when the printer sends one,
// else 1, 2, 4, 8, 8 s; capped at 30 s), and the sentence for the user. No reference client handles
// 429, so this is ours; the other failures keep the web client's 3 tries 200 ms apart.
constexpr int UPLOAD_429_RETRIES = 5;
int         upload_retries_for(int http_status);
int         upload_retry_delay_ms(int attempt, int http_status, int retry_after_s);
// Retry-After (seconds) from the headers of the LAST response in the accumulated header text; 0 if none.
int         retry_after_seconds(const std::string& headers);
std::string too_many_requests_text();
// Whether a failed chunk is worth sending again: not when the printer refused the access code.
bool upload_error_retryable(int http_status, const std::string& body);
// "bytes <first>-<last>/<total>" for one chunk.
std::string content_range(size_t offset, size_t length, size_t total);

// ---- MQTT topics and messages ----

std::string make_client_id(int n);                       // "1_PC_<n>"
std::string request_id_for(const std::string& client_id); // "<client_id>_req"
std::string register_topic(const std::string& sn);
std::string register_response_topic(const std::string& sn, const std::string& request_id);
std::string request_topic(const std::string& sn, const std::string& client_id);
std::string response_topic(const std::string& sn, const std::string& client_id);
// Where the printer pushes method 6000 (every client subscribes it; elegoo-link does).
std::string status_topic(const std::string& sn);
// elegoo-link's heartbeat on the request topic, every 10 s; the printer answers {"type":"PONG"}.
std::string ping_payload();
bool        is_pong(const std::string& payload);

std::string register_payload(const std::string& client_id, const std::string& request_id);

enum class RegisterResult { Ok, NotForUs, TooManyClients, Refused, Invalid };
// error: the printer's own words for Refused, a short English reason otherwise.
// "already registered" counts as Ok: the printer still knows this client id from an earlier connection,
// which is what a client that keeps its id gets (ElegooSlicer's bundled web client accepts it the same way).
RegisterResult parse_register_response(const std::string& payload, const std::string& client_id, std::string& error);

// The client ids this process registers with: one per role, picked once per process and then kept, so a
// printer sees the same few clients again instead of a new one for every probe, start and check-in (the
// printer has no unregister message and limits its clients). Role 0 is the short-lived sessions (CANVAS
// read, print start; never two at once), role 1 the hub monitor's. The two never share an id: a second
// connection under an id the broker already has would push the first one off.
std::string stable_client_id(int role);

// What to do when registration answers "too many clients": how long to wait before registering again
// (attempt counts from 0), or -1 when the tries are used up.
int too_many_clients_delay_ms(int attempt);
// The sentence a send shows when the printer still refuses: says the file is on the printer.
std::string too_many_clients_text();

// {"id":id,"method":method,"params":params_json} - params_json must be a JSON object text.
std::string request_payload(int id, int method, const std::string& params_json = "{}");

// What the start-print dialog chose, as ElegooLink's extended_info carries it (ElegooStartPrint.hpp:
// "timeLapse", "heatedBedLeveling", "bedType", "canvasAttached", "slotMap"). The slot_map key is
// always sent, as elegoo-link does; it holds entries only when a CANVAS was read and mapped.
// bedlevel_force: the retry after the printer answered ERR_MISSING_BED_LEVELING.
std::string start_print_params(const std::map<std::string, std::string>& extended_info,
                               int                                       pc_bed_type,
                               const std::string&                        filename,
                               bool                                      bedlevel_force);

// 2004's params: {"auto_refill":true|false}.
std::string auto_refill_params(bool enable);

// What the send dialog chose for the CANVAS auto-refill (extended_info "canvasAutoRefill": "1" / "0").
// -1 when the dialog offered no choice (no CANVAS, or a send that did not ask): nothing is set then.
int auto_refill_choice(const std::map<std::string, std::string>& extended_info);

// The send dialog remembers the auto-refill choice per printer (owner D7, 2026-10-26): under the
// device id when the printer is a saved device, else under its bare address. "" when neither.
std::string auto_refill_memory_key(const std::string& device_id, const std::string& address);
// What the checkbox starts as: the remembered choice ("1" / "0") when there is one, else what the
// printer itself reports (2005's auto_refill: 1 on, 0 off, -1 unknown), else off.
bool auto_refill_initial(const std::string& remembered, int printer_auto_refill);

struct Reply
{
    bool        valid      = false; // parsed, with an id
    int         id         = -1;
    int         method     = -1;
    int         error_code = -1;    // -1 when the result carries none
    std::string result;             // the result object as JSON text ("" when none)
};
Reply parse_reply(const std::string& payload);

constexpr int STATUS_IDLE         = 1;
constexpr int SUB_PRINT_COMPLETED = 2077;
// machine_status.status / .sub_status of a 1002 answer, -1 when absent.
int machine_status(const std::string& result_json);
int machine_sub_status(const std::string& result_json);
// The words the send dialog and the hub use ("standby", "printing", ...); "" for -1.
std::string state_name(int status);
// True when a print must not be started: anything but idle or a finished print; unknown (-1) is
// not busy.
bool status_is_busy(int status, int sub_status = -1);

// An error_code in the words the person sees (English; the GUI translates its own wrapper).
std::string error_text(int error_code);

// ---- the conversation, without a socket ----

class MqttTransport
{
public:
    virtual ~MqttTransport() = default;
    virtual bool connect(const std::string& client_id, std::string& error)                          = 0;
    virtual bool subscribe(const std::string& topic, std::string& error)                            = 0;
    virtual bool publish(const std::string& topic, const std::string& payload, std::string& error)  = 0;
    // One message, waiting at most timeout_ms. False on timeout or a dropped connection.
    virtual bool receive(std::string& topic, std::string& payload, int timeout_ms)                   = 0;
    virtual void close()                                                                             = 0;
    // False once the connection is known to be gone (the broker closed it, the network dropped).
    virtual bool alive() const { return true; }
};

struct SessionOptions
{
    int         register_timeout_ms = 3000; // elegoo-link waits 3 s
    int         reply_timeout_ms    = 5000;
    std::string client_id;                  // empty = generated
    int         first_id = 0;               // 0 = generated
};

// One registered session: connect, subscribe the reply topics, register, then call().
class Session
{
public:
    Session(MqttTransport& transport, std::string sn, const SessionOptions& opts = SessionOptions());
    ~Session();
    // False with error set when the printer could not be reached or refused us.
    bool open(std::string& error);
    // Publish one request and wait for its answer (same id); other messages are skipped.
    bool call(int method, const std::string& params_json, Reply& reply, std::string& error);
    // Publish one request without waiting; `id` is what its answer will carry. For a caller that
    // reads the transport itself (ElegooCc2Monitor, which must not lose the status pushes).
    bool send(int method, const std::string& params_json, int& id, std::string& error);
    void close();
    bool is_open() const { return m_open; }
    // How the last open() ended (Invalid before any registration answer).
    RegisterResult register_result() const { return m_register_result; }
    const std::string& client_id() const { return m_client_id; }
    const std::string& sn() const { return m_sn; }

private:
    MqttTransport& m_transport;
    std::string    m_sn;
    SessionOptions m_opts;
    std::string    m_client_id;
    std::string    m_request_id;
    int            m_next_id = 1;
    bool           m_open    = false;
    RegisterResult m_register_result = RegisterResult::Invalid;
};

// 1002 then 2005 over an already-opened session. Fills the same CanvasQueryResult the CC1 path
// does: ok with info when a connected CANVAS answered, no_canvas when the printer has none.
CanvasQueryResult canvas_query_over(Session& session);

struct StartResult
{
    bool        ok         = false;
    bool        busy       = false; // refused before sending: the printer is not idle
    int         error_code = -1;
    std::string error;              // English, for the log and the dialog
    std::string payload;            // the last start command sent, for the log and the tests
    int         auto_refill_set = -1; // what 2004 set before the start (1 on, 0 off), -1 when not sent
    bool        too_many_clients = false; // the printer refused to register us (its client table is full)
    int         register_attempts = 0;    // sessions opened for this start (more than 1 after "too many clients")
};
// Status check (up to busy_checks answers, busy_interval_ms apart, while the printer is busy), then
// - with a CANVAS and an auto-refill choice from the dialog - 2004, as ElegooSlicer sets it before every
// start (a refusal stops the start, as there), then 1020; one retry with bedlevel_force when the printer asks for leveling data and the person asked
// for leveling (ElegooSlicer does the same).
// The same flow over any way of sending one request and reading its answer: false with error set when
// the request was not sent or not answered. elegoo-link keeps one session per printer for status, commands
// and the print start; start_print() uses the hub's live session (ElegooCc2Monitor) this way and falls back
// to its own short-lived one only when that session cannot be had.
using CallFn = std::function<bool(int method, const std::string& params_json, Reply& reply, std::string& error)>;
StartResult start_print_over(const CallFn&                             call,
                             const std::map<std::string, std::string>& extended_info,
                             int                                       pc_bed_type,
                             const std::string&                        filename,
                             int                                       busy_checks      = 10,
                             int                                       busy_interval_ms = 1000);
StartResult start_print_over(Session&                                  session,
                             const std::map<std::string, std::string>& extended_info,
                             int                                       pc_bed_type,
                             const std::string&                        filename,
                             int                                       busy_checks      = 10,
                             int                                       busy_interval_ms = 1000);

// ---- networking (ElegooCc2Net.cpp) ----

// GET /system/info. Blocking; bounded by timeout_s.
// Why a connection test to the printer failed, in the terms a user can act on.
enum class ConnectFailure { None, Unreachable, HostNotFound, WrongCode, BadResponse };

// Sorts a failed /system/info request. `transport_error` is Http's error text (it ends in
// "[Error <curl code>]" for a curl failure), `http_status` the HTTP status (0 if none) and
// `api_error_code` the "error_code" of a JSON answer (0 if absent or zero).
ConnectFailure classify_connect_failure(const std::string& transport_error, unsigned http_status, int api_error_code);

// The nonzero "error_code" of a JSON body, else 0 (also for a body that is not JSON).
int system_info_error_code(const std::string& body);

// `failure`, when given, receives the class of a failure; `error` keeps the technical text for the log.
bool fetch_serial(const std::string& address, const std::string& token, std::string& serial, std::string& error, int timeout_s = 5,
                  ConnectFailure* failure = nullptr);

// The whole CANVAS read for a printer at `address`: serial, MQTT session, 1002, 2005.
CanvasQueryResult canvas_query(const std::string& address, const std::string& token,
                               const CanvasQueryOptions& opts = CanvasQueryOptions());

// The start command after an upload.
StartResult start_print(const std::string&                        address,
                        const std::string&                        token,
                        const std::map<std::string, std::string>& extended_info,
                        int                                       pc_bed_type,
                        const std::string&                        filename);

} // namespace ElegooCc2
} // namespace Slic3r

#endif
