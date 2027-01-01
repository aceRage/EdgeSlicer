#ifndef slic3r_GUI_ImageSwitchButton_hpp_
#define slic3r_GUI_ImageSwitchButton_hpp_

#include "../wxExtensions.hpp"
#include "StateColor.hpp"
#include "StateHandler.hpp"
#include "Button.hpp"
#include "../AgentRegions.hpp"


#include <wx/tglbtn.h>

class ImageSwitchButton : public StaticBox, public Slic3r::GUI::HasAgentRegions
{
public:
    ImageSwitchButton(wxWindow *parent, ScalableBitmap &img_on, ScalableBitmap &img_off, long style = 0);

	void SetLabels(wxString const & lbl_on, wxString const & lbl_off);
    void SetImages(ScalableBitmap &img_on, ScalableBitmap &img_off);
    void SetTextColor(StateColor const &color);
	void SetValue(bool value);
	void SetPadding(int padding);

	bool GetValue() { return m_on_off; }
	void Rescale();

    // What the automation calls the button. With a `label` the text it shows is its value and it has no on and off;
    // without one the text is its label.
    void SetAgentPart(const char* kind, const wxString& label = {});
    std::vector<Slic3r::GUI::AgentRegion> agent_regions() const override;

private:
    void messureSize();
    void paintEvent(wxPaintEvent &evt);
	void render(wxDC& dc);
    void mouseDown(wxMouseEvent &event);
    void mouseReleased(wxMouseEvent &event);
    void mouseEnterWindow(wxMouseEvent &event);
    void mouseLeaveWindow(wxMouseEvent &event);
    void sendButtonEvent();

	DECLARE_EVENT_TABLE()

private:
    ScalableBitmap m_on;
    ScalableBitmap m_off;
    bool           m_on_off;
	int            m_padding;	// size between icon and text
    bool           pressedDown = false;
	bool		   hover = false;

	wxSize	     textSize;
	wxSize       minSize;

	wxString labels[2];
    StateColor   text_color;
    const char*  m_agent_kind = ""; // "" lists nothing
    wxString     m_agent_label;
};

class FanSwitchButton : public StaticBox, public Slic3r::GUI::HasAgentRegions
{
public:
    FanSwitchButton(wxWindow* parent, ScalableBitmap& img_on, ScalableBitmap& img_off, long style = 0);
    void SetLabels(wxString const& lbl_on, wxString const& lbl_off);
    void SetImages(ScalableBitmap& img_on, ScalableBitmap& img_off);
    void SetTextColor(StateColor const& color);
    void SetValue(bool value);
    void SetPadding(int padding);

    bool GetValue() { return m_on_off; }
    void Rescale();
    void setFanValue(int val);
    // The button with its fan's speed, for the automation.
    std::vector<Slic3r::GUI::AgentRegion> agent_regions() const override;

private:
    void messureSize();
    void paintEvent(wxPaintEvent& evt);
    void render(wxDC& dc);
    void mouseDown(wxMouseEvent& event);
    void mouseReleased(wxMouseEvent& event);
    void mouseEnterWindow(wxMouseEvent& event);
    void mouseLeaveWindow(wxMouseEvent& event);
    void sendButtonEvent();

    DECLARE_EVENT_TABLE()

private:
    ScalableBitmap m_on;
    ScalableBitmap m_off;
    bool           m_on_off;
    int            m_padding;	// size between icon and text
    bool           pressedDown = false;
    bool		   hover = false;

    wxSize	     textSize;
    wxSize       minSize;
    int          m_speed;

    wxString labels[2];
    StateColor   text_color;
};

#endif // !slic3r_GUI_SwitchButton_hpp_
