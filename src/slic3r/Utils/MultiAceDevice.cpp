#include "MultiAceDevice.hpp"

#include <algorithm>
#include <sstream>

namespace Slic3r {
namespace MultiAce {

InboxStatus inbox_status_of(const Verdict& probe)
{
    InboxStatus s;
    switch (probe.outcome) {
    case Outcome::NoInbox: s.kind = InboxStatus::Kind::NoInbox; break;
    case Outcome::Ok:
        // classify_probe lets any answer but 404 through (an older web server answering 405, say): only a 2xx reply
        // says what is in the inbox.
        if (probe.status >= 200 && probe.status < 300) {
            s.kind = probe.pending ? InboxStatus::Kind::Waiting : InboxStatus::Kind::Empty;
            if (probe.pending)
                s.name = probe.pending_name;
        }
        break;
    default: break;
    }
    return s;
}

DeviceRead read_device(const std::string& origin, const Transport& transport, const std::function<bool()>& cancelled)
{
    DeviceRead d;
    d.read = read_loadout(origin, transport, cancelled);
    if (d.read.outcome == ReadOutcome::NetworkError || d.read.outcome == ReadOutcome::Cancelled)
        return d;
    if (cancelled && cancelled())
        return d;
    const Reply reply = transport(probe_request(origin), UploadProgressFn());
    d.inbox           = inbox_status_of(classify_probe(reply));
    return d;
}

std::string view_signature(const DeviceView& v, const InboxStatus& inbox)
{
    std::ostringstream o;
    o << v.mode << '|' << v.version << '|' << v.display_index_base << '|' << int(inbox.kind) << ':' << inbox.name;
    for (const UnitCard& u : v.units) {
        o << "|U" << u.ace << ',' << u.connected << ',' << u.protocol << ',' << int(u.humidity + 0.5) << ',' << u.dryer << ','
          << u.name;
        for (const SlotCell& c : u.slots)
            o << ";S" << c.slot << ',' << int(c.state) << ',' << int(c.source) << ',' << c.material << ',' << c.colour << ','
              << c.brand << ',' << c.subtype << ',' << c.status;
    }
    for (const HeadRow& h : v.heads)
        o << "|H" << h.head << ',' << int(h.feed) << ',' << h.ace << ',' << h.nozzle << ',' << h.material << ',' << h.colour << ','
          << h.loaded_ace << ',' << h.loaded_slot;
    return o.str();
}

int display_index(int index, int display_index_base) { return index + std::clamp(display_index_base, 0, 1); }

bool open_preflight_after_send(const std::string& setting) { return setting != "0" && setting != "false"; }

DeviceView make_view(const Loadout& loadout)
{
    DeviceView v;
    v.mode               = loadout.mode;
    v.version            = loadout.version;
    v.display_index_base = loadout.display_index_base;

    // ---- units ----
    for (int ace = 0; ace < ACE_COUNT; ++ace) {
        const Loadout::Unit* info = size_t(ace) < loadout.units.size() ? &loadout.units[size_t(ace)] : nullptr;
        UnitCard              card;
        card.ace = ace;
        bool listed = info != nullptr && info->listed;
        if (loadout.connected_known &&
            std::find(loadout.connected_aces.begin(), loadout.connected_aces.end(), ace) != loadout.connected_aces.end()) {
            listed         = true;
            card.connected = 1;
        } else if (loadout.connected_known) {
            card.connected = 0;
        }
        // The unit's own record wins over connected_aces (it is the newer, per-unit answer).
        if (info != nullptr && info->connected >= 0)
            card.connected = info->connected;
        if (info != nullptr) {
            card.protocol    = info->protocol;
            card.humidity    = info->humidity;
            card.temperature = info->temperature;
            card.dryer       = info->dryer;
            card.name        = info->name;
        }
        bool any_slot = false;
        for (int s = 0; s < SLOTS_PER_ACE; ++s) {
            SlotCell cell;
            cell.ace  = ace;
            cell.slot = s;
            cell.tool = tool_for_slot(ace, s);
            if (cell.tool >= 0 && size_t(cell.tool) < loadout.tools.size()) {
                const ToolSlot& t = loadout.tools[size_t(cell.tool)];
                cell.source       = t.source;
                cell.material     = t.material;
                cell.colour       = t.colour;
                cell.brand        = t.brand;
                cell.subtype      = t.subtype;
                cell.status       = t.status;
                if (t.hint())
                    cell.state = SlotCell::State::Hint;
                else if (t.loaded)
                    cell.state = SlotCell::State::Loaded;
                else if (t.empty_reported)
                    cell.state = SlotCell::State::Empty;
                if (cell.state != SlotCell::State::Unknown || !t.status.empty())
                    any_slot = true;
            }
            card.slots.push_back(std::move(cell));
        }
        // A unit nobody mentions (not listed, connected_aces says no, nothing in its slots) gets no card.
        if (listed || any_slot)
            v.units.push_back(std::move(card));
    }

    // ---- heads ----
    for (int h = 0; h < HEAD_COUNT; ++h) {
        HeadRow row;
        row.head                 = h;
        const Loadout::Head* hi  = size_t(h) < loadout.heads.size() ? &loadout.heads[size_t(h)] : nullptr;
        if (size_t(h) < loadout.head_nozzles.size())
            row.nozzle = loadout.head_nozzles[size_t(h)];
        if (hi != nullptr) {
            row.loaded_ace  = hi->loaded_ace;
            row.loaded_slot = hi->loaded_slot;
        }
        const ToolSlot* own = size_t(h) < loadout.tools.size() ? &loadout.tools[size_t(h)] : nullptr;
        const bool      has_own = own != nullptr && own->loaded && own->source == ToolSlot::Source::HandFed;
        if (has_own) {
            row.material = own->material;
            row.colour   = own->colour;
        }
        if (loadout.mode == "normal") {
            row.feed = HeadRow::Feed::Stock;
        } else if (loadout.mode == "head") {
            if (hi != nullptr && hi->feeder)
                row.feed = HeadRow::Feed::SideFeeder;
            else if (hi != nullptr && hi->ace >= 0) {
                row.feed = HeadRow::Feed::Unit;
                row.ace  = hi->ace;
            } else if (has_own)
                row.feed = HeadRow::Feed::SideFeeder;
        } else if (loadout.mode == "multi") {
            row.feed = (has_own || (hi != nullptr && hi->manual)) ? HeadRow::Feed::HandFed : HeadRow::Feed::AnyUnit;
        } else if (has_own) {
            row.feed = HeadRow::Feed::HandFed;
        }
        v.heads.push_back(std::move(row));
    }
    return v;
}

} // namespace MultiAce
} // namespace Slic3r
