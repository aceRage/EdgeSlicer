#ifndef slic3r_GLGizmoPainterBase_hpp_
#define slic3r_GLGizmoPainterBase_hpp_

#include "GLGizmoBase.hpp"

#include "slic3r/GUI/GLModel.hpp"

#include "libslic3r/ObjectID.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include "libslic3r/Model.hpp"

#include <cereal/types/vector.hpp>
#include <glad/gl.h>

#include <memory>

class wxTimer;


namespace Slic3r::GUI {

enum class SLAGizmoEventType : unsigned char;
class ClippingPlane;
struct Camera;
class GLGizmoMmuSegmentation;
class Selection;

enum class PainterGizmoType {
    FDM_SUPPORTS,
    SEAM,
    MM_SEGMENTATION,
    FUZZY_SKIN,
    TEXTURE_DISPLACEMENT,
    PAINT_SPLIT,
    INSET,
    NO_TOP_LAYERS
};

class TriangleSelectorGUI : public TriangleSelector {
public:
    explicit TriangleSelectorGUI(const TriangleMesh& mesh, float edge_limit = 0.6f)
        : TriangleSelector(mesh, edge_limit) {}
    virtual ~TriangleSelectorGUI() = default;

    virtual void render(ImGuiWrapper* imgui, const Transform3d& matrix);
    //void         render(const Transform3d& matrix) { this->render(nullptr, matrix); }
    void         set_wireframe_needed(bool need_wireframe) { m_need_wireframe = need_wireframe; }
    bool         get_wireframe_needed() { return m_need_wireframe; }

    // BBS
    void request_update_render_data(bool paint_changed = false)
    {
        m_update_render_data = true;
        m_paint_changed |= paint_changed;
        if (paint_changed)
            m_paint_revision = next_paint_revision();
    }
    // Another number for each state of the paint, and for each selector.
    size_t paint_revision() const { return m_paint_revision; }

    // BBS
    static ColorRGBA enforcers_color;
    static ColorRGBA blockers_color;

#ifdef PRUSASLICER_TRIANGLE_SELECTOR_DEBUG
    void render_debug(ImGuiWrapper* imgui);
    bool m_show_triangles{false};
    bool m_show_invalid{false};
#endif

protected:
    bool m_update_render_data = false;
    // BBS
    bool m_paint_changed = true;
    static size_t next_paint_revision();
    size_t        m_paint_revision = next_paint_revision();

    static ColorRGBA get_seed_fill_color(const ColorRGBA &base_color);

private:
    void update_render_data();

    GLModel                m_iva_enforcers;
    GLModel                m_iva_blockers;
    std::array<GLModel, 3> m_iva_seed_fills;
#ifdef PRUSASLICER_TRIANGLE_SELECTOR_DEBUG
    std::array<GLModel, 3> m_varrays;
#endif // PRUSASLICER_TRIANGLE_SELECTOR_DEBUG

protected:
    GLModel                      m_paint_contour;

    void update_paint_contour();
    void render_paint_contour(const Transform3d& matrix);

    bool                                m_need_wireframe {false};
};

// BBS
struct TrianglePatch {
    std::vector<float>  patch_vertices;
    // Shared with the multicolor (MMU) renderer, which still draws indexed geometry.
    // The paint patch renderer stores three unique vertices per triangle and draws them in order.
    std::vector<int> triangle_indices;
    std::vector<int> facet_indices;
    EnforcerBlockerType type = EnforcerBlockerType::NONE;
    std::set<EnforcerBlockerType> neighbor_types;
    // if area is larger than GapAreaMax, stop accumulate left triangle areas to improve performance
    float area = 0.f;

    // Vertices are already in draw order, so the paint patch renderer needs no element buffer.
    // with_barycentric selects Edge's wireframe layout (position + barycentric, 6 floats);
    // otherwise only positions are stored (3 floats).
    void append_triangle(const stl_vertex& a, const stl_vertex& b, const stl_vertex& c, bool with_barycentric)
    {
        if (with_barycentric) {
            patch_vertices.insert(patch_vertices.end(), {
                a(0), a(1), a(2), 1.f, 0.f, 0.f,
                b(0), b(1), b(2), 0.f, 1.f, 0.f,
                c(0), c(1), c(2), 0.f, 0.f, 1.f
            });
        } else {
            patch_vertices.insert(patch_vertices.end(), {
                a(0), a(1), a(2),
                b(0), b(1), b(2),
                c(0), c(1), c(2)
            });
        }
    }

    // Sum triangle areas from packed vertices. stride is 6 in wireframe layout and 3 otherwise.
    double fragment_area(int stride, float max_limit_area) const;

    bool is_fragment() const;
};

class TriangleSelectorPatch : public TriangleSelectorGUI {
public:
    explicit TriangleSelectorPatch(const TriangleMesh& mesh, const std::vector<ColorRGBA> ebt_colors, float edge_limit = 0.6f)
        : TriangleSelectorGUI(mesh, edge_limit), m_ebt_colors(ebt_colors) {}
    virtual ~TriangleSelectorPatch() = default;

    // Render current selection. Transformation matrices are supposed
    // to be already set.
    void render(ImGuiWrapper* imgui, const Transform3d& matrix) override;
    // TriangleSelector.m_triangles => m_gizmo_scene.triangle_patches
    void update_triangles_per_type();
    // m_gizmo_scene.triangle_patches => TriangleSelector.m_triangles
    void update_selector_triangles();
    void update_triangles_per_patch();

    void set_ebt_colors(const std::vector<ColorRGBA> ebt_colors) { m_ebt_colors = ebt_colors; }
    // Brush slots 1 and 2 follow the color set; extra Edge states keep m_ebt_colors.
    void set_live_brush_colors(bool live) { m_live_brush_colors = live; }
    // The states are the depth slots of the Inset tool, in the colors the color set has for them.
    void set_live_inset_colors(bool live) { m_live_inset_colors = live; }
    // State 1 is the paint of the No top layers tool, in the color the color set has for it.
    void set_live_open_top_color(bool live) { m_live_open_top_color = live; }
    ColorRGBA state_color(size_t idx) const;
    // Leaves the painted triangles out of render(), for a gizmo that draws something else in their place.
    void set_hide_painted(bool hide) { m_hide_painted = hide; }
    void set_filter_state(bool is_filter_state);

    constexpr static float GapAreaMin = 0.f;
    constexpr static float GapAreaMax = 5.f;
    constexpr static float GapAreaStep = 0.2f;

    // BBS: fix me
    static float gap_area;

protected:
    // Release the geometry data, release OpenGL VBOs.
    void release_geometry();
    // Finalize the initialization of the geometry, upload the geometry to OpenGL VBO objects
    // and release the CPU vertex storage after it has been loaded into the VBOs.
    void finalize_vertices();

    void clear()
    {
        // BBS
        this->m_vertices_VBO_ids.clear();
        this->m_vertex_counts.clear();

        for (TrianglePatch& patch : this->m_triangle_patches)
        {
            patch.patch_vertices.clear();
            patch.triangle_indices.clear();
        }
        this->m_triangle_patches.clear();
    }

    [[nodiscard]] inline bool has_VBOs(size_t patch_idx) const
    {
        assert(patch_idx < this->m_vertices_VBO_ids.size());
        return this->m_vertices_VBO_ids[patch_idx] != 0;
    }

    //std::vector<float>          m_patch_vertices;
    std::vector<TrianglePatch>  m_triangle_patches;

    // When the vertices are loaded into the graphics card as Vertex Buffer Objects,
    // the CPU vertex storage is released and these counts keep the original vertex totals.
    std::vector<size_t>         m_vertex_counts;
    // 6 floats per vertex in wireframe layout, 3 otherwise. Set when patches are packed.
    int                         m_patch_vertex_stride{ 3 };

    // IDs of the Vertex Array Objects, into which the geometry has been loaded.
    // Zero if the VBOs are not sent to GPU yet.
    unsigned int                m_vertices_VAO_id{ 0 };
    //unsigned int                m_vertices_VBO_id{ 0 };
    std::vector<unsigned int>   m_vertices_VBO_ids;

    std::vector<ColorRGBA> m_ebt_colors;
    bool                   m_live_brush_colors { false };
    bool                   m_live_inset_colors { false };
    bool                   m_live_open_top_color { false };
    bool                   m_hide_painted { false };

    bool                        m_filter_state = false;

private:
    void update_render_data();
    void render(int buffer_idx, bool show_wireframe=false);
};


// Following class is a base class for a gizmo with ability to paint on mesh
// using circular blush (such as FDM supports gizmo and seam painting gizmo).
// The purpose is not to duplicate code related to mesh painting.
class GLGizmoPainterBase : public GLGizmoBase
{
private:
    ObjectID m_old_mo_id;
    size_t m_old_volumes_size = 0;
    void on_render() override {}

public:
    GLGizmoPainterBase(GLCanvas3D& parent, const std::string& icon_filename, unsigned int sprite_id);
    ~GLGizmoPainterBase() override;
    void data_changed(bool is_serializing) override;
    virtual bool gizmo_event(SLAGizmoEventType action, const Vec2d& mouse_position, bool shift_down, bool alt_down, bool control_down);

    // Following function renders the triangles and cursor. Having this separated
    // from usual on_render method allows to render them before transparent
    // objects, so they can be seen inside them. The usual on_render is called
    // after all volumes (including transparent ones) are rendered.
    virtual void render_painter_gizmo() = 0;

    virtual const float get_cursor_radius_min() const { return CursorRadiusMin; }
    virtual const float get_cursor_radius_max() const { return CursorRadiusMax; }
    virtual const float get_cursor_radius_step() const { return CursorRadiusStep; }

    // BBS: just for CursorType::HeightRange
    virtual const float get_cursor_height_min() const { return CursorHeightMin; }
    virtual const float get_cursor_height_max() const { return CursorHeightMax; }
    virtual const float get_cursor_height_step() const { return CursorHeightStep; }

    /// <summary>
    /// Implement when want to process mouse events in gizmo
    /// Click, Right click, move, drag, ...
    /// </summary>
    /// <param name="mouse_event">Keep information about mouse click</param>
    /// <returns>Return True when use the information and don't want to
    /// propagate it otherwise False.</returns>
    bool on_mouse(const wxMouseEvent &mouse_event) override;

    // Edge (Spread paint): Esc while a spread is held. Restores the paint from before the press
    // and returns true; returns false when no spread is held.
    bool on_spread_escape();

protected:
    virtual void render_triangles(const Selection& selection) const;
    void render_cursor();
    // radius_px > 0: a fixed screen radius instead of the brush size (the Spread seed ring).
    void render_cursor_circle(float radius_px = -1.f);
    // center/radius (mesh coordinates / world mm) default to the hit point and the brush size.
    void render_cursor_sphere(const Transform3d& trafo, const Vec3f *center = nullptr, float radius = -1.f, float alpha = -1.f) const;
    // BBS
    void render_cursor_height_range(const Transform3d& trafo) const;
    //BBS: add logic to distinguish the first_time_update and later_update
    virtual void update_model_object() = 0;
    virtual void update_from_model_object(bool first_update) = 0;
    // The facets of `mv` this gizmo paints, which update_model_object() writes the selectors to; nullptr where
    // that is not one FacetsAnnotation per volume, and then every stroke is taken as a change.
    virtual const FacetsAnnotation *painted_facets(const ModelVolume &mv) const { return nullptr; }
    // Whether the selectors hold paint the model does not have yet, i.e. whether a stroke changed anything.
    // Virtual for Paint Split, whose selection is not volume paint and is compared with its own archive.
    virtual bool paint_differs_from_model() const;

    virtual ColorRGBA get_cursor_sphere_left_button_color() const  { return { 0.0f, 0.0f, 1.0f, 0.25f }; }
    virtual ColorRGBA get_cursor_sphere_right_button_color() const { return { 1.0f, 0.0f, 0.0f, 0.25f }; }
    // BBS
    virtual ColorRGBA get_cursor_hover_color() const { return { 0.f, 0.f, 0.f, 0.25f }; }

    virtual EnforcerBlockerType get_left_button_state_type() const { return EnforcerBlockerType::ENFORCER; }
    virtual EnforcerBlockerType get_right_button_state_type() const { return EnforcerBlockerType::BLOCKER; }

    float m_cursor_radius = 1.f;
    // BBS
    float m_cursor_height = 0.2f;
    static constexpr float CursorRadiusMin  = 0.4f; // cannot be zero
    static constexpr float CursorRadiusMax  = 8.f;
    static constexpr float CursorRadiusStep = 0.2f;
    static constexpr float CursorHeightMin = 0.1f; // cannot be zero
    static constexpr float CursorHeightMax = 8.f;
    static constexpr float CursorHeightStep = 0.2f;

    // For each model-part volume, store status and division of the triangles.
    std::vector<std::unique_ptr<TriangleSelectorGUI>> m_triangle_selectors;

    TriangleSelector::CursorType m_cursor_type = TriangleSelector::SPHERE;

    enum class ToolType {
        BRUSH,
        BUCKET_FILL,
        SMART_FILL,
        // BBS
        GAP_FILL,
        // Edge: press and hold, the paint grows over the surface (libslic3r/SpreadPaint.hpp)
        SPREAD,
        // Edge (Airbrush P2): a held spray into the colour field, baked into paint on release
        // (libslic3r/Airbrush/AirbrushSession.hpp). Only the colour gizmo offers it.
        AIRBRUSH,
    };

    struct ProjectedMousePosition
    {
        Vec3f  mesh_hit;
        int    mesh_idx;
        size_t facet_idx;
    };

    // BBS: projected result of mouse height range for a mesh
    struct ProjectedHeightRange
    {
        float   z_world;
        int     mesh_idx;
        size_t  first_facet_idx;
    };

    bool     m_triangle_splitting_enabled = true;
    ToolType m_tool_type                  = ToolType::BRUSH;
    float    m_smart_fill_angle           = 30.f;

    bool     m_paint_on_overhangs_only          = false;
    float    m_highlight_by_angle_threshold_deg = 0.f;
    float    get_highlight_angle_limit_deg() const;

    GLModel m_circle;
    Vec2d m_old_center{ Vec2d::Zero() };
    float m_old_cursor_radius{ 0.0f };
    static constexpr float SmartFillAngleMin  = 0.0f;
    static constexpr float SmartFillAngleMax  = 90.f;
    static constexpr float SmartFillAngleStep = 1.f;

    // Orca: paint behavior enchancement
    bool m_vertical_only = false;
    bool m_horizontal_only = false;

    // Edge: Spread tool options, kept in the app config (see load_spread_settings()).
    static constexpr int SpreadSpeedStops = 5;      // Slowest, Slower, Normal, Faster, Fastest
    static constexpr int SpreadSpeedDefault = 2;    // Normal
    int   m_spread_speed            = SpreadSpeedDefault;
    float m_spread_max_radius       = 0.f;          // world mm over the surface, 0 = unlimited
    bool  m_spread_relative_to_seed = false;        // angle limit against the seed facet, not the neighbour
    bool  m_spread_keep_existing    = false;        // leave other states alone; fully painted facets stop it
    // Growth speed of a stop, in screen pixels per second at the seed's depth.
    static float spread_speed_px_per_s(int stop);
    void load_spread_settings();
    void save_spread_settings() const;
    // Radius (world mm) of the spread being held, or a negative number when none is.
    float spread_radius() const;
    // The "12.4 mm" label next to the cursor while a spread is held (call inside the ImGui frame).
    void render_spread_label() const;

    // It stores the value of the previous mesh_id to which the seed fill was applied.
    // It is used to detect when the mouse has moved from one volume to another one.
    int      m_seed_fill_last_mesh_id     = -1;

    enum class Button {
        None,
        Left,
        Right
    };

    struct ClippingPlaneDataWrapper
    {
        std::array<float, 4> clp_dataf;
        std::array<float, 2> z_range;
    };

    ClippingPlaneDataWrapper get_clipping_plane_data() const;
    // The mouse button of a stroke is down.
    bool is_painting() const { return m_button_down != Button::None; }

    TriangleSelector::ClippingPlane get_clipping_plane_in_volume_coordinates(const Transform3d &trafo) const;

private:
    std::vector<std::vector<ProjectedMousePosition>> get_projected_mouse_positions(const Vec2d &mouse_position, double resolution, const std::vector<Transform3d> &trafo_matrices) const;

    std::vector<ProjectedHeightRange> get_projected_height_range(const Vec2d& mouse_position, double resolution, const std::vector<const ModelVolume*>& part_volumes, const std::vector<Transform3d>& trafo_matrices) const;

    bool is_mesh_point_clipped(const Vec3d& point, const Transform3d& trafo) const;
    void update_raycast_cache(const Vec2d& mouse_position,
                              const Camera& camera,
                              const std::vector<Transform3d>& trafo_matrices) const;

    static std::shared_ptr<GLModel> s_sphere;

    bool m_internal_stack_active = false;
    bool m_schedule_update = false;
    Vec2d m_last_mouse_click = Vec2d::Zero();

    Button m_button_down = Button::None;

    // Edge: the spread being held (one press, one undo step).
    struct SpreadPress;
    std::unique_ptr<SpreadPress> m_spread;
    std::unique_ptr<wxTimer>     m_spread_timer;
    bool spread_press(Button button, EnforcerBlockerType new_state, bool erase, const Vec2d &mouse_position);
    void spread_tick();
    void spread_stop_timer();
    EState m_old_state = Off; // to be able to see that the gizmo has just been closed (see on_set_state)

    // Following cache holds result of a raycast query. The queries are asked
    // during rendering the sphere cursor and painting, this saves repeated
    // raycasts when the mouse position is the same as before.
    struct RaycastResult {
        Vec2d mouse_position;
        int mesh_id;
        Vec3f hit;
        size_t facet;
    };
    mutable RaycastResult m_rr = {Vec2d::Zero(), -1, Vec3f::Zero(), 0};

    // BBS
    struct CutContours
    {
        TriangleMesh mesh;
        GLModel contours;
        double cut_z{ 0.0 };
        Vec3d position{ Vec3d::Zero() };
        Vec3d shift{ Vec3d::Zero() };
        ObjectID object_id;
        int instance_idx{ -1 };
    };
    mutable std::vector<CutContours> m_cut_contours;
    mutable int                      m_volumes_index = 0;
    mutable float       m_cursor_z{0};
    mutable double      m_height_start_z_in_imgui{0};
    mutable bool        m_is_set_height_start_z_by_imgui{false};
    mutable Vec2i32       m_height_start_pos{0, 0};
    mutable bool        m_is_cursor_in_imgui{false};
    BoundingBoxf3 bounding_box() const;
    void update_contours(int i, const TriangleMesh& vol_mesh, float cursor_z, float max_z, float min_z) const;

protected:
    void on_set_state() override;
    virtual void on_opening() = 0;
    virtual void on_shutdown() = 0;
    virtual PainterGizmoType get_painter_type() const = 0;

    bool on_is_activable() const override;
    bool on_is_selectable() const override;
    void on_load(cereal::BinaryInputArchive& ar) override;
    void on_save(cereal::BinaryOutputArchive& ar) const override {}
    CommonGizmosDataID on_get_requirements() const override;
    bool wants_enter_leave_snapshots() const override { return true; }

    virtual wxString handle_snapshot_action_name(bool shift_down, Button button_down) const = 0;

    // Edge (Airbrush P2). While airbrush_owns_mouse(), gizmo_event() hands presses, drags, releases,
    // moves and Ctrl+wheel to on_airbrush_event() instead of painting; the colour gizmo implements them.
    virtual bool  airbrush_owns_mouse() const { return false; }
    virtual bool  on_airbrush_event(SLAGizmoEventType /*action*/, const Vec2d & /*mouse_position*/, bool /*shift_down*/, bool /*control_down*/) { return false; }
    // The airbrush cursor ball, world mm.
    virtual float airbrush_cursor_radius() const { return -1.f; }
    // Edge (Airbrush P3): Esc while a spray or a fill waits for its bake cancels it. True when
    // something was cancelled (the gizmo then stays open).
    virtual bool  on_airbrush_escape() { return false; }
    // Edge (Airbrush P3): the cursor of the Gradient / Pattern modes; false draws the spray ball.
    virtual bool  render_airbrush_cursor(const std::vector<Transform3d> & /*trafos*/) { return false; }

    friend class ::Slic3r::GUI::GLGizmoMmuSegmentation;
};


} // namespace Slic3r::GUI

#endif // slic3r_GLGizmoPainterBase_hpp_
