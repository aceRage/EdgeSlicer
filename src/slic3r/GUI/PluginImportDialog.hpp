#ifndef slic3r_GUI_PluginImportDialog_hpp_
#define slic3r_GUI_PluginImportDialog_hpp_

// The question EdgeSlicer asks before files from a plugin go on the plate
// (orca.host.Plater.import_files, tests/design_plugin_downloads.md D5-D7). EDGE_PYTHON_PLUGINS only.

#include <slic3r/plugin/PluginImportApi.hpp>

#include <wx/dialog.h>

class wxCheckBox;
class wxRadioButton;

namespace Slic3r { namespace GUI {

class PluginImportDialog : public wxDialog
{
public:
    PluginImportDialog(wxWindow* parent, const plugin_import::DialogRequest& request);

    plugin_import::DialogAnswer answer() const;

private:
    wxCheckBox*    m_always       = nullptr;
    wxRadioButton* m_geometry     = nullptr;
    wxRadioButton* m_with_settings = nullptr;
    wxRadioButton* m_project      = nullptr;
};

}} // namespace Slic3r::GUI

#endif // slic3r_GUI_PluginImportDialog_hpp_
