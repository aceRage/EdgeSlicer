// The U1 camera monitor gate (Utils/CameraMonitorGate): the Device page's live view keeps
// renewing camera.start_monitor behind a hidden tab, so a view started once ran for hours with
// nobody watching. These cases drive the gate with a fake clock: no printer, no page.

#include <catch2/catch.hpp>

#include "slic3r/Utils/CameraMonitorGate.hpp"

using namespace Slic3r::CameraMonitorGate;

TEST_CASE("Camera gate: a shown Device tab changes nothing", "[CameraMonitorGate]")
{
    Gate gate;
    CHECK(gate.page_visible());
    CHECK(gate.allow_start(0));
    gate.note_started("wan");
    for (long long t = 0; t <= 36000000; t += 300000) { // ten hours of renewals while shown
        CHECK(gate.allow_start(t));
        CHECK(gate.due_stop(t).empty());
    }
}

TEST_CASE("Camera gate: a tab hidden past the grace stops the monitor once", "[CameraMonitorGate]")
{
    Gate gate;
    gate.note_started("wan");
    gate.set_page_visible(false, 1000000);
    // A quick look at another tab: nothing happens.
    CHECK(gate.allow_start(1000000 + 119999));
    CHECK(gate.due_stop(1000000 + 119999).empty());
    // Two minutes hidden: one stop, then nothing more to stop.
    const auto stop = gate.due_stop(1000000 + 120000);
    REQUIRE(stop.size() == 1);
    CHECK(stop[0] == "wan");
    CHECK(gate.due_stop(1000000 + 125000).empty());
    CHECK(gate.hidden_for(1000000 + 125000) == 125000);
}

TEST_CASE("Camera gate: renewals behind a hidden tab are answered here", "[CameraMonitorGate]")
{
    Gate gate;
    gate.note_started("wan");
    gate.set_page_visible(false, 0);
    int sent = 0;
    for (long long t = 300000; t <= 36000000; t += 300000) // the page renews every 5 minutes
        if (gate.allow_start(t)) {
            ++sent;
            gate.note_started("wan");
        }
    CHECK(sent == 0);
    CHECK(gate.due_stop(36000000).size() == 1); // the one started before the tab was left
    CHECK(gate.due_stop(36000000).empty());
}

TEST_CASE("Camera gate: showing the tab again lets the next start through at once", "[CameraMonitorGate]")
{
    Gate gate;
    gate.note_started("wan");
    gate.set_page_visible(false, 0);
    CHECK(gate.due_stop(200000).size() == 1);
    CHECK_FALSE(gate.allow_start(250000));
    gate.set_page_visible(true, 260000);
    CHECK(gate.hidden_for(260000) == 0);
    CHECK(gate.allow_start(260000));
    gate.note_started("wan");
    CHECK(gate.due_stop(900000).empty());
    // Hidden again: the grace starts over.
    gate.set_page_visible(false, 1000000);
    CHECK(gate.due_stop(1000000 + 60000).empty());
    CHECK(gate.due_stop(1000000 + 120000).size() == 1);
}

TEST_CASE("Camera gate: a monitor the page stopped itself is not stopped again", "[CameraMonitorGate]")
{
    Gate gate;
    gate.note_started("wan");
    gate.note_started("lan");
    gate.note_stopped("wan");
    gate.set_page_visible(false, 0);
    const auto stop = gate.due_stop(120000);
    REQUIRE(stop.size() == 1);
    CHECK(stop[0] == "lan");

    Gate idle;
    idle.set_page_visible(false, 0);
    CHECK(idle.due_stop(10000000).empty()); // nothing was started: nothing to send
    idle.set_page_visible(false, 5000000);  // already hidden: the hidden time is kept
    CHECK(idle.hidden_for(10000000) == 10000000);
}
