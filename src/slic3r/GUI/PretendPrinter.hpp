#pragma once

// A pretend Bambu printer for a test copy, so an agent can open the Device tab's AMS panel and slot dialog without a
// real printer. This file has its samples (reports in the shape a printer sends), the check of a further report an
// agent feeds it, and the list of the commands the app would have sent to it.
//
// The printer itself is a MachineObject with no network agent, made pretend by MachineObject::make_pretend(), which
// works in agent test mode only and cannot be undone. Everything that would leave a pretend MachineObject ends in
// MachineObject::publish_json, which refuses it and notes it here; nothing about it is saved. Every name, serial
// number and address below is made up: 192.0.2.0/24 is the documentation range, which no host has.
//
// No wx and no app in here: the unit tests run it as it is.

#include <nlohmann/json_fwd.hpp>
#include <nlohmann/json.hpp>

#include <cstddef>
#include <mutex>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace PretendPrinter {

struct Sample
{
    const char* key;          // what an agent asks for: "x1c", "a1", "h2d", "h3c"
    const char* printer_type; // Bambu's model code
    const char* dev_id;       // no real serial number looks like it
    const char* dev_name;
    const char* dev_ip;
    const char* origin;       // where the report comes from, for the agent: made up, or a masked recording
};

const std::vector<Sample>& samples();
const Sample*              find_sample(const std::string& key); // nullptr for an unknown key

// The full status report of a sample, {"print": {"command": "push_status", "msg": 0, ...}}.
nlohmann::json sample_report(const Sample& sample);
// Its made-up answer to get_version: one module, a firmware version no printer has.
nlohmann::json sample_version(const Sample& sample);

// The one copy of two reports other code uses too: print.ams, print.vir_slot and part of print.device of a real H3C
// with an AMS 3H, every serial, tag, uuid and name replaced (bambu_ams_report_tests.cpp), and a made-up H2D push
// (AmsUiPreview.cpp).
const char* h3c_masked_print();
const char* h2d_made_up_push();

// A further report from an agent, checked: `report` is what may be fed on, `dropped` names what was taken out
// (addresses and links: print.net, print.ipcam.rtsp_url, any text with "://").
struct ReportCheck
{
    bool                     ok = false;
    std::string              why; // when not ok
    nlohmann::json           report;
    std::vector<std::string> dropped;
};
constexpr std::size_t MAX_REPORT_BYTES = 256 * 1024;
ReportCheck check_report(const nlohmann::json& report);

// `patch` laid over `base`: objects key by key, and a list whose entries all have an "id" entry by entry (an AMS unit,
// a tray), so a report can name just the slot that changed. Any other value replaces what was there.
void merge_report(nlohmann::json& base, const nlohmann::json& patch);

// One kind of command the app would have sent.
struct Command
{
    std::string    kind;            // "print/ams_filament_setting"
    int            count   = 0;
    int            last    = 0;     // number of the latest one, counted over all kinds from 1
    bool           secured = false; // a printer without Developer Mode would have dropped it as unsigned
    nlohmann::json detail;          // harmless fields of the latest one: slot, colour, temperatures
};

// One command of the latest ones: moves, heating and fans are all G-code lines, so the list by kind shows only the last.
struct Noted
{
    int            number = 0; // counted over all kinds from 1
    std::string    kind;
    nlohmann::json detail;
};

// The commands refused so far. Any thread.
class CommandLog
{
public:
    // Notes a payload publish_json was asked to send and returns its kind.
    std::string          note(const std::string& payload, bool secured);
    std::vector<Command> list() const; // the latest first
    std::vector<Noted>   recent() const; // the last MAX_RECENT commands, the latest first
    int                  total() const;
    void                 clear();

private:
    static constexpr std::size_t MAX_KINDS = 64, MAX_RECENT = 20;
    mutable std::mutex   m_mutex;
    std::vector<Command> m_commands;
    std::vector<Noted>   m_recent; // the latest last
    int                  m_total = 0;
};
CommandLog& command_log();

// Why automation may not work a control of the Bambu Device tab; an empty code when it may. A control there gives a
// printer its command at once, so it is worked in agent test mode only, and only while the printer the tab shows is the
// pretend one, whose commands end in the list above.
struct ControlRefusal
{
    std::string code, why;
};
// `selected` and `shown`: the printer selected in the app, and the one the page's controls speak to. Any pointer may be
// null and none is looked into, so one that is gone does no harm.
ControlRefusal control_refusal(bool test_mode, const void* pretend, const void* selected, const void* shown);

}}} // namespace Slic3r::GUI::PretendPrinter
