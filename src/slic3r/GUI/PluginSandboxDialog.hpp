#ifndef slic3r_GUI_PluginSandboxDialog_hpp_
#define slic3r_GUI_PluginSandboxDialog_hpp_

#include <string>

class wxWindow;

namespace Slic3r {
namespace GUI {

// "Run without the sandbox" for Python plugins (tests/design_plugins_unsandboxed_mode.md, UM-2): the
// questions and the actions behind Home > Plugins, the plugin inspector and Preferences. Compiled
// only with EDGE_PYTHON_PLUGINS.
//
// The mode is only ever turned on by the user's answer in the dialog shown here. Pages (Home, the
// inspector) can ask for the dialog; they cannot answer it, and neither they nor a plugin, a host call,
// background work, the phone hub or the command line can store the choice. All functions: UI thread.
namespace PluginSandboxUi {

// Once, after the plugin runtime started: badges, tab marks and the update notice follow the helpers'
// real sandbox state from then on.
void start();

// The one-time warning for this plugin's current files. True when the user chose to run it without
// the sandbox and the choice was stored; its helper then restarts at the next use. Shown only on the UI
// thread of a visible main window (HomeTab::may_ask_about_sandbox); false with `error` empty when the
// user kept the sandbox or the question could not be shown.
bool ask_run_without_sandbox(wxWindow* parent, const std::string& plugin_key, std::string& error);

// "Use the sandbox again": no question. The unsandboxed helper stops at once.
bool use_sandbox_again(const std::string& plugin_key, std::string& error);

// Preferences > "Allow plugins to run without the sandbox" being ticked. Names the plugins whose
// stored choice would count again. False: leave it off.
bool confirm_allow(wxWindow* parent);
// The preference was saved as `allowed`. Off: every unsandboxed helper stops at once.
void allow_changed(bool allowed);

// Stops helpers without the sandbox whose plugin's files changed, and shows one notice for each plugin
// that an update put back in the sandbox since the last call; its link opens the question again. Called when Home > Plugins is shown or installs a plugin, and by helper starts.
void announce_updated_plugins();

} // namespace PluginSandboxUi
} // namespace GUI
} // namespace Slic3r

#endif
