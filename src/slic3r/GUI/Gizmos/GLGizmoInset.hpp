#ifndef slic3r_GLGizmoInset_hpp_
#define slic3r_GLGizmoInset_hpp_

#include "GLGizmoPainterBase.hpp"

#include "slic3r/GUI/I18N.hpp"

#include <map>
#include <string>

namespace Slic3r::GUI {

// The Inset tool (tests/design_painted_inset.md, section 6): paints the areas PrintObject::make_painted_insets() sinks into the
// part, and edits the depth and the edge wall, both settings of the object.
class GLGizmoInset : public GLGizmoPainterBase
{
public:
    GLGizmoInset(GLCanvas3D& parent, const std::string& icon_filename, unsigned int sprite_id);

    void render_painter_gizmo() override;

protected:
    void        on_render_input_window(float x, float y, float bottom_limit) override;
    std::string on_get_name() const override;
    std::string get_toolbar_tooltip() const override;

    void show_tooltip_information(float caption_max, float x, float y);

    wxString handle_snapshot_action_name(bool shift_down, Button button_down) const override;

    std::string get_gizmo_entering_text() const override { return _u8L("Entering Inset"); }
    std::string get_gizmo_leaving_text() const override { return _u8L("Leaving Inset"); }
    std::string get_action_snapshot_name() const override { return _u8L("Inset editing"); }

    EnforcerBlockerType get_left_button_state_type() const override { return EnforcerBlockerType::INSET; }
    EnforcerBlockerType get_right_button_state_type() const override { return EnforcerBlockerType::NONE; }

    // BBS
    wchar_t                           m_current_tool = 0;

private:
    bool on_init() override;

    void update_model_object() override;
    const FacetsAnnotation *painted_facets(const ModelVolume &mv) const override { return &mv.inset_facets; }
    void update_from_model_object(bool first_update) override;

    // The depth and edge wall rows of the panel.
    void render_settings(ModelObject &mo, float input_left, float input_width, float tooltip_width);
    void set_object_option(ModelObject &mo, const std::string &key, ConfigOption *value, bool undo_step);
    void store_depth(ModelObject &mo, bool undo_step);

    void             on_opening() override {}
    void             on_shutdown() override;
    PainterGizmoType get_painter_type() const override;

    // This map holds all translated description texts, so they can be easily referenced during layout calculations
    // etc. When language changes, GUI is recreated, and this class constructed again, so the change takes effect.
    std::map<std::string, wxString> m_desc;

    // The depth field; while it is edited it is not read back from the object, so "0." can be typed on the way to "0.4".
    float m_depth        = 0.6f;
    bool  m_depth_edited = false;
};

} // namespace Slic3r::GUI

#endif // slic3r_GLGizmoInset_hpp_
