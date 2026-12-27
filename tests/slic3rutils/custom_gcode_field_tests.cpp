#include <catch2/catch.hpp>

// The text field of the Preview slider's "Custom G-code" window. It was a buffer of 1024 bytes that a project's text was
// copied into without a check; one that was longer ran over it, or came back cut. Driven in a bare ImGui context, no backend.

#include "slic3r/GUI/IMSlider.hpp"

#include <imgui/imgui.h>

#include <string>

namespace {

struct BareImGui
{
    ImGuiContext* ctx;

    BareImGui()
    {
        ctx            = ImGui::CreateContext();
        ImGuiIO& io    = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        io.DisplaySize = ImVec2(800.f, 600.f);
        io.DeltaTime   = 1.f / 60.f;
        io.Fonts->AddFontDefault();
        unsigned char* pixels = nullptr;
        int            w = 0, h = 0;
        io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
    }
    ~BareImGui() { ImGui::DestroyContext(ctx); }

    void frame(std::string& text, bool focus)
    {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0.f, 0.f));
        ImGui::SetNextWindowSize(ImVec2(400.f, 200.f));
        ImGui::Begin("window");
        if (focus)
            ImGui::SetKeyboardFocusHere();
        Slic3r::GUI::IMSlider::custom_gcode_field(text, ImVec2(-1.f, 90.f));
        ImGui::End();
        ImGui::Render();
    }
};

std::string gcode_of(size_t bytes)
{
    std::string text;
    for (int i = 0; text.size() < bytes; ++i)
        text += "M117 line " + std::to_string(i) + "\n";
    text.resize(bytes, ';');
    return text;
}

} // namespace

TEST_CASE("A long custom G-code comes out of the field as it went in", "[CustomGcodeField]")
{
    for (const size_t bytes : {size_t(5), size_t(1023), size_t(1024), size_t(3000), size_t(60000), size_t(200000)}) {
        DYNAMIC_SECTION(bytes << " bytes") {
            BareImGui         imgui;
            const std::string before = gcode_of(bytes);
            std::string       text   = before;
            imgui.frame(text, true);
            for (int i = 0; i < 3; ++i)
                imgui.frame(text, false);
            CHECK(ImGui::IsAnyItemActive()); // the field had the keyboard: it writes its own copy back then
            CHECK(text.size() == bytes);
            CHECK((text == before));
        }
    }
}

TEST_CASE("Text the field cannot show is kept when it is confirmed unedited", "[CustomGcodeField]")
{
    using Slic3r::GUI::IMSlider;
    const std::string emoji   = "M117 ok \xF0\x9F\x8E\x89 done\nM117 \xC3\xA9 \xE6\xBC\xA2\n"; // four bytes become three
    const std::string latin_1 = "M117 60\xB0 and 70\xB0\n; the end\n";                            // one byte becomes three
    const std::string plain   = "M117 a\r\nM117 b\tc\n";
    CHECK((IMSlider::custom_gcode_in_field(plain) == plain));
    CHECK(IMSlider::custom_gcode_in_field("").empty());

    for (const std::string& layer : {emoji, latin_1, plain}) {
        DYNAMIC_SECTION(layer.size() << " bytes") {
            BareImGui         imgui;
            const std::string given = IMSlider::custom_gcode_in_field(layer);
            CHECK((IMSlider::custom_gcode_in_field(given) == given));
            std::string text = given;
            imgui.frame(text, true);
            for (int i = 0; i < 3; ++i)
                imgui.frame(text, false);
            CHECK(ImGui::IsAnyItemActive());
            // No zero byte behind it, and its end is there.
            CHECK((text == given));
            CHECK(text.find('\0') == std::string::npos);
            CHECK((IMSlider::custom_gcode_to_store(text, layer) == layer));

            ImGui::GetIO().AddInputCharactersUTF8("G4 ");
            imgui.frame(text, false);
            imgui.frame(text, false);
            CHECK((IMSlider::custom_gcode_to_store(text, layer) == "G4 " + given));
        }
    }
}

TEST_CASE("The custom G-code field grows with what is typed", "[CustomGcodeField]")
{
    BareImGui         imgui;
    const std::string before = gcode_of(1020);
    const std::string typed  = gcode_of(5000);
    std::string       text   = before;
    imgui.frame(text, true);
    imgui.frame(text, false);
    // The new text goes where the caret is, at the start.
    ImGui::GetIO().AddInputCharactersUTF8(typed.c_str());
    imgui.frame(text, false);
    imgui.frame(text, false);
    CHECK(text.size() == before.size() + typed.size());
    CHECK((text == typed + before));
}
