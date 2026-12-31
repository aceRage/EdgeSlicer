#ifndef slic3r_GUI_SettingsPageStrip_hpp_
#define slic3r_GUI_SettingsPageStrip_hpp_

// Edge: which page an item of a settings tab's page strip stands for. The strip lists only the pages the view
// shows, so an item's number is not the page's number in Tab::m_pages as soon as an earlier page is hidden.
// Free of windows: tests/slic3rutils/settings_page_strip_tests.cpp.

#include <cstddef>
#include <vector>

namespace SettingsPageStrip {

// For every item of the strip the number of the page with its title, -1 where none has it.
template<class Title> std::vector<int> pages_of_items(const std::vector<Title>& items, const std::vector<Title>& page_titles)
{
    std::vector<int> pages;
    pages.reserve(items.size());
    for (const Title& item : items) {
        int found = -1;
        for (size_t i = 0; i < page_titles.size() && found < 0; ++i)
            if (page_titles[i] == item)
                found = int(i);
        pages.push_back(found);
    }
    return pages;
}

// The first item of the strip whose page `wanted(page number)` accepts, -1 where none does.
template<class Title, class Wanted>
int item_of_page(const std::vector<Title>& items, const std::vector<Title>& page_titles, Wanted&& wanted)
{
    const std::vector<int> pages = pages_of_items(items, page_titles);
    for (size_t item = 0; item < pages.size(); ++item)
        if (pages[item] >= 0 && wanted(pages[item]))
            return int(item);
    return -1;
}

} // namespace SettingsPageStrip

#endif // !slic3r_GUI_SettingsPageStrip_hpp_
