#pragma once

// Main-window tabs for the pages (orca.pages) of hosted plugins, owner 2026-12-03. Only built with
// EDGE_PYTHON_PLUGINS. The rules (what gets a tab, message routing, helper parking) are in
// plugin/host/PluginPages.hpp; this is the wx side.
//
// The tabs come after every built-in tab (MainFrame keeps its own tabs, Layerling included, in
// front of them, so the TabPosition indices are unchanged). A tab's web view is built the first
// time the tab is shown.

#include <memory>
#include <string>
#include <vector>

class Notebook;
class wxWindow;

namespace Slic3r::GUI {

class PluginPageTab;

class PluginPageTabs
{
public:
    explicit PluginPageTabs(Notebook* book);
    ~PluginPageTabs();

    PluginPageTabs(const PluginPageTabs&)            = delete;
    PluginPageTabs& operator=(const PluginPageTabs&) = delete;

    // Adds, updates and removes tabs to match plugin_pages::list_hosted_pages(). UI thread. Runs by
    // itself (CallAfter) whenever a plugin or capability loads or unloads.
    void sync();
    // Index of the first plugin tab in the notebook, or its page count when there is none: the
    // place for a built-in tab added later (Layerling).
    int  first_index() const;
    // The notebook selected `page` (any page): a plugin tab builds its web view the first time.
    void on_page_selected(wxWindow* page);
    void sys_color_changed();
    // "No sandbox" in front of the name on the tabs whose plugin's helper EdgeSlicer saw running without
    // the sandbox. UI thread; called when a helper's sandbox status changes and by sync().
    void update_sandbox_marks();
    // The hidden-tabs key of `page` when it is a plugin tab ("plugin:<plugin key>/<page name>",
    // TabVisibility.hpp), "" otherwise.
    std::string hide_key_for(const wxWindow* page) const;
    // Removes every plugin tab and stops reacting to plugin changes. Called before the main window
    // goes; also from the destructor.
    void shutdown();

private:
    void remove_tab(PluginPageTab* tab);

    Notebook*                   m_book{nullptr};
    std::vector<PluginPageTab*> m_tabs;
    std::shared_ptr<bool>       m_alive;
};

} // namespace Slic3r::GUI
