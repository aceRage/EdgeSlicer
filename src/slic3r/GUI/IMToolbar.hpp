#ifndef slic3r_IMToolbar_hpp_
#define slic3r_IMToolbar_hpp_

#include <functional>
#include <string>
#include <vector>

#include "GLTexture.hpp"
#include "Event.hpp"
#include "PlateButtons.hpp"
#include <imgui/imgui.h>

#define DEFAULT_TOOLBAR_BUTTON_WIDTH    80.0f
#define DEFAULT_TOOLBAR_BUTTON_HEIGHT   80.0f

namespace Slic3r {
namespace GUI {

class IMToolbarItem
{
public:
    using SliceState = PlateButtons::SliceState;

    bool selected{ false };
    float percent{ -1.0f };
    GLTexture image_stats;
    GLTexture image_slicing;
    GLTexture image_idle;
    GLTexture image_failed;
    SliceState slice_state{ SliceState::UNSLICED };

    ImTextureID texture_id { 0 };
    std::vector<unsigned char> image_data;
    unsigned int image_width{ 0 };
    unsigned int image_height{ 0 };

    bool generate_texture();
    ~IMToolbarItem();
};

class IMToolbar {
private:
    bool m_enabled { false };

public:
    float icon_width;
    float icon_height;
    bool is_display_scrollbar;
    bool show_stats_item{ false };
    bool is_render_finish{false};
    IMToolbar() {
        icon_width = DEFAULT_TOOLBAR_BUTTON_WIDTH;
        icon_height = DEFAULT_TOOLBAR_BUTTON_HEIGHT;
    }

    void del_all_item();
    void del_stats_item();

    IMToolbarItem* m_all_plates_stats_item = nullptr;
    std::vector<IMToolbarItem*> m_items;
    // Edge: the plate each of m_items was made for. The list is out of date when the project's plates are others, or
    // when needs_rebuild says that their pictures were drawn again.
    std::vector<PlateButtons::Button> m_item_plates;
    bool needs_rebuild{ false };
    float fontScale;

    bool is_enabled() const { return m_enabled; }
    void set_enabled(bool enable);

    void set_icon_size(float width, float height) {
        icon_width = width;
        icon_height = height;
    }

    int get_items_count() { return m_items.size();  }
};

class IMReturnToolbar {
private:
    bool m_enabled{ false };
    ImTextureID texture_id;
    GLTexture   return_textrue;

public:
    IMReturnToolbar() {}

    bool init();
    bool is_enabled() const { return m_enabled; }
    void set_enabled(bool enable) { m_enabled = enable; }
    ImTextureID get_return_texture_id() { return texture_id; }
};

} // namespace GUI
} // namespace Slic3r

#endif // slic3r_IMToolbar_hpp_
