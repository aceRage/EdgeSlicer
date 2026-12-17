#pragma once

// "Read from multiACE" (docs/wiki/U1-multiACE.md, step 3): what is loaded on a Snapmaker U1 running multiACE+, read
// over multiACE's published read-only HTTP interface and laid out as the 20 tools of EdgeSlicer's "Snapmaker U1 multiACE"
// profile, so the sidebar can fill the project's filaments from it. multiACE is separate software with its own licence;
// EdgeSlicer only sends it GET requests and contains none of its code. multiACE keeps the spool assignment: nothing
// here changes anything on the printer.
//
// The interface, as multiACE documents it for slicers (LOADOUT_API):
//   GET /multiace/api/version              answers on every version (used only to tell "old multiACE" from "none")
//   GET /multiace/api/preflight/livedata   live_slots [{ace, slot, material, color}] - only slots whose identity is
//                                          physically known (RFID tag, or set by the person); empty and guessed slots
//                                          are left out - and head_ctx {mode, manual_heads, feeders, head_nozzles, ...}
//   GET /multiace/api/state                the dashboard: aces[].slots[] with state, source (rfid / override /
//                                          derived), material, color, brand. "derived" = a label kept from an earlier
//                                          print, a hint only.
// Every index on the wire is 0-based; display_index_base (state) is added for what the person reads only.
//
// Tool numbering (the profile's, the same as multiACE's own Orca profile): T0 - T3 are the four heads, T4 + 4 * ace +
// slot is changer `ace`, slot `slot`. A head shows a spool of its own only when it is fed by hand (multi mode
// manual_heads) or by its side feeder (head mode feeders); any other head prints whatever multiACE swaps in, so its row
// stays as the project has it.
//
// Pure logic over JSON text, free of wx windows and sockets: tests/slic3rutils/multiace_loadout_tests.cpp runs every
// case with a fake transport.

#include <string>
#include <vector>

#include "MultiAceSend.hpp"
#include "libslic3r/FilamentSyncMatch.hpp"

namespace Slic3r {
namespace MultiAce {

constexpr int HEAD_COUNT  = 4;
constexpr int ACE_COUNT   = 4;
constexpr int SLOTS_PER_ACE = 4;
constexpr int TOOL_COUNT  = HEAD_COUNT + ACE_COUNT * SLOTS_PER_ACE; // 20, T0 - T19

// T4 + 4 * ace + slot; -1 when ace or slot is out of range.
int tool_for_slot(int ace, int slot);

std::string version_url(const std::string& origin);
std::string livedata_url(const std::string& origin);
std::string state_url(const std::string& origin);

// "#rrggbb" (lower case) from "#RRGGBB", "rrggbb", "#rrggbbaa" (alpha dropped), "#rgb" or an [r, g, b] list of 0..255.
// Empty for anything else.
std::string colour_of(const std::string& json_value);

struct ToolSlot
{
    enum class Kind { Head, ChangerSlot };
    enum class Source {
        None,     // nothing known: an empty slot, or a head multiACE feeds from a changer
        Rfid,     // read from the spool's tag
        Override, // set by the person on the printer
        Known,    // listed in live_slots (identity known) without a state record saying how
        HandFed,  // a head fed by hand or by its side feeder, set on the printer
        Derived,  // kept from an earlier print: a hint, not the spool
    };

    int         tool { -1 };
    Kind        kind { Kind::ChangerSlot };
    int         head { -1 }; // Head rows
    int         ace { -1 };  // ChangerSlot rows
    int         slot { -1 };
    bool        loaded { false };
    bool        empty_reported { false }; // the printer says there is no spool at the gate
    Source      source { Source::None };
    std::string material; // upper case, as the printer knows it ("PLA", "PETG")
    std::string colour;   // "#rrggbb" or empty
    std::string brand;
    std::string subtype;
    std::string status; // the printer's own word for a changer slot (/api/state "state"), may be empty

    // Reliable: from the spool or set by the person. A hint is shown but left out unless the person ticks it.
    bool reliable() const { return loaded && source != Source::Derived && source != Source::None; }
    bool hint() const { return loaded && source == Source::Derived; }
};

struct Loadout
{
    std::string mode;                   // "multi", "head", "normal", or empty when not reported
    std::string version;                // from /api/version, may be empty
    int         display_index_base { 1 }; // what the person reads: wire index + this
    bool        state_read { false };   // /api/state answered (hints and brands come from there)
    std::vector<int>    connected_aces; // empty with connected_known false: the printer could not tell
    bool                connected_known { false };
    std::vector<double> head_nozzles;   // per head, 0 = not reported
    std::vector<ToolSlot> tools;        // always TOOL_COUNT rows, T0 first

    // For the Device tab's multiACE tab (MultiAceDevice, step 5); Read from multiACE does not use them.
    struct Unit
    {
        bool        listed { false };  // /api/state lists the unit
        int         connected { -1 };  // its own "connected": 1, 0, or -1 not reported
        std::string protocol;
        double      humidity { -1. };  // -1 not reported
        double      temperature { -1. };
        std::string dryer;             // the dryer's state as the printer words it, may be empty
        std::string name;              // unit_name, the person's name for it on the printer, may be empty
    };
    struct Head
    {
        int  ace { -1 };          // head mode: head_ctx.head_ace (head -> unit), -1 none
        bool feeder { false };    // head mode: fed by the side feeder
        bool manual { false };    // multi mode: fed by hand
        int  loaded_ace { -1 };   // what the head holds now (head_source / toolheads[]), -1 not reported
        int  loaded_slot { -1 };
    };
    std::vector<Unit> units; // always ACE_COUNT
    std::vector<Head> heads; // always HEAD_COUNT

    int reliable_count() const;
    int hint_count() const;
    // Highest tool with a loaded spool (reliable, or a hint when `with_hints`), -1 when none.
    int highest_loaded(bool with_hints) const;
};

// Empty rows for T0 - T19.
std::vector<ToolSlot> empty_tools();

// The loadout from the two bodies. `state_body` may be empty (no /api/state, or it failed): no hints then.
// Unknown, missing or odd fields are skipped, never fatal; false only when `livedata_body` is not a JSON object.
bool parse_loadout(const std::string& livedata_body, const std::string& state_body, Loadout& out);

// The version text from /api/version: a string body, {"version": "..."} or {"multiace": "..."}. Empty when unreadable.
std::string version_of(const std::string& body);

// ---- reading it from the printer ----

enum class ReadOutcome {
    Ok,
    NoLoadout,    // livedata 404: no multiACE, or one older than the loadout interface (1.27)
    NormalMode,   // multiACE runs in "normal" mode: it does not feed the heads, nothing to read
    BadReply,     // livedata answered 200 with something that is not its JSON
    NetworkError, // no answer at all
    HttpError,    // any other answer
    Cancelled,
};

struct ReadResult
{
    ReadOutcome outcome { ReadOutcome::HttpError };
    unsigned    status { 0 };
    std::string error;  // NetworkError: the transport's text
    std::string detail; // the server's explanation (MultiAce::detail_of)
    bool        version_answered { false }; // /api/version answered 200 (multiACE is there, the loadout may be too new)
    Loadout     loadout;
};

// The three GETs, in order: version, livedata, state. Only GET requests, never anything else. A version request that
// gets no answer at all ends the read (the printer is not there); state failing only drops the hints. `cancelled` is
// asked between requests.
ReadResult read_loadout(const std::string& origin, const Transport& transport, const std::function<bool()>& cancelled = {});

// ---- filling the project ----

// The name a slot is matched to a preset under: "<brand> <material>[ <subtype>]", or "Generic <material>" with no brand.
// Empty when the material is unknown.
std::string preset_query_name(const ToolSlot& slot);

// The preset for a slot among `candidates` (FilamentSyncMatch rules: the exact name, then the same vendor and material
// with the closest default colour, then "Generic <material>"). A slot whose brand-and-material name finds nothing tries
// "Generic <material>" by name too. index -1: nothing fits, the filament keeps its preset.
FilamentSyncMatch::Match match_slot_preset(const std::vector<FilamentSyncMatch::Candidate>& candidates, const ToolSlot& slot);

struct FilamentChange
{
    size_t      index { 0 }; // 0-based filament index = tool number
    std::string colour;      // "#rrggbb", empty: keep the colour
    int         preset { -1 }; // index into the candidates, -1: keep the preset
};

struct ApplyPlan
{
    size_t                      filament_count { 0 };
    std::vector<FilamentChange> changes;
};

// What OK does. `take[t]`: the person kept tool t ticked (a missing entry counts as not ticked; rows that are not loaded
// are never taken). The count becomes the highest taken tool + 1, or stays at `current_count` when that is higher
// (filaments are never removed from a project that has objects, `may_shrink` false) - except that with `may_shrink`
// (an empty plate) it becomes exactly the highest taken tool + 1. Tools that are not taken keep their filament; ones the
// count adds keep the defaults the project gives a new filament. Never more than TOOL_COUNT, never less than 1.
ApplyPlan plan_apply(const Loadout& loadout, const std::vector<bool>& take, size_t current_count, bool may_shrink,
                     const std::vector<FilamentSyncMatch::Candidate>& candidates);

// The default ticks: reliable rows ticked, hints and everything else not.
std::vector<bool> default_take(const Loadout& loadout);

} // namespace MultiAce
} // namespace Slic3r
