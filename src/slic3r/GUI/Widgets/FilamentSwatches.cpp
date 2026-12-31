#include "FilamentSwatches.hpp"

#include <algorithm>

#include <wx/dcbuffer.h>
#include <wx/dcclient.h>

#include "Label.hpp"
#include "NozzleStrip.hpp"
#include "StaticBox.hpp"

#include "libslic3r/SidebarLayout.hpp"

namespace Slic3r { namespace GUI {

using namespace SidebarLayout;

FilamentSwatches::FilamentSwatches(wxWindow *parent)
    : wxWindow(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE | wxFULL_REPAINT_ON_RESIZE)
{
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    Bind(wxEVT_PAINT, &FilamentSwatches::on_paint, this);
}

void FilamentSwatches::set_swatches(std::vector<wxBitmap> swatches)
{
    m_swatches = std::move(swatches);
    InvalidateBestSize();
    Refresh();
}

int FilamentSwatches::full_width() const
{
    const int n = int(m_swatches.size());
    return n * FromDIP(SWATCH) + std::max(0, n - 1) * FromDIP(SWATCH_GAP);
}

wxSize FilamentSwatches::DoGetBestClientSize() const { return wxSize(FromDIP(SWATCH), FromDIP(SWATCH)); }

int FilamentSwatches::shown_in(int width) const
{
    wxClientDC dc(const_cast<FilamentSwatches *>(this));
    dc.SetFont(Label::Body_12);
    return swatches_shown(int(m_swatches.size()), width, FromDIP(SWATCH), FromDIP(SWATCH_GAP),
                          dc.GetTextExtent(wxString::Format("+%d", int(m_swatches.size()))).x);
}

std::vector<AgentRegion> FilamentSwatches::agent_regions() const
{
    AgentRegion all;
    all.kind  = "filament_swatches";
    all.label = wxString::Format("%d", int(m_swatches.size()));
    all.value = wxString::Format("%d shown", shown_in(GetClientSize().x));
    all.rect  = GetClientRect();
    all.at    = wxPoint(all.rect.width / 2, all.rect.height / 2);
    return { all };
}

void FilamentSwatches::on_paint(wxPaintEvent &)
{
    wxAutoBufferedPaintDC dc(this);
    dc.SetBackground(wxBrush(StaticBox::GetParentBackgroundColor(GetParent())));
    dc.Clear();
    const wxSize size  = GetClientSize();
    const int    step  = FromDIP(SWATCH + SWATCH_GAP);
    const int    count = shown_in(size.x);
    for (int i = 0; i < count; ++i)
        if (const wxBitmap &bmp = m_swatches[size_t(i)]; bmp.IsOk())
            dc.DrawBitmap(bmp, i * step, (size.y - int(bmp.GetScaledHeight())) / 2, true);
    if (count < int(m_swatches.size())) {
        const wxString more = wxString::Format("+%d", int(m_swatches.size()) - count);
        dc.SetFont(Label::Body_12);
        dc.SetTextForeground(NozzleStyle::text());
        dc.DrawText(more, count * step, (size.y - dc.GetTextExtent(more).y) / 2);
    }
}

}} // namespace Slic3r::GUI
