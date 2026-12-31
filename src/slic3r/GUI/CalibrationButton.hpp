#pragma once

// The button of the Calibration window (Bambu printers), without any wx: what it offers in each state of the printer.
// The window draws it from here and asks again when it is pressed, so the two cannot differ.

namespace Slic3r { namespace GUI {

enum class CalibrationButton {
    Start,       // on: starts the ticked steps
    Completed,   // on: closes the window
    Calibrating, // off
    Printing,    // off: the printer is busy with a print
    NoStep,      // off: nothing is ticked
    Secured,     // off: Developer Mode is off, the printer would reject the command
};

// `running` / `done`: a calibration; `printing`: any job, a calibration included.
inline CalibrationButton calibration_button(bool running, bool done, bool printing, bool secured, bool any_step)
{
    if (running)
        return done ? CalibrationButton::Completed : CalibrationButton::Calibrating;
    if (done)
        return any_step ? CalibrationButton::Completed : CalibrationButton::NoStep;
    if (secured)
        return CalibrationButton::Secured;
    if (printing)
        return CalibrationButton::Printing;
    return any_step ? CalibrationButton::Start : CalibrationButton::NoStep;
}

inline bool calibration_button_on(CalibrationButton button)
{
    return button == CalibrationButton::Start || button == CalibrationButton::Completed;
}

}} // namespace Slic3r::GUI
