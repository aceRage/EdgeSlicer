// The Device page's status keep-alive (Utils/StatusResubscribe): the page subscribes its printer
// objects once and never again while its heartbeats succeed, so a status stream that stops (a
// Klippy restart, a silently re-established session) froze it. These cases drive the keep-alive
// against a fake Moonraker behind its Transport: no broker, no printer, no network.

#include <catch2/catch.hpp>

#include "slic3r/Utils/StatusResubscribe.hpp"

#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace Slic3r::StatusResubscribe;
using nlohmann::json;

namespace {

// A Moonraker that keeps one subscription, answers a subscribe with the full status and can lose
// the subscription (Klippy restart). Answers come back at once, or later when `deferred` is set.
class FakeMoonraker : public Transport
{
public:
    json                                                         status = { { "extruder", { { "temperature", 215.0 } } } };
    bool                                                         subscribed { false };
    bool                                                         deferred { false };
    std::vector<std::string>                                     methods; // every request, in order
    std::vector<json>                                            pushed;  // what the page was given
    std::vector<std::pair<json, std::function<void(const json&)>>> waiting;

    bool send(const json& request, std::function<void(const json&)> on_result) override
    {
        const std::string method = request.value("method", std::string());
        methods.push_back(method);
        json answer = { { "jsonrpc", "2.0" }, { "result", "ok" } };
        if (method == "printer.objects.subscribe") {
            subscribed = true;
            answer     = { { "jsonrpc", "2.0" }, { "result", { { "eventtime", 1234.5 }, { "status", status } } } };
        }
        if (deferred)
            waiting.emplace_back(answer, std::move(on_result));
        else if (on_result)
            on_result(answer);
        return true;
    }
    void push_status(const json& note) override { pushed.push_back(note); }

    void answer_waiting()
    {
        auto w = std::move(waiting);
        waiting.clear();
        for (auto& a : w)
            if (a.second)
                a.second(a.first);
    }
    void klippy_restart() { subscribed = false; }
};

const json subscribe_request = { { "method", "printer.objects.subscribe" },
                                 { "params", { { "objects", { { "extruder", { "temperature" } }, { "print_stats", nullptr } } } } } };
const json filter_request    = { { "method", "printer.objects.setSubscribeFilter" },
                                 { "params", { { "objects", { { "extruder", { "temperature" } } } } } } };

} // namespace

TEST_CASE("Status keep-alive: answers become one status message", "[StatusResubscribe]")
{
    const json rpc = { { "jsonrpc", "2.0" }, { "id", 7 }, { "result", { { "eventtime", 10.0 }, { "status", { { "a", 1 } } } } } };
    const json note = status_notification_from_answer(rpc);
    REQUIRE(note.is_object());
    CHECK(note["method"] == "notify_status_update");
    REQUIRE(note["params"].size() == 2);
    CHECK(note["params"][0]["a"] == 1);
    CHECK(note["params"][1] == 10.0);

    // Moonraker_Mqtt hands its callbacks {"data": result}.
    const json own = { { "data", { { "status", { { "b", 2 } } } } }, { "method", "" } };
    REQUIRE(status_notification_from_answer(own).is_object());
    CHECK(status_notification_from_answer(own)["params"].size() == 1);

    CHECK(status_notification_from_answer(json({ { "status", { { "c", 3 } } } })).is_object()); // a bare result
    CHECK(status_notification_from_answer(json({ { "error", "timeout" } })).is_null());
    CHECK(status_notification_from_answer(json({ { "result", "ok" } })).is_null());
    CHECK(status_notification_from_answer(json(nullptr)).is_null());

    CHECK(is_subscribe_method("printer.objects.subscribe"));
    CHECK(is_subscribe_method("printer.objects.setSubscribeFilter"));
    CHECK_FALSE(is_subscribe_method("printer.objects.query"));
    CHECK_FALSE(is_subscribe_method("machine.heartbeat"));
}

TEST_CASE("Status keep-alive: nothing to replay before the page subscribed", "[StatusResubscribe]")
{
    auto         printer = std::make_shared<FakeMoonraker>();
    Resubscriber watch;
    watch.note_request(json({ { "method", "printer.objects.query" } }), 0);
    watch.note_notification("notify_klippy_ready", 0);
    watch.request_refresh("Device tab shown");
    CHECK_FALSE(watch.has_subscription());
    CHECK(watch.tick(120000, true, printer).empty());
    CHECK(printer->methods.empty());
}

TEST_CASE("Status keep-alive: Klippy ready re-subscribes and the page gets a snapshot", "[StatusResubscribe]")
{
    auto         printer = std::make_shared<FakeMoonraker>();
    Resubscriber watch;
    watch.note_request(subscribe_request, 0);
    watch.note_request(filter_request, 0);
    watch.note_status(1000);

    printer->klippy_restart();
    CHECK(watch.tick(2000, true, printer).empty()); // nothing asked yet, no stall yet

    watch.note_notification("notify_klippy_ready", 2500);
    const std::string why = watch.tick(2600, true, printer);
    CHECK(why == "Klippy ready");
    REQUIRE(printer->methods.size() == 2);
    CHECK(printer->methods[0] == "printer.objects.subscribe"); // the snapshot first
    CHECK(printer->methods[1] == "printer.objects.setSubscribeFilter");
    CHECK(printer->subscribed);
    REQUIRE(printer->pushed.size() == 1);
    CHECK(printer->pushed[0]["method"] == "notify_status_update");
    CHECK(printer->pushed[0]["params"][0]["extruder"]["temperature"] == 215.0);

    // Once is enough.
    CHECK(watch.tick(2700, true, printer).empty());
    CHECK(printer->methods.size() == 2);
}

TEST_CASE("Status keep-alive: a stalled stream is subscribed again after 30 s", "[StatusResubscribe]")
{
    auto         printer = std::make_shared<FakeMoonraker>();
    Resubscriber watch;
    watch.note_request(subscribe_request, 0);

    // Status flows every second for a minute: nothing to do.
    for (long long t = 1000; t <= 60000; t += 1000) {
        watch.note_status(t);
        CHECK(watch.tick(t, true, printer).empty());
    }
    // The stream stops (the page would freeze here, its heartbeats still green).
    CHECK(watch.tick(60000 + 29999, true, printer).empty());
    CHECK(watch.due(60000 + 30000).rfind("no status for 30 s", 0) == 0);
    CHECK_FALSE(watch.tick(60000 + 30000, true, printer).empty());
    REQUIRE(printer->methods.size() == 1);
    CHECK(printer->pushed.size() == 1);

    // Still silent: the next replay waits twice as long (60 s), not another 30 s.
    CHECK(watch.tick(90000 + 59999, true, printer).empty());
    CHECK_FALSE(watch.tick(90000 + 60000, true, printer).empty());
    CHECK(printer->methods.size() == 2);

    // The stream is back and busy: quiet again, and a new silence is caught after 30 s again.
    for (long long t = 151000; t <= 160000; t += 1000) {
        watch.note_status(t);
        CHECK(watch.tick(t, true, printer).empty());
    }
    CHECK(watch.stall_wait() == 30000);
    CHECK(watch.tick(160000 + 29999, true, printer).empty());
    CHECK_FALSE(watch.tick(160000 + 30000, true, printer).empty());
    CHECK(printer->methods.size() == 3);
}

TEST_CASE("Status keep-alive: an idle printer's sparse status is not a stall", "[StatusResubscribe]")
{
    // An idle U1 sends a status every 20-90 s. The first keep-alive replayed after every gap over
    // 30 s: up to 90 full-status subscribes an hour. A quiet stream waits 5 minutes now.
    auto         printer = std::make_shared<FakeMoonraker>();
    Resubscriber watch;
    watch.note_request(subscribe_request, 0);
    const long long gaps[] = { 20000, 45000, 90000, 35000, 70000, 60000, 85000, 40000 };
    long long       t      = 0;
    for (int round = 0; round < 10; ++round)
        for (long long gap : gaps) {
            for (long long tick = t + 5000; tick < t + gap; tick += 5000)
                CHECK(watch.tick(tick, true, printer).empty());
            t += gap;
            watch.note_status(t);
        }
    CHECK(printer->methods.empty()); // about an hour and a half of idle: nothing sent
    CHECK(watch.stall_wait() == 300000);
}

TEST_CASE("Status keep-alive: a silent idle printer is asked at most every 10 minutes", "[StatusResubscribe]")
{
    auto         printer = std::make_shared<FakeMoonraker>();
    Resubscriber watch;
    watch.note_request(subscribe_request, 0);
    watch.note_status(1000);
    std::vector<long long> replays;
    for (long long t = 5000; t <= 3600000; t += 5000) {
        if (!watch.tick(t, true, printer).empty()) {
            replays.push_back(t);
            watch.note_status(t); // the replay's snapshot reaches the page (Moonraker_Mqtt does this)
        }
    }
    // 5 min after the last status, then 10 min apart.
    REQUIRE(replays.size() >= 2);
    CHECK(replays[0] == 305000);
    CHECK(replays[1] - replays[0] == 600000);
    for (size_t i = 2; i < replays.size(); ++i)
        CHECK(replays[i] - replays[i - 1] == 600000);
    CHECK(replays.size() <= 6); // an hour: at most 6 subscribes (was up to 90)
}

TEST_CASE("Status keep-alive: Klippy ready and refreshes are not held back by the back-off", "[StatusResubscribe]")
{
    auto         printer = std::make_shared<FakeMoonraker>();
    Resubscriber watch;
    watch.note_request(subscribe_request, 0);
    // Several stall replays in a row: the stall wait is at its longest.
    for (long long t = 5000; t <= 2000000; t += 5000)
        watch.tick(t, true, printer);
    CHECK(watch.stall_wait() == 600000);
    const size_t sent = printer->methods.size();
    watch.note_notification("notify_klippy_ready", 2000100);
    CHECK(watch.tick(2000200, true, printer) == "Klippy ready");
    watch.request_refresh("Device tab shown");
    CHECK(watch.tick(2010000, true, printer) == "Device tab shown");
    CHECK(printer->methods.size() == sent + 2);
    CHECK(watch.stall_wait() == 600000); // asked-for replays do not change the stall back-off
}

TEST_CASE("Status keep-alive: a print that ends goes back to the quiet wait", "[StatusResubscribe]")
{
    auto         printer = std::make_shared<FakeMoonraker>();
    Resubscriber watch;
    watch.note_request(subscribe_request, 0);
    for (long long t = 1000; t <= 60000; t += 250) // printing: four a second
        watch.note_status(t);
    CHECK(watch.stall_wait() == 30000);
    watch.note_status(100000); // done: sparse status from here on
    watch.note_status(160000);
    CHECK(watch.stall_wait() == 300000);
    CHECK(watch.tick(160000 + 299999, true, printer).empty());
    CHECK_FALSE(watch.tick(160000 + 300000, true, printer).empty());
}

TEST_CASE("Status keep-alive: waits while disconnected", "[StatusResubscribe]")
{
    auto         printer = std::make_shared<FakeMoonraker>();
    Resubscriber watch;
    watch.note_request(subscribe_request, 0);
    watch.request_refresh("MQTT session reconnected");
    CHECK(watch.tick(100000, false, printer).empty());
    CHECK(printer->methods.empty());
    CHECK(watch.tick(100500, true, printer) == "MQTT session reconnected");
    CHECK(printer->methods.size() == 1);
}

TEST_CASE("Status keep-alive: refreshes asked for in a burst send once", "[StatusResubscribe]")
{
    auto         printer = std::make_shared<FakeMoonraker>();
    Resubscriber watch;
    watch.note_request(subscribe_request, 0);
    watch.note_status(500);

    watch.request_refresh("Device tab shown");
    CHECK(watch.tick(1000, true, printer) == "Device tab shown");
    watch.note_status(1100);
    watch.request_refresh("Device tab shown"); // the user flicks tabs
    CHECK(watch.tick(2000, true, printer).empty());
    CHECK(watch.tick(4000, true, printer) == "Device tab shown");
    CHECK(printer->methods.size() == 2);

    // Klippy ready is never held back.
    watch.note_notification("notify_klippy_ready", 4100);
    CHECK(watch.tick(4200, true, printer) == "Klippy ready");
}

TEST_CASE("Status keep-alive: a late answer still reaches the page", "[StatusResubscribe]")
{
    auto printer      = std::make_shared<FakeMoonraker>();
    printer->deferred = true;
    Resubscriber watch;
    watch.note_request(subscribe_request, 0);
    watch.note_notification("notify_klippy_ready", 10);
    {
        // The caller's handle goes away before the answer comes (Moonraker_Mqtt builds one per tick).
        std::shared_ptr<Transport> handle = printer;
        CHECK(watch.tick(20, true, handle) == "Klippy ready");
    }
    CHECK(printer->pushed.empty());
    printer->answer_waiting();
    CHECK(printer->pushed.size() == 1);
}

TEST_CASE("Status keep-alive: only a filter seen still gives a snapshot", "[StatusResubscribe]")
{
    // Moonraker_Mqtt's sw_SetSubscribeFilter goes out as printer.objects.subscribe, but a page
    // speaking straight JSON-RPC may only have set a filter: its answer is used if it has status.
    class FilterAnswers : public FakeMoonraker
    {
    public:
        bool send(const json& request, std::function<void(const json&)> on_result) override
        {
            methods.push_back(request.value("method", std::string()));
            on_result(json({ { "result", { { "status", { { "heater_bed", { { "temperature", 60 } } } } } } } }));
            return true;
        }
    };
    auto         printer = std::make_shared<FilterAnswers>();
    Resubscriber watch;
    watch.note_request(filter_request, 0);
    watch.request_refresh("Device tab shown");
    CHECK_FALSE(watch.tick(10, true, printer).empty());
    REQUIRE(printer->methods.size() == 1);
    CHECK(printer->methods[0] == "printer.objects.setSubscribeFilter");
    CHECK(printer->pushed.size() == 1);
}

TEST_CASE("Status keep-alive: a disconnect forgets the page's subscription", "[StatusResubscribe]")
{
    auto         printer = std::make_shared<FakeMoonraker>();
    Resubscriber watch;
    watch.note_request(subscribe_request, 0);
    watch.note_request(json({ { "method", "printer.objects.subscribe" } }), 0); // the newest one wins, params or not
    watch.forget();
    CHECK_FALSE(watch.has_subscription());
    CHECK(watch.tick(1000000, true, printer).empty());
    CHECK(printer->methods.empty());
}
