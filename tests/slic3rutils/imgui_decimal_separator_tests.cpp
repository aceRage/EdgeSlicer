#include <catch2/catch.hpp>

// OrcaSlicer #18188 (ImGui backport of ocornut/imgui#6719): a float field accepts both ',' and '.' as the
// decimal separator and maps it to the locale's one. Edge is on ImGui 1.83, which only let the locale's
// own separator through. These tests drive a bare ImGui context with no backend.

#include <imgui/imgui.h>

#include <string>

namespace {

struct BareImGui
{
    ImGuiContext *ctx;

    BareImGui()
    {
        ctx = ImGui::CreateContext();
        ImGuiIO &io    = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        io.DisplaySize = ImVec2(800.f, 600.f);
        io.DeltaTime   = 1.f / 60.f;
        io.Fonts->AddFontDefault();
        unsigned char *pixels = nullptr;
        int            w = 0, h = 0;
        io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
    }
    ~BareImGui() { ImGui::DestroyContext(ctx); }

    template<class Draw> void frame(bool focus, Draw draw)
    {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0.f, 0.f));
        ImGui::SetNextWindowSize(ImVec2(400.f, 200.f));
        ImGui::Begin("window");
        if (focus)
            ImGui::SetKeyboardFocusHere();
        draw();
        ImGui::End();
        ImGui::EndFrame();
    }
};

// Types `typed` into a double field (starting at 0) and returns the field's value.
double typed_double(const std::string &typed)
{
    BareImGui imgui;
    double    value = 0.;
    auto      draw  = [&value] { ImGui::InputDouble("##v", &value, 0., 0., "%.3f"); };
    imgui.frame(true, draw);
    imgui.frame(false, draw);
    ImGui::GetIO().AddInputCharactersUTF8(typed.c_str());
    imgui.frame(false, draw);
    return value;
}

// Same for an integer field.
int typed_int(const std::string &typed)
{
    BareImGui imgui;
    int       value = 0;
    auto      draw  = [&value] { ImGui::InputInt("##v", &value, 0, 0); };
    imgui.frame(true, draw);
    imgui.frame(false, draw);
    ImGui::GetIO().AddInputCharactersUTF8(typed.c_str());
    imgui.frame(false, draw);
    return value;
}

} // namespace

TEST_CASE("A float field accepts a point as the decimal separator", "[ImGuiDecimal]")
{
    CHECK(typed_double("1.5") == Approx(1.5));
}

TEST_CASE("A float field accepts a comma as the decimal separator", "[ImGuiDecimal]")
{
    CHECK(typed_double("1,5") == Approx(1.5));
    CHECK(typed_double("-0,25") == Approx(-0.25));
}

TEST_CASE("An integer field still drops a comma", "[ImGuiDecimal]")
{
    CHECK(typed_int("1,5") == 15);
}
