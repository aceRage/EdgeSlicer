#pragma once

// The multiACE tab of the Device tab (docs/wiki/U1-multiACE.md, step 5): what multiACE+ on a Snapmaker U1 reports about
// its changers (up to four units of four slots), the heads they feed, and whether a sent file is waiting for the
// preflight. Read-only: the same GET requests as Read from multiACE (MultiAceLoadout) plus the inbox status
//   GET /multiace/api/preflight/inbox   {pending, name, size, ts}   (404: a multiACE without the slicer inbox)
// multiACE is separate software with its own licence; EdgeSlicer only reads its published HTTP interface.
//
// Pure logic, free of wx windows and sockets: tests/slic3rutils/multiace_device_tests.cpp runs it with a fake transport.

#include <functional>
#include <string>
#include <vector>

#include "MultiAceLoadout.hpp"
#include "MultiAceSend.hpp"

namespace Slic3r {
namespace MultiAce {

// ---- the inbox ----

struct InboxStatus
{
    enum class Kind {
        Unknown, // not asked, no answer, or an answer that says nothing
        Empty,   // the inbox is there and holds no file
        Waiting, // a file waits for the preflight
        NoInbox, // 404: this multiACE has no slicer inbox (older than 0.99.8b)
    };
    Kind        kind { Kind::Unknown };
    std::string name; // Waiting: the file's name as multiACE stored it (may be empty)
};

// From the probe's verdict (MultiAce::classify_probe of GET /api/preflight/inbox).
InboxStatus inbox_status_of(const Verdict& probe);

// ---- reading ----

struct DeviceRead
{
    ReadResult  read;  // version, livedata, state (MultiAce::read_loadout)
    InboxStatus inbox; // left Unknown when the printer did not answer at all
};

// read_loadout, then the inbox status. Only GET requests. The inbox is not asked when the printer gave no answer or
// the read was cancelled.
DeviceRead read_device(const std::string& origin, const Transport& transport, const std::function<bool()>& cancelled = {});

// ---- what the tab shows ----

struct SlotCell
{
    enum class State {
        Empty,   // the printer says no spool is at the gate
        Loaded,  // a spool whose identity is known (tag, set on the printer)
        Hint,    // a label kept from an earlier print: shown, but not the spool for certain
        Unknown, // nothing reported for this slot
    };
    int              ace { -1 };
    int              slot { -1 };
    int              tool { -1 }; // the profile's tool: T4 + 4 * ace + slot
    State            state { State::Unknown };
    ToolSlot::Source source { ToolSlot::Source::None };
    std::string      material;
    std::string      colour; // "#rrggbb" or empty
    std::string      brand;
    std::string      subtype;
    std::string      status; // the printer's own word for the slot ("ready", "empty", ...), may be empty
};

struct UnitCard
{
    int                   ace { -1 };
    int                   connected { -1 }; // 1 connected, 0 not connected, -1 the printer did not say
    std::string           protocol;
    double                humidity { -1. }; // %, -1 not reported (only ACE 2 units report it)
    double                temperature { -1. };
    std::string           dryer;
    std::string           name; // the person's name for the unit on the printer, may be empty
    std::vector<SlotCell> slots; // always SLOTS_PER_ACE, slot 0 first
};

struct HeadRow
{
    enum class Feed {
        Unknown,    // mode not reported
        AnyUnit,    // multi mode: slot N of any unit feeds head N
        Unit,       // head mode: the unit in `ace` feeds this head
        SideFeeder, // head mode: the printer's own side feeder, one colour
        HandFed,    // multi mode: fed by hand, one colour
        Stock,      // normal mode: multiACE does not feed the heads
    };
    int         head { -1 };
    Feed        feed { Feed::Unknown };
    int         ace { -1 };       // Unit: the unit (0-based)
    double      nozzle { 0. };    // mm, 0 not reported
    std::string material;         // SideFeeder / HandFed: what it holds
    std::string colour;
    int         loaded_ace { -1 }; // what the head holds now, when the printer says (0-based)
    int         loaded_slot { -1 };
};

struct DeviceView
{
    std::string           mode;    // "multi", "head", "normal" or empty
    std::string           version; // may be empty
    int                   display_index_base { 1 }; // add to every index the person reads
    std::vector<UnitCard> units;   // the units worth a card, ace order (see make_view)
    std::vector<HeadRow>  heads;   // always HEAD_COUNT
};

// The tab's content from a loadout. A unit gets a card when the printer lists it (state or connected_aces) or reports
// any of its slots; a printer that lists none at all gets no cards.
DeviceView make_view(const Loadout& loadout);

// A text that changes whenever anything the tab draws changes (the view and the inbox): the tab redraws only then, so
// the 10 s refresh does not rebuild an unchanged tab.
std::string view_signature(const DeviceView& view, const InboxStatus& inbox);

// What the person reads for a 0-based index ("1" for 0 with a display base of 1).
int display_index(int index, int display_index_base);

// The preflight opens by itself after an accepted Send to multiACE unless the app setting
// [multiace] open_preflight_after_send is "0" (default: open).
bool open_preflight_after_send(const std::string& setting);

} // namespace MultiAce
} // namespace Slic3r
