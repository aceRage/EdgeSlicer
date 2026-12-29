#ifndef slic3r_GLGizmoInset_hpp_
#define slic3r_GLGizmoInset_hpp_

#include "GLGizmoPainterBase.hpp"

#include "libslic3r/ObjectID.hpp"
#include "libslic3r/PaintedInsetGhost.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "slic3r/GUI/GLModel.hpp"
#include "slic3r/GUI/I18N.hpp"

#include <array>
#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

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
    void render_seal(ModelObject &mo, float tooltip_width);
    // The depth pockets in flat tops are cut with: whole layers, where all layers are as high.
    double level_depth(const ModelObject &mo, double depth) const;

    struct GhostView
    {
        // Each part has its own, so paint on one leaves the others alone.
        struct Part
        {
            PaintedInset::Ghost      ghost;
            PaintedInset::Ghost::Key key;
            GLModel                  model;
            double                   build_ms{ 0. }; // the last time it was made anew
        };
        std::vector<std::unique_ptr<Part>> parts;
        // The pockets on the section plane.
        GLModel                  cut;
        std::array<double, 4>    cut_plane{ 0., 0., 0., 0. };
        bool                     cut_known{ false };

        GhostView() = default;
        // The models hold buffers of the graphics card. Assigning another view would lose them.
        GhostView(const GhostView &) = delete;
        GhostView &operator=(const GhostView &) = delete;
        void clear();
    };

    // "Show result": the paint moved into the part, drawn in place of the painted surface.
    // Brings the ghost up to date. False when the paint is to be shown as it is.
    bool update_ghost();
    static void upload_ghost(GhostView::Part &part);
    void render_ghost();
    void render_ghost_cut();

    void             on_opening() override {}
    void             on_shutdown() override;
    PainterGizmoType get_painter_type() const override;

    // This map holds all translated description texts, so they can be easily referenced during layout calculations
    // etc. When language changes, GUI is recreated, and this class constructed again, so the change takes effect.
    std::map<std::string, wxString> m_desc;

    // The depth field; while it is edited it is not read back from the object, so "0." can be typed on the way to "0.4".
    float m_depth        = 0.6f;
    bool  m_depth_edited = false;

    bool  m_show_result  = true;

    // The setting of its own an object had when "Seal for resin" was ticked, to give it back.
    std::map<ObjectID, std::optional<ResinWellMode>> m_seal_replaced;

    GhostView m_ghost;
};

} // namespace Slic3r::GUI

#endif // slic3r_GLGizmoInset_hpp_
