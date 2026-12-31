#include "SkipObjectsDialog.hpp"

#include "GUI.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "MainFrame.hpp"
#include "MsgDialog.hpp"
#include "RemoteAccess.hpp"
#include "RemoteControl.hpp"
#include "SkipObjectsSample.hpp"
#include "format.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/CheckBox.hpp"
#include "Widgets/Label.hpp"
#include "Widgets/StateColor.hpp"

#include <boost/log/trivial.hpp>

#include <wx/dcbuffer.h>
#include <wx/dcgraph.h>
#include <wx/scrolwin.h>
#include <wx/sizer.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>

namespace Slic3r { namespace GUI {

namespace Desk = SkipObjects::Desk;
using nlohmann::json;

// ---- the hub's wording ---------------------------------------------------------------------------------------
//
// The messages the hub sends the phone (SkipObjects::Msg, SkipObjects::Bambu::Msg) and the window's
// own (Desk), marked for translation here so the catalog has them; the button's tooltip and the window
// show the message the shared call answered, translated when it is one of these. Each literal must stay
// byte for byte the constant it stands for: a message that doesn't match is shown in English.
static const char* const SKIP_OBJECTS_MESSAGES[] = {
    L("Nothing is printing."),
    L("This print was sliced without object labels, so its objects can't be skipped. Turn on \"Exclude objects\" (Klipper) or "
      "\"Label objects\" when slicing."),
    L("Skipping objects on Bambu printers comes in a later update."),
    L("This printer can't skip objects: its Klipper configuration has no [exclude_object] section."),
    L("Skipping objects works on Klipper (Moonraker) printers only."),
    L("Skipping objects needs the printer on the local network."),
    L("This printer requires a login for its LAN API, so its objects can't be skipped from here."),
    L("The printer is offline."),
    L("Objects can't be skipped on this printer from here."),
    L("Pick at least one object to skip."),
    L("That isn't an object id this printer reported."),
    L("Skipping objects can't be undone, so the request needs confirm=1."),
    L("That would skip every object left. Use Stop instead."),
    L("Skipping objects on this Bambu printer works for prints sent from EdgeSlicer."),
    L("This printer's firmware doesn't support skipping objects. Update the printer's firmware and try again."),
    L("This plate has more than 64 objects. Bambu printers can only skip objects on plates with up to 64."),
    L("The PC isn't connected to this printer. Open it once on the PC's Device tab and try again."),
    L("The file EdgeSlicer sent for this print can't be read, so its objects can't be skipped from here."),
    L("Skipping objects isn't available for this print."),
    L("The printer didn't accept the command."),
    // SkipObjectsFetch.hpp, FetchMsg
    L("Reading the print file from the printer..."),
    L("The print's file isn't on the printer's storage, so its objects can't be skipped from here."),
    L("The print's file on the printer is larger than 200 MB, so it isn't read from here."),
    L("Skipping objects on a print EdgeSlicer didn't send needs the printer on the local network: add it "
      "on the PC by its IP address and access code."),
    L("Reading the print's file from the printer needs the storage component of the PC's network "
      "plug-in, which isn't installed."),
    L("This printer's firmware doesn't let the PC read its storage, so objects can only be skipped on "
      "prints sent from EdgeSlicer."),
    L("The printer's storage is busy with another connection. Try again shortly."),
    L("The printer took too long to send the print's file. Try again in a few minutes."),
    L("The print's file couldn't be read from the printer. Try again in a few minutes."),
    L("The print's file on the printer can't be read, so its objects can't be skipped from here."),
    L("The file on the printer doesn't match the print that is running, so its objects can't be "
      "skipped from here."),
};

wxString skip_objects_text(const std::string& english)
{
    for (const char* m : SKIP_OBJECTS_MESSAGES)
        if (english == m) return _L(m);
    return from_u8(english);
}

namespace skipdlg_detail {

long long steady_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Sets a light-mode text colour and lets the app map it for dark mode and the theme, as
// UpdateDlgDarkUI does for the whole window.
void paint_text(wxWindow* w, const char* light)
{
    w->SetForegroundColour(wxColour(light));
    wxGetApp().UpdateDarkUI(w);
}

const char* const GREY   = "#6B6B6B";
const char* const ORANGE = "#FF6F00";
const char* const ACCENT = "#009688"; // the Confirm button's colour

} // namespace skipdlg_detail

// ---- the drawing ------------------------------------------------------------------------------------------------

class SkipObjectsCanvas : public wxPanel
{
public:
    SkipObjectsCanvas(SkipObjectsDialog* owner, wxWindow* parent)
        : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE | wxFULL_REPAINT_ON_RESIZE), m_owner(owner)
    {
        SetBackgroundStyle(wxBG_STYLE_PAINT); // drawn whole by on_paint, through wxAutoBufferedPaintDC
        rescale();
        Bind(wxEVT_PAINT, &SkipObjectsCanvas::on_paint, this);
        Bind(wxEVT_LEFT_DOWN, &SkipObjectsCanvas::on_click, this);
        Bind(wxEVT_MOTION, &SkipObjectsCanvas::on_motion, this);
        Bind(wxEVT_LEAVE_WINDOW, [this](wxMouseEvent& e) {
            set_hover(-1);
            e.Skip();
        });
        Bind(wxEVT_SIZE, [this](wxSizeEvent& e) {
            Refresh();
            e.Skip();
        });
    }

    void set(const Desk::View* view, const Desk::Selection* sel)
    {
        m_view = view;
        m_sel  = sel;
        m_hover = -1;
        Refresh();
    }
    void rescale() { SetMinSize(FromDIP(wxSize(380, 380))); }

private:
    Desk::Transform transform() const
    {
        const wxSize sz = GetClientSize();
        if (m_view == nullptr) return Desk::Transform();
        return Desk::fit(Desk::drawing_extent(*m_view), sz.x, sz.y, FromDIP(14));
    }

    int index_at(const wxPoint& px) const
    {
        const Desk::Transform t = transform();
        if (m_view == nullptr || !t.valid) return -1;
        // The 8 mm of the nearest-centre test, but never less than a finger's width on a small drawing.
        const double radius = std::max(Desk::HIT_RADIUS_MM, FromDIP(6) / t.scale);
        return Desk::hit_test(*m_view, t.to_mm(px.x, px.y), radius);
    }

    void set_hover(int i)
    {
        if (i == m_hover) return;
        m_hover = i;
        SetCursor(i >= 0 && m_view != nullptr && Desk::selectable(*m_view, i) ? wxCursor(wxCURSOR_HAND) : wxNullCursor);
        Refresh();
    }

    void on_motion(wxMouseEvent& e)
    {
        set_hover(index_at(e.GetPosition()));
        e.Skip();
    }

    void on_click(wxMouseEvent& e)
    {
        const int i = index_at(e.GetPosition());
        if (i >= 0) m_owner->on_pick(i);
        e.Skip();
    }

    void on_paint(wxPaintEvent&)
    {
        using namespace skipdlg_detail;
        wxAutoBufferedPaintDC pdc(this);
        const bool     dark     = wxGetApp().dark_mode();
        const wxColour bg       = dark ? wxColour("#2D2D31") : wxColour("#F4F4F4");
        const wxColour bed_fill = dark ? wxColour("#3A3A3F") : wxColour("#FFFFFF");
        const wxColour bed_line = dark ? wxColour("#5A5A60") : wxColour("#C8C8C8");
        const wxColour grid     = dark ? wxColour("#45454B") : wxColour("#ECECEC");
        const wxColour obj      = dark ? wxColour("#8A8A90") : wxColour("#9E9E9E");
        const wxColour obj_line = dark ? wxColour("#B4B4BA") : wxColour("#6E6E6E");
        const wxColour text     = dark ? wxColour("#EDEDED") : wxColour("#262E30");
        const wxColour skipped  = dark ? wxColour("#E57373") : wxColour("#E14747");
        const wxColour current  = dark ? wxColour("#FFB74D") : wxColour("#FF6F00");
        const wxColour accent   = StateColor::darkModeColorFor(wxColour(ACCENT));
        pdc.SetBackground(wxBrush(bg));
        pdc.Clear();
        if (m_view == nullptr) return;
        const Desk::Transform t = transform();
        if (!t.valid) return;

        wxGCDC dc(pdc); // anti-aliased outlines and see-through fills
        auto px = [&t](const SkipObjects::Point& p) {
            double x = 0, y = 0;
            t.to_px(p, x, y);
            return wxPoint(int(std::lround(x)), int(std::lround(y)));
        };
        auto with_alpha = [](const wxColour& c, int a) { return wxColour(c.Red(), c.Green(), c.Blue(), a); };

        // The bed (or the objects' bounds), with a 50 mm grid.
        const SkipObjects::Bed& ex = t.extent;
        {
            const wxPoint a = px(ex.min), b = px(ex.max);
            const wxRect  r(wxPoint(std::min(a.x, b.x), std::min(a.y, b.y)), wxPoint(std::max(a.x, b.x), std::max(a.y, b.y)));
            dc.SetPen(wxPen(bed_line, std::max(1, FromDIP(1))));
            dc.SetBrush(wxBrush(m_view->bed.known ? bed_fill : bg));
            dc.DrawRectangle(r);
            if (m_view->bed.known) {
                dc.SetPen(wxPen(grid, 1));
                for (double x = std::ceil(ex.min.x / 50.0) * 50.0; x < ex.max.x; x += 50.0)
                    if (x > ex.min.x) dc.DrawLine(px({ x, ex.min.y }), px({ x, ex.max.y }));
                for (double y = std::ceil(ex.min.y / 50.0) * 50.0; y < ex.max.y; y += 50.0)
                    if (y > ex.min.y) dc.DrawLine(px({ ex.min.x, y }), px({ ex.max.x, y }));
            }
        }

        const int line  = std::max(1, FromDIP(1));
        const int thick = std::max(2, FromDIP(2));
        const int dot_r = std::max(4, FromDIP(6));
        dc.SetFont(Label::Body_10);
        for (size_t i = 0; i < m_view->items.size(); ++i) {
            const Desk::Item& it       = m_view->items[i];
            const bool        selected = m_sel != nullptr && m_sel->count(it.id) > 0 && !it.skipped;
            const bool        hover    = int(i) == m_hover && Desk::selectable(*m_view, int(i));
            wxColour          fill     = selected ? with_alpha(accent, 150) : with_alpha(obj, hover ? 150 : 110);
            wxColour          edge     = selected ? accent : obj_line;
            if (it.skipped) {
                fill = with_alpha(obj, 40); // dimmed
                edge = with_alpha(obj_line, 110);
            }
            if (it.current && !it.skipped) edge = current;
            const int width = (selected || it.current || hover) ? thick : line;

            SkipObjects::Point c;
            const bool         has_c = Desk::item_center(it, c);
            wxRect             box;
            if (it.polygon.size() >= 3) {
                std::vector<wxPoint> pts;
                pts.reserve(it.polygon.size());
                for (const SkipObjects::Point& p : it.polygon) pts.push_back(px(p));
                dc.SetPen(wxPen(edge, width));
                dc.SetBrush(wxBrush(fill));
                dc.DrawPolygon(int(pts.size()), pts.data());
                box = wxRect(pts.front(), pts.front());
                for (const wxPoint& p : pts) box.Union(wxRect(p, p));
            } else if (has_c) {
                // No outline: a dot at the centre.
                const wxPoint p = px(c);
                dc.SetPen(wxPen(edge, width));
                dc.SetBrush(wxBrush(it.skipped ? fill : (selected ? accent : obj)));
                dc.DrawCircle(p, dot_r);
                box = wxRect(p.x - dot_r, p.y - dot_r, 2 * dot_r, 2 * dot_r);
            } else {
                continue; // nowhere to draw it: the list has it
            }
            if (it.skipped) {
                // Crossed out.
                dc.SetPen(wxPen(with_alpha(skipped, 200), thick));
                dc.DrawLine(box.GetTopLeft(), box.GetBottomRight());
                dc.DrawLine(box.GetTopRight(), box.GetBottomLeft());
            }
            // The name, inside the outline when it fits, else under it.
            const wxString name = from_u8(it.name) + (it.current && !it.skipped ? " - " + _L("Printing now") : wxString());
            const wxSize   ts   = dc.GetTextExtent(name);
            const wxPoint  at   = has_c ? px(c) : wxPoint(box.x + box.width / 2, box.y + box.height / 2);
            int            tx = at.x - ts.x / 2, ty = at.y - ts.y / 2;
            if (ts.x + FromDIP(4) > box.width || ts.y + FromDIP(2) > box.height) ty = box.GetBottom() + FromDIP(2);
            dc.SetTextForeground(it.skipped ? with_alpha(text, 120) : (it.current ? current : text));
            dc.DrawText(name, tx, ty);
        }
    }

    SkipObjectsDialog*       m_owner;
    const Desk::View*        m_view { nullptr };
    const Desk::Selection*   m_sel { nullptr };
    int                      m_hover { -1 };
};

// ---- the window -------------------------------------------------------------------------------------------------

// What the worker threads and the window share. `owner` is only read and written on the GUI thread (a
// worker hands its result back through RemoteAccess::post_to_main), so closing the window mid-read just
// drops the result.
struct SkipObjectsDialog::Session
{
    SkipObjectsDialog* owner { nullptr };
};

SkipObjectsDialog::SkipObjectsDialog(wxWindow* parent, const std::string& printer, const wxString& printer_name, SkipObjectsSource source)
    : DPIDialog(parent ? parent : static_cast<wxWindow*>(wxGetApp().mainframe), wxID_ANY,
                source.title.IsEmpty() ? _L("Skip objects") : source.title, wxDefaultPosition, wxDefaultSize,
                wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
    , m_printer(printer)
    , m_printer_name(printer_name)
    , m_source(std::move(source))
{
    using namespace skipdlg_detail;
    m_session        = std::make_shared<Session>();
    m_session->owner = this;

    // The same frame and widgets as the other dialogs: white in light mode, mapped for dark mode and
    // the active theme by UpdateDlgDarkUI() at the end; every text a ::Label.
    SetBackgroundColour(*wxWHITE);
    SetFont(Label::Body_14);
    auto* top = new wxBoxSizer(wxVERTICAL);

    m_title = new ::Label(this, Label::Head_14, printer_name);
    top->Add(m_title, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(12));
    auto* hint = new ::Label(this, Label::Body_13,
                             _L("Click objects on the bed, or tick them in the list, to pick the ones to skip. Skipped objects are crossed "
                                "out; the object printing now is highlighted."));
    hint->SetForegroundColour(wxColour(GREY));
    hint->Wrap(FromDIP(640));
    top->Add(hint, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(12));

    auto* body = new wxBoxSizer(wxHORIZONTAL);
    m_canvas   = new SkipObjectsCanvas(this, this);
    body->Add(m_canvas, 1, wxEXPAND);
    m_list = new wxScrolledWindow(this, wxID_ANY, wxDefaultPosition, FromDIP(wxSize(250, 380)), wxVSCROLL);
    m_list->SetBackgroundColour(*wxWHITE);
    m_list->SetScrollRate(0, FromDIP(10));
    m_list->SetMinSize(FromDIP(wxSize(250, 200)));
    m_list_sizer = new wxBoxSizer(wxVERTICAL);
    m_list->SetSizer(m_list_sizer);
    body->Add(m_list, 0, wxEXPAND | wxLEFT, FromDIP(12));
    top->Add(body, 1, wxEXPAND | wxALL, FromDIP(12));

    m_status = new ::Label(this, Label::Body_13, wxEmptyString);
    top->Add(m_status, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(12));

    auto* btns = new wxBoxSizer(wxHORIZONTAL);
    auto  make = [this](const wxString& label, ButtonStyle style) {
        auto* b = new ::Button(this, label);
        b->SetStyle(style, ButtonType::Choice);
        return b;
    };
    m_btn_refresh = make(_L("Refresh"), ButtonStyle::Regular);
    m_btn_skip    = make(_L("Skip selected"), ButtonStyle::Alert);
    m_btn_close   = make(_L("Close"), ButtonStyle::Regular);
    m_btn_close->SetId(wxID_CANCEL);
    const int gap = FromDIP(ButtonProps::ChoiceButtonGap());
    btns->Add(m_btn_refresh, 0, wxALIGN_CENTER_VERTICAL);
    btns->AddStretchSpacer();
    btns->Add(m_btn_skip, 0, wxRIGHT | wxALIGN_CENTER_VERTICAL, gap);
    btns->Add(m_btn_close, 0, wxALIGN_CENTER_VERTICAL);
    top->Add(btns, 0, wxEXPAND | wxALL, FromDIP(12));

    m_btn_refresh->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { load(); });
    m_btn_skip->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { on_skip(); });
    m_btn_close->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CANCEL); });
    SetEscapeId(wxID_CANCEL);

    m_canvas->set(&m_view, &m_selection);
    SetSizerAndFit(top);
    SetMinSize(GetSize());
    CenterOnParent();
    wxGetApp().UpdateDlgDarkUI(this);

    load();
}

SkipObjectsDialog::~SkipObjectsDialog()
{
    if (m_session) m_session->owner = nullptr;
}

void SkipObjectsDialog::set_status(const wxString& text, bool warn)
{
    using namespace skipdlg_detail;
    m_status->SetLabel(text);
    paint_text(m_status, warn ? ORANGE : GREY);
    m_status->Wrap(std::max(FromDIP(300), GetClientSize().x - FromDIP(24)));
    m_status->Refresh();
    Layout();
}

void SkipObjectsDialog::set_busy(bool busy, const wxString& text)
{
    m_busy = busy;
    if (!text.IsEmpty()) set_status(text, false);
    update_state();
}

void SkipObjectsDialog::load()
{
    set_busy(true, _L("Reading the objects from the printer..."));
    std::shared_ptr<Session>    session = m_session;
    const std::string           printer = m_printer;
    std::function<Desk::View()> read    = m_source.read;
    // A worker thread: a Moonraker printer is read over HTTP, a Bambu job's skip index or archive from
    // disk; RemoteControl::objects asks the GUI thread itself for what lives there. A sample reads its
    // own plate.
    std::thread([session, printer, read]() {
        RemoteControl::ObjectsAnswer a;
        a.status = 0;
        Desk::View view;
        bool       done = false;
        try {
            if (read) {
                view = read();
                done = true;
            } else {
                a = RemoteControl::objects(printer);
            }
        } catch (const std::exception& e) {
            BOOST_LOG_TRIVIAL(warning) << "SkipObjectsDialog: reading the objects failed: " << e.what();
        } catch (...) {}
        if (!done) view = Desk::parse_view(a.status, a.body);
        RemoteAccess::post_to_main([session, view]() {
            if (session->owner != nullptr) session->owner->on_loaded(view);
        });
    }).detach();
}

void SkipObjectsDialog::on_loaded(Desk::View view)
{
    m_view   = std::move(view);
    m_loaded = true;
    Desk::keep_valid(m_selection, m_view);
    if (!m_view.printer_name.empty()) m_title->SetLabel(from_u8(m_view.printer_name));
    m_canvas->set(&m_view, &m_selection);
    rebuild_list();
    m_busy = false;
    update_state();
}

void SkipObjectsDialog::rebuild_list()
{
    using namespace skipdlg_detail;
    m_list->Freeze();
    m_list_sizer->Clear(true);
    m_checks.clear();
    for (size_t i = 0; i < m_view.items.size(); ++i) {
        const Desk::Item& it  = m_view.items[i];
        auto*             row = new wxBoxSizer(wxHORIZONTAL);
        auto*             cb  = new ::CheckBox(m_list);
        // Unseen; the check box carries no text of its own, so this is what the MCP inspector (widget_list) names it by.
        cb->SetName(from_u8(it.id));
        cb->SetValue(m_selection.count(it.id) > 0);
        cb->Enable(Desk::selectable(m_view, int(i)));
        const int index = int(i);
        cb->Bind(wxEVT_TOGGLEBUTTON, [this, index](wxCommandEvent&) { on_pick(index); });
        row->Add(cb, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(6));
        auto* texts = new wxBoxSizer(wxVERTICAL);
        auto* name  = new ::Label(m_list, Label::Body_13, from_u8(it.name));
        name->SetToolTip(from_u8(it.id));
        if (it.skipped) name->SetForegroundColour(wxColour(GREY));
        texts->Add(name, 0);
        wxString state = it.skipped ? _L("Skipped") : it.current ? _L("Printing now") : wxString();
        if (!state.IsEmpty()) {
            auto* st = new ::Label(m_list, Label::Body_10, state);
            st->SetForegroundColour(wxColour(it.current && !it.skipped ? ORANGE : GREY));
            texts->Add(st, 0);
        }
        row->Add(texts, 1, wxALIGN_CENTER_VERTICAL);
        m_list_sizer->Add(row, 0, wxEXPAND | wxALL, FromDIP(4));
        m_checks.push_back(cb);
    }
    if (m_view.items.empty() && m_view.ok()) {
        auto* none = new ::Label(m_list, Label::Body_13, _L("The printer lists no objects."));
        none->SetForegroundColour(wxColour(GREY));
        m_list_sizer->Add(none, 0, wxALL, FromDIP(4));
    }
    wxGetApp().UpdateDarkUIWin(m_list);
    m_list->FitInside();
    m_list->Layout();
    m_list->Thaw();
}

void SkipObjectsDialog::on_pick(int index)
{
    if (m_busy) {
        update_state(); // puts a toggled check box back
        return;
    }
    Desk::toggle(m_selection, m_view, index);
    m_after.Clear();
    m_canvas->Refresh();
    update_state();
}

void SkipObjectsDialog::update_state()
{
    for (size_t i = 0; i < m_checks.size() && i < m_view.items.size(); ++i) {
        auto* cb = static_cast<::CheckBox*>(m_checks[i]);
        cb->SetValue(m_selection.count(m_view.items[i].id) > 0 && !m_view.items[i].skipped);
        cb->Enable(!m_busy && Desk::selectable(m_view, int(i)));
    }
    const Desk::Pick pick = Desk::check(m_selection, m_view);
    m_btn_refresh->Enable(!m_busy);
    // Enabled for every object left too: Skip then says why not (the hub's own words), as the status does.
    m_btn_skip->Enable(!m_busy && (pick == Desk::Pick::Ok || pick == Desk::Pick::WouldSkipAll));
    if (m_busy) return;

    if (!m_loaded) return;
    if (!m_view.ok() || !m_view.can_skip) {
        set_status(skip_objects_text(m_view.message.empty() ? Desk::FALLBACK_MESSAGE : m_view.message), true);
        return;
    }
    if (pick == Desk::Pick::WouldSkipAll) {
        set_status(skip_objects_text(SkipObjects::Msg::WOULD_SKIP_ALL), true);
        return;
    }
    wxString text = m_after;
    if (text.IsEmpty()) {
        const int picked = int(Desk::ordered(m_selection, m_view).size());
        text = format_wxstr(_L("%1% of %2% objects skipped."), m_view.skipped(), m_view.items.size());
        if (picked > 0) text += " " + format_wxstr(_L_PLURAL("%1% object selected.", "%1% objects selected.", picked), picked);
    }
    set_status(text, false);
}

void SkipObjectsDialog::on_skip()
{
    if (m_busy) return;
    const Desk::Pick pick = Desk::check(m_selection, m_view);
    if (pick == Desk::Pick::WouldSkipAll) {
        MessageDialog dlg(this, skip_objects_text(SkipObjects::Msg::WOULD_SKIP_ALL), _L("Skip objects"), wxOK | wxICON_WARNING);
        dlg.ShowModal();
        return;
    }
    if (pick != Desk::Pick::Ok) return;
    const std::vector<std::string> ids = Desk::ordered(m_selection, m_view);
    const int                      n   = int(ids.size());
    wxString                       names;
    for (const std::string& id : ids) {
        const int i = m_view.find(id);
        names += "\n- " + from_u8(i >= 0 ? m_view.items[i].name : id);
    }
    MessageDialog dlg(this,
                      format_wxstr(_L_PLURAL("Skip %1% object?", "Skip %1% objects?", n), n) + "\n" +
                          _L("They won't be printed. This can't be undone.") + "\n" + names,
                      _L("Skip objects"), wxYES_NO | wxNO_DEFAULT | wxICON_WARNING);
    dlg.SetButtonLabel(wxID_YES, _L("Skip"));
    dlg.SetButtonLabel(wxID_NO, _L("Cancel"), true);
    if (dlg.ShowModal() != wxID_YES) return;

    set_busy(true, format_wxstr(_L_PLURAL("Skipping %1% object...", "Skipping %1% objects...", n), n));
    std::shared_ptr<Session> session = m_session;
    const std::string        printer = m_printer;
    auto                     skip    = m_source.skip;
    // The phone's own route: the same form, checks against a fresh read, refusals and job. A sample
    // answers from its own plate.
    std::thread([session, printer, ids, skip]() {
        std::pair<int, std::string> res { 500, std::string() };
        Desk::SendAnswer            a;
        bool                        done = false;
        try {
            if (skip) {
                a    = skip(ids);
                done = true;
            } else {
                res = RemoteAccess::get().monitor_skip_objects(printer, ids);
            }
        } catch (const std::exception& e) {
            BOOST_LOG_TRIVIAL(warning) << "SkipObjectsDialog: the skip failed: " << e.what();
        } catch (...) {}
        if (!done) a = Desk::parse_send(res.first, res.second);
        RemoteAccess::post_to_main([session, a]() {
            if (session->owner != nullptr) session->owner->on_sent(a);
        });
    }).detach();
}

void SkipObjectsDialog::on_sent(const Desk::SendAnswer& a)
{
    if (!a.ok) {
        on_job_done(false, a.message);
        return;
    }
    BOOST_LOG_TRIVIAL(info) << "SkipObjectsDialog: skip sent to " << m_printer << " as job " << a.job;
    set_busy(true, _L("Waiting for the printer to list the objects as skipped..."));
    follow_job(a.job);
}

void SkipObjectsDialog::follow_job(int job)
{
    std::shared_ptr<Session> session = m_session;
    auto                     job_fn  = m_source.job;
    // Like a pause on the phone: the job ends once the printer answered (a Bambu printer is watched for
    // up to ten seconds); never longer than a minute here.
    std::thread([session, job, job_fn]() {
        Desk::JobAnswer   a;
        const long long   until = skipdlg_detail::steady_ms() + 60000;
        while (skipdlg_detail::steady_ms() < until) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            std::pair<int, std::string> res { 404, std::string() };
            bool                        done = false;
            try {
                if (job_fn) {
                    a    = job_fn(job);
                    done = true;
                } else {
                    res = RemoteAccess::get().monitor_job(job);
                }
            } catch (...) {}
            if (!done) a = Desk::parse_job(res.first, res.second);
            if (a.finished) break;
            if (RemoteAccess::gui_closing()) return; // the main window is going away
        }
        if (!a.finished) {
            a.finished = true;
            a.ok       = true; // still running: the printer may simply be slow to report it
        }
        RemoteAccess::post_to_main([session, a]() {
            if (session->owner != nullptr) session->owner->on_job_done(a.ok, a.message);
        });
    }).detach();
}

void SkipObjectsDialog::on_job_done(bool ok, const std::string& message)
{
    m_selection.clear();
    m_after = ok ? _L("Sent. The objects were read again from the printer.") :
                   skip_objects_text(message.empty() ? Desk::REFUSED_MESSAGE : message);
    if (!ok) {
        MessageDialog dlg(this, m_after, _L("Skip objects"), wxOK | wxICON_WARNING);
        dlg.ShowModal();
    }
    // After sending, the printer's own list: what it now reports as skipped.
    load();
}

void SkipObjectsDialog::on_dpi_changed(const wxRect&)
{
    m_btn_refresh->Rescale();
    m_btn_skip->Rescale();
    m_btn_close->Rescale();
    for (wxWindow* w : m_checks) static_cast<::CheckBox*>(w)->Rescale();
    m_canvas->rescale();
    m_list->SetMinSize(FromDIP(wxSize(250, 200)));
    Layout();
    Fit();
    Refresh();
}

void SkipObjectsDialog::on_sys_color_changed()
{
    wxGetApp().UpdateDlgDarkUI(this);
    rebuild_list();
    update_state();
    m_canvas->Refresh();
}

// ---- the sample ---------------------------------------------------------------------------------------------------

SkipObjectsSource skip_objects_sample_source(const Desk::Sample::Options& options)
{
    // The plate and the job's progress live as long as the window's source (and any worker still holding it).
    auto plate = std::make_shared<Desk::Sample::Plate>(options);
    auto asks  = std::make_shared<std::atomic<int>>(0);

    SkipObjectsSource src;
    src.title = _L("Skip objects (sample)");
    src.read  = [plate]() { return plate->view(); };
    src.skip  = [plate, asks](const std::vector<std::string>& ids) {
        // As long as a printer takes to answer the route, about.
        std::this_thread::sleep_for(std::chrono::milliseconds(700));
        const std::pair<int, std::string> res = plate->skip(ids);
        asks->store(0);
        BOOST_LOG_TRIVIAL(info) << "SkipObjectsDialog: sample skip of " << ids.size() << " objects answered " << res.first;
        return Desk::parse_send(res.first, res.second);
    };
    src.job = [asks](int) {
        // The job ends on the second look (about a second), as a printer lists the objects as skipped.
        Desk::JobAnswer a;
        a.finished = asks->fetch_add(1) >= 1;
        a.ok       = a.finished;
        return a;
    };
    return src;
}

// ---- a button's state ---------------------------------------------------------------------------------------------

SkipObjectsWatch::SkipObjectsWatch(Apply apply, long long period_ms) : m_apply(std::move(apply)), m_period_ms(period_ms) {}

SkipObjectsWatch::~SkipObjectsWatch() { *m_alive = false; }

void SkipObjectsWatch::poll(const std::string& key, Work work)
{
    *m_current          = key;
    const long long now = skipdlg_detail::steady_ms();
    if (key.empty() || !work || m_busy->load() || !m_throttle.due(key, now, m_period_ms)) return;
    if (m_busy->exchange(true)) return; // one at a time; the next poll asks again
    m_throttle.mark(key, now);
    std::shared_ptr<bool>              alive   = m_alive;
    std::shared_ptr<std::atomic<bool>> busy    = m_busy;
    std::shared_ptr<std::string>       current = m_current;
    Apply                              apply   = m_apply;
    std::thread([alive, busy, current, apply, key, work]() {
        std::pair<std::string, json> answer;
        try {
            answer = work();
        } catch (const std::exception& e) {
            BOOST_LOG_TRIVIAL(warning) << "SkipObjectsWatch: reading the row failed: " << e.what();
        } catch (...) {}
        Desk::ButtonState state = Desk::button_state(answer.second);
        state.target            = answer.first;
        const bool posted       = RemoteAccess::post_to_main([alive, busy, current, apply, key, state]() {
            busy->store(false);
            // Dropped when the button's owner is gone or has moved on to another printer meanwhile.
            if (*alive && *current == key && apply) apply(key, state);
        });
        if (!posted) busy->store(false);
    }).detach();
}

void SkipObjectsWatch::poll_bambu(const SkipObjects::Bambu::Push& push)
{
    const json        pj     = SkipObjects::Bambu::push_to_json(push);
    const std::string dev_id = push.dev_id;
    // The phone's row for this printer: the skip index (or the archive) is read on the worker.
    poll(Desk::push_key(push), [pj, dev_id]() { return std::make_pair(dev_id, RemoteControl::bambu_skip_row(pj)); });
}

void SkipObjectsWatch::poll_printer(const std::string& printer)
{
    poll(printer, [printer]() { return std::make_pair(printer, RemoteControl::skip_row(printer)); });
}

}} // namespace Slic3r::GUI
