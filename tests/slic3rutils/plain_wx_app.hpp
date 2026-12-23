#pragma once

// A plain wxApp for the test cases that create windows (not GUI_App: only window creation is needed, not the
// slicer). wx is started once for the whole run; the app is the current one only while a PlainWxApp is alive.
//
// A case must not leave it behind: code under test asks wxTheApp whether there is an app and then takes it for the
// slicer's GUI_App. Whichever case ran next in the same process would read a plain wxApp as one and crash, depending
// on the order and on how the run is split into shards.

#include <catch2/catch.hpp>

#include <wx/app.h>
#include <wx/init.h>

class PlainWxApp
{
public:
    PlainWxApp()
    {
        static bool started = false;
        wxApp::SetInstance(app());
        if (started)
            return;
        static wxChar  arg0[] = wxT("slic3rutils_tests");
        static wxChar *argv[] = { arg0, nullptr };
        static int     argc   = 1;
        started               = wxEntryStart(argc, argv);
        if (!started)
            wxApp::SetInstance(m_before);
        REQUIRE(started);
    }
    ~PlainWxApp() { wxApp::SetInstance(m_before); }
    PlainWxApp(const PlainWxApp &) = delete;
    PlainWxApp &operator=(const PlainWxApp &) = delete;

private:
    static wxApp *app()
    {
        static wxApp *plain = new wxApp();
        return plain;
    }

    wxAppConsole *m_before{ wxApp::GetInstance() };
};
