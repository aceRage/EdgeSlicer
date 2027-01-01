// MessageDialog / RichMessageDialog: MsgDialog makes a button only for wxOK, wxYES, wxNO and wxCANCEL. "The selected file
// does not contain valid G-code" was asked for with wxCLOSE and had no button, only the window's x.
#include <catch2/catch.hpp>

#include "slic3r/GUI/MsgDialog.hpp"

using Slic3r::GUI::message_style_with_button;

TEST_CASE("A message asked for without a button gets an OK", "[MsgDialog]")
{
    CHECK(message_style_with_button(wxCLOSE | wxICON_WARNING | wxCENTRE) == (wxOK | wxCLOSE | wxICON_WARNING | wxCENTRE));
    CHECK(message_style_with_button(wxICON_INFORMATION) == (wxOK | wxICON_INFORMATION));
}

TEST_CASE("A message with buttons keeps exactly those", "[MsgDialog]")
{
    for (long style : {long(wxOK), long(wxOK | wxCANCEL), long(wxYES_NO), long(wxYES_NO | wxCANCEL), long(wxYES), long(wxNO),
                       long(wxCANCEL | wxICON_WARNING), long(wxYES_NO | wxICON_QUESTION)})
        CHECK(message_style_with_button(style) == style);
    // A dialog that adds its own buttons passes 0.
    CHECK(message_style_with_button(0) == 0);
}
