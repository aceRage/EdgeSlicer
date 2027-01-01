#ifndef slic3r_GUI_TempFinishOnce_hpp_
#define slic3r_GUI_TempFinishOnce_hpp_

// A temperature field hands its value on when Enter is pressed and when it loses the keyboard focus. Enter also moves
// the focus away, so one Enter used to hand the same value on twice and the printer got the command twice. This
// remembers that Enter did it already, until the field is edited or entered again. No wx: unit tested as it is
// (tests/slic3rutils/device_controls_tests.cpp).
class TempFinishOnce
{
public:
    void enter_reported() { m_reported = true; }
    void edited() { m_reported = false; }  // any change of the text
    void focused() { m_reported = false; } // the field got the focus (again)
    bool focus_loss_reports() const { return !m_reported; }

private:
    bool m_reported{false};
};

#endif // !slic3r_GUI_TempFinishOnce_hpp_
