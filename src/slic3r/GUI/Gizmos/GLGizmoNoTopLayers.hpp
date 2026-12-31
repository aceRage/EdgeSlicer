#ifndef slic3r_GLGizmoNoTopLayers_hpp_
#define slic3r_GLGizmoNoTopLayers_hpp_

#include "GLGizmoPainterBase.hpp"

#include "libslic3r/Point.hpp"
#include "slic3r/GUI/I18N.hpp"

#include <cstddef>
#include <map>
#include <string>
#include <vector>

namespace Slic3r::GUI {

// The No top layers tool (tests/design_no_top_layers.md, section 2): paints the level tops that print open, without a top shell
// (libslic3r/NoTopLayers.hpp). The Inset tool without its depths.
class GLGizmoNoTopLayers : public GLGizmoPainterBase
{
public:
    GLGizmoNoTopLayers(GLCanvas3D& parent, const std::string& icon_filename, unsigned int sprite_id);

    void render_painter_gizmo() override;

protected:
    void        on_render_input_window(float x, float y, float bottom_limit) override;
    std::string on_get_name() const override;
    std::string get_toolbar_tooltip() const override;

    void show_tooltip_information(float caption_max, float x, float y);

    wxString handle_snapshot_action_name(bool shift_down, Button button_down) const override;

    std::string get_gizmo_entering_text() const override { return _u8L("Entering No top layers"); }
    std::string get_gizmo_leaving_text() const override { return _u8L("Leaving No top layers"); }
    std::string get_action_snapshot_name() const override { return _u8L("No top layers editing"); }

    EnforcerBlockerType get_left_button_state_type() const override { return EnforcerBlockerType::OPEN_TOP; }
    EnforcerBlockerType get_right_button_state_type() const override { return EnforcerBlockerType::NONE; }
    ColorRGBA           get_cursor_sphere_left_button_color() const override;

    wchar_t m_current_tool = 0;

private:
    bool on_init() override;

    void                    update_model_object() override;
    const FacetsAnnotation *painted_facets(const ModelVolume &mv) const override { return &mv.open_top_facets; }
    void                    update_from_model_object(bool first_update) override;

    void             on_opening() override {}
    void             on_shutdown() override;
    PainterGizmoType get_painter_type() const override;

    // Whether some of the paint lies where it does nothing. Looked up again once a stroke has ended.
    bool painted_off_level(const ModelObject &mo);

    // This map holds all translated description texts, so they can be easily referenced during layout calculations
    // etc. When language changes, GUI is recreated, and this class constructed again, so the change takes effect.
    std::map<std::string, wxString> m_desc;

    // The answer of painted_off_level(), and the paint and the placing of each part it was worked out for.
    bool                     m_off_level{ false };
    std::vector<size_t>      m_off_level_revisions;
    std::vector<Transform3d> m_off_level_trafos;
};

} // namespace Slic3r::GUI

#endif // slic3r_GLGizmoNoTopLayers_hpp_
