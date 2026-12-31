#include <catch2/catch.hpp>

// The wx / Windows headers first, as in bambu_ams_report_tests.cpp.
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/GUI/CalibrationButton.hpp"

using namespace Slic3r;
using namespace Slic3r::GUI;

// The Calibration window's button. Pressed while it is on, "Start" sends print/calibration to the printer.

namespace {

CalibrationButton button_for(MachineObject &obj, bool any_step = true, bool secured = false)
{
    return calibration_button(obj.is_calibration_running(), obj.is_calibration_done(), obj.is_in_printing(), secured, any_step);
}

} // namespace

TEST_CASE("A calibration cannot be started during a print", "[CalibrationButton]")
{
    MachineObject obj { nullptr, "fake-x1c", "FAKEX1C00000001", "127.0.0.1" };
    for (const char *status : { "RUNNING", "PAUSE", "PREPARE", "SLICING" }) {
        CAPTURE(status);
        obj.print_status = status;
        const CalibrationButton button = button_for(obj);
        CHECK(button == CalibrationButton::Printing);
        CHECK_FALSE(calibration_button_on(button));
        CHECK_FALSE(calibration_button_on(button_for(obj, false)));
        CHECK_FALSE(calibration_button_on(button_for(obj, true, true)));
    }
    for (const char *status : { "IDLE", "FINISH", "FAILED" }) {
        CAPTURE(status);
        obj.print_status = status;
        CHECK(button_for(obj) == CalibrationButton::Start);
        CHECK(calibration_button_on(button_for(obj)));
    }
}

TEST_CASE("The calibration button in the other states", "[CalibrationButton]")
{
    // running, done, printing, secured, any step
    CHECK(calibration_button(true, false, true, false, true) == CalibrationButton::Calibrating);
    CHECK_FALSE(calibration_button_on(CalibrationButton::Calibrating));
    // "Completed" only closes the window.
    CHECK(calibration_button(false, true, false, false, true) == CalibrationButton::Completed);
    CHECK(calibration_button(true, true, true, false, true) == CalibrationButton::Completed);
    CHECK(calibration_button_on(CalibrationButton::Completed));
    CHECK(calibration_button(false, false, false, false, false) == CalibrationButton::NoStep);
    CHECK_FALSE(calibration_button_on(CalibrationButton::NoStep));
    CHECK(calibration_button(false, false, false, true, true) == CalibrationButton::Secured);
    CHECK_FALSE(calibration_button_on(CalibrationButton::Secured));
}
