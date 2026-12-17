// Plugin lifecycle events from EdgeSlicer's own send paths (no Orca site): the phone hub's
// RemoteSend::run. Built only with EDGE_PYTHON_PLUGINS ON (tests/slic3rutils/CMakeLists.txt); in an
// OFF build the fire sites compile to nothing. No printer is contacted: the sends here are plain
// Prepared values and a Sink the test owns, nothing is uploaded.

#include <catch2/catch.hpp>

#include <libslic3r/LifecycleEvents.hpp>
#include <libslic3r/LifecycleFire.hpp>
#include <slic3r/GUI/RemoteSend.hpp>

#include <mutex>
#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::GUI;

namespace {

struct Seen
{
    LifecycleEvent   event;
    std::string      name;
    std::string      device_id;
    std::string      source;
    std::string      msg;
    LifecycleEvtCode code;
};

struct ScopedRecorder
{
    std::mutex        mutex;
    std::vector<Seen> events;

    ScopedRecorder()
    {
        set_lifecycle_hook_fn([this](LifecycleEvent event, const LifecycleEventContext& ctx) {
            std::lock_guard<std::mutex> lock(mutex);
            events.push_back({event, ctx.name, ctx.device_id, ctx.source, ctx.msg, ctx.code});
        });
    }
    ~ScopedRecorder() { set_lifecycle_hook_fn(nullptr); }

    std::vector<Seen> take()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return events;
    }
};

RemoteSend::Prepared bambu(const std::string& mode)
{
    RemoteSend::Prepared p;
    p.kind                = "bambu";
    p.mode                = mode;
    p.printer_id          = "01P00A000000001";
    p.params.project_name = "Benchy plate 1";
    p.params.filename     = "C:/Users/someone/AppData/Local/Temp/plate_1.gcode.3mf";
    return p;
}

} // namespace

TEST_CASE("Send events: the phone hub names each send the way Orca would", "[PluginEvents][SendEvents]")
{
    SECTION("a Bambu print is a PrintJob, an upload a SendJob")
    {
        RemoteSend::LifecyclePlan print = RemoteSend::lifecycle_plan(bambu("print"));
        CHECK(print.fire);
        CHECK(print.started == static_cast<int>(LifecycleEvent::PrintJobStarted));
        CHECK(print.finished == static_cast<int>(LifecycleEvent::PrintJobFinished));
        CHECK(print.name == "Benchy plate 1");
        CHECK(print.device_id == "01P00A000000001");
        CHECK(print.source == "phone_hub:bambu");

        RemoteSend::LifecyclePlan upload = RemoteSend::lifecycle_plan(bambu("upload"));
        CHECK(upload.started == static_cast<int>(LifecycleEvent::SendJobStarted));
        CHECK(upload.finished == static_cast<int>(LifecycleEvent::SendJobFinished));
    }
    SECTION("without a project name the file name is used, never its folder")
    {
        RemoteSend::Prepared p = bambu("print");
        p.params.project_name.clear();
        const RemoteSend::LifecyclePlan plan = RemoteSend::lifecycle_plan(p);
        CHECK(plan.name == "plate_1.gcode.3mf");
    }
    SECTION("a print host and the Snapmaker on the LAN are uploads")
    {
        RemoteSend::Prepared host;
        host.kind               = "printhost";
        host.mode               = "print";
        host.printer_id         = "ph:abc";
        host.upload.upload_path = "subfolder/cube.gcode";
        RemoteSend::LifecyclePlan plan = RemoteSend::lifecycle_plan(host);
        CHECK(plan.started == static_cast<int>(LifecycleEvent::UploadStarted));
        CHECK(plan.finished == static_cast<int>(LifecycleEvent::UploadFinished));
        CHECK(plan.name == "cube.gcode");
        CHECK(plan.source == "phone_hub:print_host");
        CHECK(plan.device_id == "ph:abc");

        RemoteSend::Prepared lan;
        lan.kind         = "snapmaker";
        lan.mode         = "upload";
        lan.printer_id   = "sm:u1";
        lan.lan_filename = "u1_cube.gcode";
        lan.from_record  = true;
        plan             = RemoteSend::lifecycle_plan(lan);
        CHECK(plan.started == static_cast<int>(LifecycleEvent::UploadStarted));
        CHECK(plan.name == "u1_cube.gcode");
        CHECK(plan.source == "phone_hub:snapmaker_lan:reprint");
    }
    SECTION("a dry run fires nothing")
    {
        RemoteSend::Prepared p = bambu("print");
        p.dry_run              = true;
        CHECK_FALSE(RemoteSend::lifecycle_plan(p).fire);
    }
}

TEST_CASE("Send events: Started at once, Finished once, the error masked", "[PluginEvents][SendEvents]")
{
    ScopedRecorder recorder;

    int                 done_calls = 0;
    bool                last_ok    = true;
    RemoteSend::Sink    sink;
    sink.progress = [](int, const std::string&) {};
    sink.done     = [&](bool ok, const std::string&, const nlohmann::json&) {
        ++done_calls;
        last_ok = ok;
    };

    RemoteSend::Prepared host;
    host.kind               = "printhost";
    host.mode               = "print";
    host.printer_id         = "host";
    host.upload.upload_path = "cube.gcode";
    RemoteSend::Sink wrapped = RemoteSend::with_lifecycle_events(host, sink);

    std::vector<Seen> seen = recorder.take();
    REQUIRE(seen.size() == 1);
    CHECK(seen[0].event == LifecycleEvent::UploadStarted);
    CHECK(seen[0].name == "cube.gcode");
    CHECK(seen[0].device_id == "host");
    CHECK(seen[0].code == LifecycleEvtCode::Ok);

    wrapped.done(false, "upload to http://user:secret@192.0.2.10:7125/server/files?apikey=abc failed", nlohmann::json::object());
    wrapped.done(true, "", nlohmann::json::object());
    CHECK(done_calls == 2); // the send's own sink is never swallowed
    CHECK(last_ok);

    seen = recorder.take();
    REQUIRE(seen.size() == 2);
    CHECK(seen[1].event == LifecycleEvent::UploadFinished);
    CHECK(seen[1].code == LifecycleEvtCode::Error);
    CHECK(seen[1].msg.find("secret") == std::string::npos);
    CHECK(seen[1].msg.find("apikey") == std::string::npos);
    CHECK(seen[1].msg.find("192.0.2.10:7125/server/files") != std::string::npos);
}

TEST_CASE("Send events: a dry run passes the sink on untouched", "[PluginEvents][SendEvents]")
{
    ScopedRecorder       recorder;
    RemoteSend::Prepared p = bambu("upload");
    p.dry_run              = true;
    int              done_calls = 0;
    RemoteSend::Sink sink;
    sink.done = [&](bool, const std::string&, const nlohmann::json&) { ++done_calls; };
    RemoteSend::Sink wrapped = RemoteSend::with_lifecycle_events(p, sink);
    wrapped.done(true, "", nlohmann::json::object());
    CHECK(done_calls == 1);
    CHECK(recorder.take().empty());
}

TEST_CASE("Send events: no hook, no payload and no failure", "[PluginEvents][SendEvents]")
{
    set_lifecycle_hook_fn(nullptr);
    int              done_calls = 0;
    RemoteSend::Sink sink;
    sink.done                = [&](bool, const std::string&, const nlohmann::json&) { ++done_calls; };
    RemoteSend::Sink wrapped = RemoteSend::with_lifecycle_events(bambu("print"), sink);
    wrapped.done(true, "", nlohmann::json::object());
    CHECK(done_calls == 1);
}
