#include "ParamsDialog.hpp"
#include "I18N.hpp"
#include "ParamsPanel.hpp"
#include "GUI_App.hpp"
#include "MainFrame.hpp"
#include "Plater.hpp"
#include "Tab.hpp"

#include "libslic3r/Utils.hpp"

#include <boost/log/trivial.hpp>

#ifdef _WIN32
#include <windows.h>
#endif

namespace pt = boost::property_tree;
typedef pt::ptree JSON;

namespace Slic3r { 
namespace GUI {


ParamsDialog::ParamsDialog(wxWindow * parent)
	: DPIDialog(parent, wxID_ANY,  "", wxDefaultPosition,
		wxDefaultSize, wxCAPTION | wxCLOSE_BOX | wxRESIZE_BORDER)
{
	m_panel = new ParamsPanel(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBK_LEFT | wxTAB_TRAVERSAL);
	auto* topsizer = new wxBoxSizer(wxVERTICAL);
	topsizer->Add(m_panel, 1, wxALL | wxEXPAND, 0, NULL);

	SetSizerAndFit(topsizer);
	SetSize({75 * em_unit(), 60 * em_unit()});

	Layout();
	Center();
    Bind(wxEVT_SHOW, [this](auto &event) {
        if (IsShown()) {
            // On Windows wxEVT_SHOW also arrives when the owner window is minimised or restored
            // (WM_SHOWWINDOW with SW_PARENTCLOSING / SW_PARENTOPENING) while IsShown() stays true.
            // A second disabler here used to overwrite the first, which was never deleted, so the
            // main window stayed disabled after this dialog closed.
            if (m_winDisabler != nullptr) {
                BOOST_LOG_TRIVIAL(warning) << "ParamsDialog: show event while already shown (event shown "
                                           << event.IsShown() << "); keeping the existing window disabler";
                return;
            }
#ifdef _WIN32
            // Created before the main window is shown, so wx left the dialog without an owner and the main window
            // could cover it, e.g. when a dropdown opens. Own it only while shown: a hidden owned dialog appears
            // in the taskbar peek of the main window (#17124).
            ::SetWindowLongPtr(GetHWND(), GWLP_HWNDPARENT, LONG_PTR(wxGetApp().mainframe->GetHWND()));
#endif
            m_winDisabler = new wxWindowDisabler(this);
        } else {
            delete m_winDisabler;
            m_winDisabler = nullptr;
#ifdef _WIN32
            ::SetWindowLongPtr(GetHWND(), GWLP_HWNDPARENT, 0);
#endif
        }
    });
	Bind(wxEVT_CLOSE_WINDOW, [this](auto& event) {
#if 0
		auto tab = dynamic_cast<Tab *>(m_panel->get_current_tab());
        if (event.CanVeto() && tab->m_presets->current_is_dirty()) {
			bool ok = tab->may_discard_current_dirty_preset();
			if (!ok)
				event.Veto();
            else {
                tab->m_presets->discard_current_changes();
                tab->load_current_preset();
                Hide();
            }
        } else {
            Hide();
        }
#else
        auto *tab = m_panel ? dynamic_cast<Tab *>(m_panel->get_current_tab()) : nullptr;
        Hide();
        if (tab && tab->type() == Preset::TYPE_PRINTER) {
            // Orca #15916: normalize only after the dialog closes, when the final capability is known.
            auto &preset_bundle = *wxGetApp().preset_bundle;
            const PlateBedTypes::Allowed allowed =
                PlateBedTypes::allowed_bed_types(preset_bundle.printers.get_edited_preset().config, preset_bundle.is_bbl_vendor());
            if (m_initial_bed_types.any != allowed.any || m_initial_bed_types.types != allowed.types)
                wxGetApp().plater()->normalize_bed_types(true);
        }
        if (!m_editing_filament_id.empty()) {
            Filamentinformation *filament_info = new Filamentinformation();
            filament_info->filament_id        = m_editing_filament_id;
            wxQueueEvent(wxGetApp().plater(), new SimpleEvent(EVT_MODIFY_FILAMENT, filament_info));
            m_editing_filament_id.clear();
        }
#endif
        wxGetApp().sidebar().finish_param_edit();
        if (m_on_close_once) {
            std::function<void()> cb = std::move(m_on_close_once);
            m_on_close_once          = nullptr;
            wxGetApp().CallAfter(cb);
        }
    });

    //wxGetApp().UpdateDlgDarkUI(this);
}

void ParamsDialog::Popup()
{
    wxGetApp().UpdateDlgDarkUI(this);
    Center();
    if (m_panel && m_panel->get_current_tab()) {
        bool just_edit = false;
        if (!m_editing_filament_id.empty()) just_edit = true;
        auto *tab = dynamic_cast<Tab *>(m_panel->get_current_tab());
        tab->set_just_edit(just_edit);
        if (tab->type() == Preset::TYPE_PRINTER) {
            // Orca #15916: remember the initial bed type capability and compare it when the dialog closes.
            // Bambu profiles support multiple bed types even when the option is unset; the U1 has its own three.
            auto &preset_bundle = *wxGetApp().preset_bundle;
            m_initial_bed_types =
                PlateBedTypes::allowed_bed_types(preset_bundle.printers.get_edited_preset().config, preset_bundle.is_bbl_vendor());
        }
    }
    Show();
}

void ParamsDialog::on_dpi_changed(const wxRect &suggested_rect)
{
	Fit();
	SetSize({75 * em_unit(), 60 * em_unit()});
	m_panel->msw_rescale();
	Refresh();
}

} // namespace GUI
} // namespace Slic3r
