#ifndef slic3r_GUI_TabCtrl_hpp_
#define slic3r_GUI_TabCtrl_hpp_

#include "Button.hpp"

#include <string>
#include <vector>

wxDECLARE_EVENT( wxEVT_TAB_SEL_CHANGING, wxCommandEvent );
wxDECLARE_EVENT( wxEVT_TAB_SEL_CHANGED, wxCommandEvent );

class TabCtrl : public StaticBox
{
    std::vector<Button*> btns;
    std::vector<int> changes; // how many settings are changed on each item's page
    std::vector<std::string> icons; // each item's icon beside the sidebar
    wxImageList* images = nullptr;

    int sel = -1;

protected:
    wxBoxSizer * sizer = nullptr;

public:
    TabCtrl(wxWindow *      parent,
             wxWindowID      id,
             const wxPoint & pos       = wxDefaultPosition,
             const wxSize &  size      = wxDefaultSize,
             long            style     = 0);

    ~TabCtrl();

public:
    virtual bool SetFont(wxFont const & font) override;

public:
    int AppendItem(const wxString &item, int image = -1, int selImage = -1, void *clientData = nullptr);

    bool DeleteItem(int item);

    void DeleteAllItems();

    unsigned int GetCount() const;

    int  GetSelection() const;

    void SelectItem(int item);

    void Unselect();

    virtual void Rescale();

    wxString GetItemText(unsigned int item) const;
    void     SetItemText(unsigned int item, wxString const &value);

    void*    GetItemData(unsigned int item) const;
    void     SetItemData(unsigned int item, void *clientData);
    
    void AssignImageList(wxImageList *imageList);

    void SetItemTextColour(unsigned int item, const StateColor& col);

    // Edge: how many settings are changed on the item's page. Kept apart from its text, which names the page;
    // the plain strip does not show it (TabWrap does).
    void SetItemChanges(unsigned int item, int count);
    int  GetItemChanges(unsigned int item) const;

    // Edge: the icon (resources/images) that stands for the item where icons show the pages (SettingsPageTabs); empty for none.
    void        SetItemIcon(unsigned int item, const std::string &icon);
    std::string GetItemIcon(unsigned int item) const;

    /* fakes */
    int GetFirstVisibleItem() const;
    int GetNextVisible(int item) const;
    bool IsVisible(unsigned int item) const;

private:
    virtual void DoSetSize(int x, int y, int width, int height, int sizeFlags = wxSIZE_AUTO);

#ifdef __WIN32__
    WXLRESULT MSWWindowProc(WXUINT nMsg, WXWPARAM wParam, WXLPARAM lParam) override;
#endif

    void buttonClicked(wxCommandEvent & event);
    void keyDown(wxKeyEvent &event);

protected:
    virtual void relayout();

    // Edge: the items, their text or number, or the selection changed.
    virtual void itemsChanged() {}

    void doRender(wxDC & dc) override;

private:

    // some useful events
    bool sendTabCtrlEvent(bool changing = false);

    DECLARE_EVENT_TABLE()
};

#endif // !slic3r_GUI_TabCtrl_hpp_
