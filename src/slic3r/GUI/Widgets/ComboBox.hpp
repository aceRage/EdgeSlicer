#ifndef slic3r_GUI_ComboBox_hpp_
#define slic3r_GUI_ComboBox_hpp_

#include "TextInput.hpp"
#include "DropDown.hpp"

#define CB_NO_DROP_ICON DD_NO_CHECK_ICON
#define CB_NO_TEXT DD_NO_TEXT

class ComboBox : public wxWindowWithItems<TextInput, wxItemContainer>
{
    std::vector<wxString>         texts;
    std::vector<wxString>         tips;
    std::vector<wxBitmap>         icons;
    std::vector<void *>           datas;
    std::vector<wxClientDataType> types;
    std::vector<wxBitmap>         action_icons; // right-hand per-row icons (EVT_DROPDOWN_ITEM_ACTION)
    std::vector<char>             disabled;     // header rows: shown, never selected
    std::vector<wxColour>         text_colours; // per-row text colours; an invalid one is the list's own

    DropDown               drop;
    bool     drop_down = false;
    bool     text_off = false;

public:
    ComboBox(wxWindow *      parent,
             wxWindowID      id,
             const wxString &value     = wxEmptyString,
             const wxPoint & pos       = wxDefaultPosition,
             const wxSize &  size      = wxDefaultSize,
             int             n         = 0,
             const wxString  choices[] = NULL,
             long            style     = 0);

    DropDown & GetDropDown() { return drop; }

    // Opt-in, off by default: while the list is open, typing narrows it to the rows that contain the
    // typed text; a key typed while it is closed opens it and starts the filter.
    void EnableTypeToFilter(bool on = true) { drop.EnableTypeToFilter(on); }

    virtual bool SetFont(wxFont const & font) override;

public:
    int Append(const wxString &item, const wxBitmap &bitmap = wxNullBitmap);

    int Append(const wxString &item, const wxBitmap &bitmap, void *clientData);

    unsigned int GetCount() const override;

    int  GetSelection() const override;

    void SetSelection(int n) override;

    void SelectAndNotify(int n);

    virtual void Rescale() override;

    wxString GetValue() const;
    void     SetValue(const wxString &value);

    void SetLabel(const wxString &label) override;
    wxString GetLabel() const override;

    void SetTextLabel(const wxString &label);
    wxString GetTextLabel() const;

    wxString GetString(unsigned int n) const override;
    void     SetString(unsigned int n, wxString const &value) override;

    wxString GetItemTooltip(unsigned int n) const;
    void     SetItemTooltip(unsigned int n, wxString const &value);

    wxBitmap GetItemBitmap(unsigned int n);
    void     SetItemBitmap(unsigned int n, wxBitmap const &bitmap);
    // An icon drawn at the right of the row; a click on it sends EVT_DROPDOWN_ITEM_ACTION (GetInt() is
    // the row) and leaves the list open. wxNullBitmap removes it. (OrcaSlicer #13946)
    void     SetItemActionBitmap(unsigned int n, wxBitmap const &bitmap);
    // A disabled row is drawn grey and cannot be picked with the mouse or the arrow keys.
    void     SetItemDisabled(unsigned int n, bool disable = true);
    bool     IsItemDisabled(unsigned int n) const { return n < disabled.size() && disabled[n]; }
    // A row's own text colour (a light-mode colour, mapped for dark mode and themes as it is drawn); an
    // invalid colour gives the row the list's own back.
    void     SetItemTextColour(unsigned int n, wxColour const &colour);
    wxColour GetItemTextColour(unsigned int n) const { return n < text_colours.size() ? text_colours[n] : wxColour(); }
    void     CloseDropdown();
    bool     is_drop_down(){return drop_down;}
    void     DeleteOneItem(unsigned int pos) { DoDeleteOneItem(pos); }
protected:
    virtual int  DoInsertItems(const wxArrayStringsAdapter &items,
                               unsigned int                 pos,
                               void **                      clientData,
                               wxClientDataType             type) override;
    virtual void DoClear() override;

    void DoDeleteOneItem(unsigned int pos) override;

    void *DoGetItemClientData(unsigned int n) const override;
    void  DoSetItemClientData(unsigned int n, void *data) override;
    
    void OnEdit() override;

    void sendComboBoxEvent();

#ifdef __WIN32__
    WXLRESULT MSWWindowProc(WXUINT nMsg, WXWPARAM wParam, WXLPARAM lParam) override;
#endif

private:

    // some useful events
    void mouseDown(wxMouseEvent &event);
    void mouseWheelMoved(wxMouseEvent &event);
    void keyDown(wxKeyEvent &event);
    void charEvent(wxKeyEvent &event);
    void openDropdown();
    void onMove(wxMoveEvent &event);

    DECLARE_EVENT_TABLE()
};

#endif // !slic3r_GUI_ComboBox_hpp_
