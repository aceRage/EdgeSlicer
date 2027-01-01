// Windows include prologue: NotificationManager.hpp pulls in <wx/event.h>, which includes <windows.h>.
#ifdef WIN32
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <Windows.h>
#endif

#include <catch2/catch.hpp>

// Edge (mcp gaps PR-17): which links of a notification an agent may follow, and that widget_click presses none outside
// agent test mode. Nothing here runs the app.

#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/Mcp/McpArguments.hpp"
#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/NotificationManager.hpp"

#include "libslic3r/AgentTestMode.hpp"
#include "libslic3r/PrintBase.hpp"

#include <nlohmann/json.hpp>

#include <functional>
#include <set>
#include <string>

using nlohmann::json;
using namespace Slic3r::GUI;
using namespace Slic3r::GUI::Mcp;

namespace {

const NativeCommand& tool(const std::string& name)
{
    const NativeCommand* found = edge_commands().find(name);
    INFO(name);
    REQUIRE(found != nullptr);
    return *found;
}

// Counts the closures that would have reached the app and runs none.
struct NoUi : ToolContext
{
    int         ui_calls = 0;
    std::string id;
    json        run_ui(const std::function<json()>&) override
    {
        ++ui_calls;
        throw ToolFailure("no ui", {{"code", "no_ui"}});
    }
    json               observe_ui(const std::function<json()>& fn) override { return run_ui(fn); }
    const std::string& job_id() const override { return id; }
    bool               cancelled() const override { return false; }
    ToolResult         call_child(const std::string&, const json&) override { return ToolResult::error("no child"); }
    std::set<std::string> lineage() const override { return {}; }
    void                  set_journal_args(json) override {}
    void                  begin_operation() override {}
};

std::string code_of(const std::string& name, const json& args, ToolContext& ctx)
{
    try {
        tool(name).run(args, ctx);
    } catch (const ToolFailure& e) {
        return e.details.is_object() ? e.details.value("code", std::string()) : std::string();
    }
    return "ran";
}

} // namespace

TEST_CASE("a notification's button is pressed only in agent test mode", "[Mcp][McpProblems]")
{
    const Slic3r::AgentTestMode::ScopedForTests off(false);
    for (const char* ref : {"n1.link", "n1.more", "n1.close"}) {
        NoUi ctx;
        CHECK(validate_arguments(tool("widget_click").input_schema, json{{"ref", ref}}).empty());
        CHECK(code_of("widget_click", {{"ref", ref}}, ctx) == "not_test_mode");
        CHECK(ctx.ui_calls == 0);
    }
}

TEST_CASE("a notification's button takes a plain click", "[Mcp][McpProblems]")
{
    const Slic3r::AgentTestMode::ScopedForTests on(true);
    NoUi refused;
    CHECK(code_of("widget_click", {{"ref", "n1.link"}, {"button", "right"}}, refused) == "invalid_argument");
    CHECK(code_of("widget_click", {{"ref", "n1.link"}, {"button", "wheel"}, {"notches", 1}}, refused) == "invalid_argument");
    CHECK(refused.ui_calls == 0);
}

TEST_CASE("reading a plate's problems and the notifications changes nothing", "[Mcp][McpProblems]")
{
    for (const char* name : {"app_state", "plate_list"}) {
        INFO(name);
        CHECK(tool(name).read_only);
        CHECK(tool(name).guard == GuardClass::Inspect);
    }
}

TEST_CASE("an agent follows only links known to stay in the app", "[Mcp][McpProblems]")
{
    using Type = NotificationType;
    for (const Type type : {Type::ValidateError, Type::ValidateWarning, Type::SlicingError, Type::SlicingWarning, Type::SlicingSeriousWarning,
                            Type::RemovedSettingIgnored})
        CHECK(NotificationManager::link_refusal(type, -1).empty());
    for (const Type type : {Type::CustomNotification, Type::ExportFinished, Type::NewAppAvailable, Type::BBLUserPresetExceedLimit,
                            Type::PresetUpdateAvailable, Type::BBLPluginUpdateAvailable, Type::BBLPrinterConfigUpdateAvailable,
                            Type::DidYouKnowHint, Type::CrashReportOffer, Type::LanAccessCodeRejected, Type::PrintByObjectCaution,
                            Type::BBLSeqPrintInfo, Type::PrintHostUpload, Type::URLDownload}) {
        INFO(NotificationManager::type_name(type));
        CHECK_FALSE(NotificationManager::link_refusal(type, -1).empty());
    }
    // "Don't show again" stores a preference.
    CHECK_FALSE(NotificationManager::link_refusal(Type::SlicingWarning, Slic3r::PrintStateBase::SlicingInfillVibration).empty());
}

TEST_CASE("a text that may hold a printer's address or a download link is withheld", "[Mcp][McpProblems]")
{
    using Type = NotificationType;
    CHECK(NotificationManager::withholds_text(Type::PrintHostUpload));
    CHECK(NotificationManager::withholds_text(Type::URLDownload));
    CHECK(NotificationManager::withholds_text(Type::LanAccessCodeRejected));
    CHECK_FALSE(NotificationManager::withholds_text(Type::ValidateError));
    CHECK_FALSE(NotificationManager::withholds_text(Type::CustomNotification));
}
