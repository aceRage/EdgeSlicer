// Canvas ImGui names for widget_list (OrcaSlicer #18434, Edge cut): the recorder, the names Edge's
// 3D view gives its buttons, menus and sliders, and the listed eye and disabled states.
// Test names contain no commas.

#include <catch2/catch.hpp>

#include "slic3r/GUI/ImGuiWrapper.hpp"
#include "slic3r/GUI/Mcp/UiRefs.hpp"

#include <imgui/imgui.h>
#ifndef IMGUI_DEFINE_MATH_OPERATORS
#define IMGUI_DEFINE_MATH_OPERATORS
#endif
#include <imgui/imgui_internal.h>

#include <wx/app.h>
#include <wx/init.h>

#include <algorithm>
#include <string>
#include <vector>

using namespace Slic3r::GUI;
using namespace Slic3r::GUI::Mcp;

namespace {

void begin_headless_frame()
{
    ImGuiIO& io     = ImGui::GetIO();
    io.DisplaySize  = ImVec2(640.f, 480.f);
    io.DeltaTime    = 1.f / 60.f;
    unsigned char* pixels = nullptr;
    int            width = 0, height = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
    ImGui::NewFrame();
}

void ensure_wx_app()
{
    if (wxApp::GetInstance() == nullptr) {
        wxApp::SetInstance(new wxApp());
        static wxChar  arg0[] = wxT("slic3rutils_tests");
        static wxChar* argv[] = {arg0, nullptr};
        static int     argc   = 1;
        REQUIRE(wxEntryStart(argc, argv));
    }
}

// One headless frame with a single named button in its own window.
void draw_named_button_frame(ImGuiWrapper& imgui, const std::string& name)
{
    begin_headless_frame();
    imgui.begin(std::string("OwnerTestWindow"), ImGuiWindowFlags_NoTitleBar);
    ImGui::Button("##owner_test");
    imgui.record_named_item(name);
    imgui.end();
    imgui.end_frame();
}

const ImGuiWrapper::RecordedItem* find_named(const std::vector<ImGuiWrapper::RecordedItem>& items, const std::string& name)
{
    for (const ImGuiWrapper::RecordedItem& item : items)
        if (item.name == name)
            return &item;
    return nullptr;
}

} // namespace

TEST_CASE("Mcp: imgui labels drop hashes and name a window by its shown title", "[Mcp][Edge]")
{
    CHECK(clean_imgui_label("X-Ray##view") == "X-Ray");
    CHECK(imgui_label_name("##Fit in all view") == "Fit in all view");
    CHECK(imgui_window_label("ViewOptionsFlyout/##body_1A2B3C4D") == "ViewOptionsFlyout");
}

TEST_CASE("Mcp: snapshot text names canvas imgui buttons menus and sliders", "[Mcp][Edge]")
{
    UiNode window;
    window.ref   = "-";
    window.kind  = "imgui_window";
    window.label = "View options menu";
    window.depth = 2;
    UiNode fit;
    fit.ref   = "g1";
    fit.kind  = "imgui";
    fit.cls   = "button";
    fit.name  = "Fit in all view";
    fit.window = "Fit in all view";
    fit.depth = 3;
    UiNode eye;
    eye.ref     = "g2";
    eye.kind    = "imgui";
    eye.cls     = "checkbox";
    eye.label   = "X-Ray";
    eye.window  = "View options menu";
    eye.checked = 1;
    eye.depth   = 3;
    UiNode grey;
    grey.ref     = "g3";
    grey.kind    = "imgui";
    grey.cls     = "checkbox";
    grey.label   = "Surface Collision";
    grey.window  = "View options menu";
    grey.checked = 0;
    grey.enabled = false;
    grey.depth   = 3;
    UiNode layers;
    layers.ref   = "g4";
    layers.kind  = "imgui";
    layers.cls   = "slider";
    layers.name  = "Layers slider";
    layers.value = "1-20";
    layers.window = "Layers slider";
    layers.depth = 3;
    UiNode moves;
    moves.ref   = "g5";
    moves.kind  = "imgui";
    moves.cls   = "slider";
    moves.name  = "Moves slider";
    moves.value = "42";
    moves.window = "Moves slider";
    moves.depth = 3;
    const std::string out = format_snapshot({window, fit, eye, grey, layers, moves}, 0);
    CHECK(out.find("Fit in all view") != std::string::npos);
    CHECK(out.find("View options menu") != std::string::npos);
    CHECK(out.find("Layers slider") != std::string::npos);
    CHECK(out.find("Moves slider") != std::string::npos);
    CHECK(out.find("[checked]") != std::string::npos);
    CHECK(out.find("[unchecked]") != std::string::npos);
    CHECK(out.find("[disabled]") != std::string::npos);
    CHECK(out.find(" = \"1-20\"") != std::string::npos);
}

TEST_CASE("Mcp: the imgui recorder names canvas controls and reads eye and disabled states", "[Mcp][Edge]")
{
    ensure_wx_app();
    ImGuiWrapper imgui;
    int          owner = 0;
    imgui.set_item_recording(true);
    imgui.set_frame_owner(&owner);
    if (ImGuiContext* ctx = ImGui::GetCurrentContext()) {
        ctx->TestEngineHookItems = true;
        ctx->TestEngine          = &imgui;
    }
    begin_headless_frame();

    imgui.begin(std::string("FitCameraButtonWindow"), ImGuiWindowFlags_NoTitleBar);
    imgui.name_window("Fit in all view");
    ImGui::Button("##fit");
    imgui.record_named_item("Fit in all view");
    imgui.end();

    imgui.begin(std::string("ViewOptionsButtonWindow"), ImGuiWindowFlags_NoTitleBar);
    imgui.name_window("View options");
    ImGui::Button("##eye");
    imgui.record_named_item("View options", "button", 1);
    imgui.end();

    imgui.begin(std::string("ViewOptionsFlyout"), ImGuiWindowFlags_NoTitleBar);
    imgui.name_window("View options menu");
    bool xray = true;
    imgui.checkbox("X-Ray", xray);
    imgui.record_named_item("X-Ray", "checkbox", xray ? 1 : 0);
    ImGui::PushItemFlag(ImGuiItemFlags_Disabled, true);
    bool collision = false;
    imgui.checkbox("Surface Collision", collision);
    imgui.record_named_item("Surface Collision", "checkbox", collision ? 1 : 0);
    ImGui::PopItemFlag();
    imgui.end();

    imgui.begin(std::string("laysers_slider"), ImGuiWindowFlags_NoTitleBar);
    imgui.name_window("Layers slider");
    const ImVec2 at = ImGui::GetCursorScreenPos();
    imgui.record_named_item("Layers slider", "slider", at, ImVec2(at.x + 40.f, at.y + 120.f), -1, "1-20");
    imgui.end();

    imgui.begin(std::string("moves_slider"), ImGuiWindowFlags_NoTitleBar);
    imgui.name_window("Moves slider");
    const ImVec2 moves_at = ImGui::GetCursorScreenPos();
    imgui.record_named_item("Moves slider", "slider", moves_at, ImVec2(moves_at.x + 120.f, moves_at.y + 24.f), -1, "42");
    imgui.end();

    imgui.end_frame();

    const auto items = imgui.recorded_items(&owner);
    const ImGuiWrapper::RecordedItem* fit = find_named(items, "Fit in all view");
    REQUIRE(fit != nullptr);
    CHECK(fit->window_name == "Fit in all view");

    const ImGuiWrapper::RecordedItem* view = find_named(items, "View options");
    REQUIRE(view != nullptr);
    CHECK((view->flags & ImGuiItemStatusFlags_Checked) != 0);

    const ImGuiWrapper::RecordedItem* xray_item = find_named(items, "X-Ray");
    REQUIRE(xray_item != nullptr);
    CHECK(xray_item->window_name == "View options menu");
    CHECK((xray_item->flags & ImGuiItemStatusFlags_Checked) != 0);
    CHECK_FALSE(xray_item->disabled);

    const ImGuiWrapper::RecordedItem* collision_item = find_named(items, "Surface Collision");
    REQUIRE(collision_item != nullptr);
    CHECK((collision_item->flags & ImGuiItemStatusFlags_Checked) == 0);
    CHECK(collision_item->disabled);

    const ImGuiWrapper::RecordedItem* layers = find_named(items, "Layers slider");
    REQUIRE(layers != nullptr);
    CHECK(layers->kind == "slider");
    CHECK(layers->value == "1-20");
    CHECK(layers->window_name == "Layers slider");

    const ImGuiWrapper::RecordedItem* moves = find_named(items, "Moves slider");
    REQUIRE(moves != nullptr);
    CHECK(moves->value == "42");

    imgui.set_item_recording(false);
}

TEST_CASE("Mcp: a view option keeps its untranslated name beside its translated label", "[Mcp][Edge]")
{
    ensure_wx_app();
    ImGuiWrapper imgui;
    int          owner = 0;
    imgui.set_item_recording(true);
    if (ImGuiContext* ctx = ImGui::GetCurrentContext()) {
        ctx->TestEngineHookItems = true;
        ctx->TestEngine          = &imgui;
    }
    imgui.set_frame_owner(&owner);
    begin_headless_frame();
    imgui.begin(std::string("ViewOptionsFlyout"), ImGuiWindowFlags_NoTitleBar);
    imgui.name_window("View options menu");
    // As GLCanvas3D::_render_view_options() does in a German UI: the translated label is drawn, the
    // untranslated name is recorded.
    bool xray = true;
    const std::string translated = "R\xc3\xb6ntgenansicht"; // UTF-8, escaped to keep the source ASCII
    imgui.bbl_checkbox(wxString::FromUTF8(translated.c_str()), xray);
    imgui.record_named_item("X-Ray", "checkbox", xray ? 1 : 0);
    imgui.end();
    imgui.end_frame();

    const auto items = imgui.recorded_items(&owner);
    const ImGuiWrapper::RecordedItem* item = find_named(items, "X-Ray");
    REQUIRE(item != nullptr);
    CHECK(clean_imgui_label(item->label) == translated);
    CHECK(item->kind == "checkbox");
    CHECK((item->flags & ImGuiItemStatusFlags_Checked) != 0);
    // The name went onto the checkbox's own record (it holds the label above), not onto a second one.
    CHECK(std::count_if(items.begin(), items.end(), [](const ImGuiWrapper::RecordedItem& i) { return i.name == "X-Ray"; }) == 1);

    imgui.set_item_recording(false);
}

TEST_CASE("Mcp: a frame drawn without an owner is not published under the canvas that drew last", "[Mcp][Edge]")
{
    ensure_wx_app();
    ImGuiWrapper imgui;
    int          prepare = 0, showcase = 0;
    imgui.set_item_recording(true);
    if (ImGuiContext* ctx = ImGui::GetCurrentContext()) {
        ctx->TestEngineHookItems = true;
        ctx->TestEngine          = &imgui;
    }

    // The Prepare canvas draws a frame of its own.
    imgui.set_frame_owner(&prepare);
    draw_named_button_frame(imgui, "Fit in all view");
    REQUIRE(find_named(imgui.recorded_items(&prepare), "Fit in all view") != nullptr);

    // A frame whose drawer names no owner (GUI_App's start-up frame, or the Showcase view before it set one).
    draw_named_button_frame(imgui, "Showcase control");
    const auto prepare_items = imgui.recorded_items(&prepare);
    CHECK(find_named(prepare_items, "Fit in all view") != nullptr);
    CHECK(find_named(prepare_items, "Showcase control") == nullptr);
    CHECK(imgui.recorded_items(nullptr).empty());

    // The Showcase view names itself: its items are its own and Prepare's stay as they were.
    imgui.set_frame_owner(&showcase);
    draw_named_button_frame(imgui, "Showcase control");
    CHECK(find_named(imgui.recorded_items(&showcase), "Showcase control") != nullptr);
    CHECK(find_named(imgui.recorded_items(&prepare), "Showcase control") == nullptr);
    CHECK(find_named(imgui.recorded_items(&prepare), "Fit in all view") != nullptr);

    imgui.set_item_recording(false);
}

TEST_CASE("Mcp: the imgui recorder tells an input and what it shows but no password", "[Mcp][Edge][McpKeys]")
{
    ensure_wx_app();
    ImGuiWrapper imgui;
    int          owner = 0;
    imgui.set_item_recording(true);
    imgui.set_frame_owner(&owner);
    if (ImGuiContext* ctx = ImGui::GetCurrentContext()) {
        ctx->TestEngineHookItems = true;
        ctx->TestEngine          = &imgui;
    }
    begin_headless_frame();
    ImGui::SetNextWindowSize(ImVec2(400.f, 400.f)); // an item out of its window's visible part reports nothing
    imgui.begin(std::string("Panel"), ImGuiWindowFlags_NoTitleBar);
    double x = 12.5;
    ImGui::InputDouble("##position_x", &x, 0., 0., "%.2f");
    char fixed[16] = "fixed", secret[16] = "hush", note[32] = "two lines", empty[8] = "";
    ImGui::InputText("##fixed", fixed, sizeof(fixed), ImGuiInputTextFlags_ReadOnly);
    ImGui::InputText("##key", secret, sizeof(secret), ImGuiInputTextFlags_Password);
    ImGui::InputTextMultiline("##note", note, sizeof(note), ImVec2(80.f, 40.f));
    ImGui::InputTextWithHint("##hinted", "type here", empty, sizeof(empty));
    ImGui::Button("Apply");
    imgui.end();
    imgui.end_frame();

    const auto items = imgui.recorded_items(&owner);
    const auto item  = [&items](const std::string& label) {
        INFO(label);
        const auto it = std::find_if(items.begin(), items.end(), [&label](const ImGuiWrapper::RecordedItem& i) { return i.label == label; });
        REQUIRE(it != items.end());
        return *it;
    };
    CHECK(item("##position_x").kind == "input");
    CHECK(item("##position_x").value == "12.50");
    CHECK(item("##fixed").kind == "input_readonly");
    CHECK(item("##key").kind == "input_secret");
    CHECK(item("##key").value.empty());
    CHECK(item("##note").kind == "input_multiline");
    CHECK(item("##hinted").kind == "input");
    CHECK(item("##hinted").value.empty()); // the hint is no value
    CHECK(item("Apply").kind.empty());
}
