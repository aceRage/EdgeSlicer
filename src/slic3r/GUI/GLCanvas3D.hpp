#ifndef slic3r_GLCanvas3D_hpp_
#define slic3r_GLCanvas3D_hpp_

#include <stddef.h>
#include <memory>
#include <chrono>
#include <cstdint>
#include <array>
#include <functional>
#include <map>
#include <optional>
#include <set>

#include "AgentPointer.hpp"
#include "GLToolbar.hpp"
#include "Event.hpp"
#include "Selection.hpp"
#include "ThumbnailView.hpp"     // ThumbnailView enum (kept lightweight, separate from this header)
#include "Gizmos/GLGizmosManager.hpp"
#include "GUI_ObjectLayers.hpp"
#include "GLSelectionRectangle.hpp"
#include "MeshUtils.hpp"
#include "libslic3r/Arrange.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/ConnectedBodies.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "GLModel.hpp"
#include "GCodeViewer.hpp"
#include "Camera.hpp"
#include "SceneRaycaster.hpp"
#include "IMToolbar.hpp"
#include "SettingsPageTabs.hpp"
#include "slic3r/GUI/3DBed.hpp"
#include "libslic3r/Slicing.hpp"
#include "libslic3r/RealisticRenderSettings.hpp"
#include "libslic3r/SidebarSections.hpp"

#include <float.h>

#include <wx/timer.h>

class wxSizeEvent;
class wxIdleEvent;
class wxKeyEvent;
class wxMouseEvent;
class wxTimerEvent;
class wxPaintEvent;
class wxGLCanvas;
class wxGLContext;

// Support for Retina OpenGL on Mac OS.
// wxGTK3 seems to simulate OSX behavior in regard to HiDPI scaling support, enable it as well.
#define ENABLE_RETINA_GL (__APPLE__ || __WXGTK3__)

namespace Slic3r {

class BackgroundSlicingProcess;
class BuildVolume;
struct ThumbnailData;
struct ThumbnailsParams;
class ModelObject;
class ModelInstance;
class PrintObject;
class Print;
class SLAPrint;
class PresetBundle;
namespace CustomGCode { struct Item; }

namespace GUI {

class Bed3D;
class PartPlateList;
class FrameProfiler;
class SurfaceCollisionView;

class ShowcaseRenderer;

#if ENABLE_RETINA_GL
class RetinaHelper;
#endif

class Size
{
    int m_width{ 0 };
    int m_height{ 0 };
    float m_scale_factor{ 1.0f };

public:
    Size() = default;
    Size(int width, int height, float scale_factor = 1.0f) : m_width(width), m_height(height), m_scale_factor(scale_factor) {}

    int get_width() const { return m_width; }
    void set_width(int width) { m_width = width; }

    int get_height() const { return m_height; }
    void set_height(int height) { m_height = height; }

    float get_scale_factor() const { return m_scale_factor; }
    void set_scale_factor(float factor) { m_scale_factor = factor; }
};

class RenderTimerEvent : public wxEvent
{
public:
    RenderTimerEvent(wxEventType type, wxTimer& timer)
        : wxEvent(timer.GetId(), type),
        m_timer(&timer)
    {
        SetEventObject(timer.GetOwner());
    }
    int GetInterval() const { return m_timer->GetInterval(); }
    wxTimer& GetTimer() const { return *m_timer; }

    virtual wxEvent* Clone() const { return new RenderTimerEvent(*this); }
    virtual wxEventCategory GetEventCategory() const  { return wxEVT_CATEGORY_TIMER; }
private:
    wxTimer* m_timer;
};

class  ToolbarHighlighterTimerEvent : public wxEvent
{
public:
    ToolbarHighlighterTimerEvent(wxEventType type, wxTimer& timer)
        : wxEvent(timer.GetId(), type),
        m_timer(&timer)
    {
        SetEventObject(timer.GetOwner());
    }
    int GetInterval() const { return m_timer->GetInterval(); }
    wxTimer& GetTimer() const { return *m_timer; }

    virtual wxEvent* Clone() const { return new ToolbarHighlighterTimerEvent(*this); }
    virtual wxEventCategory GetEventCategory() const { return wxEVT_CATEGORY_TIMER; }
private:
    wxTimer* m_timer;
};


class  GizmoHighlighterTimerEvent : public wxEvent
{
public:
    GizmoHighlighterTimerEvent(wxEventType type, wxTimer& timer)
        : wxEvent(timer.GetId(), type),
        m_timer(&timer)
    {
        SetEventObject(timer.GetOwner());
    }
    int GetInterval() const { return m_timer->GetInterval(); }
    wxTimer& GetTimer() const { return *m_timer; }

    virtual wxEvent* Clone() const { return new GizmoHighlighterTimerEvent(*this); }
    virtual wxEventCategory GetEventCategory() const { return wxEVT_CATEGORY_TIMER; }
private:
    wxTimer* m_timer;
};


wxDECLARE_EVENT(EVT_GLCANVAS_OBJECT_SELECT, SimpleEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_PLATE_NAME_CHANGE, SimpleEvent);
//BBS: declare EVT_GLCANVAS_PLATE_SELECT
wxDECLARE_EVENT(EVT_GLCANVAS_PLATE_SELECT, SimpleEvent);

using Vec2dEvent = Event<Vec2d>;
// _bool_ value is used as a indicator of selection in the 3DScene
using RBtnEvent = Event<std::pair<Vec2d, bool>>;
using RBtnPlateEvent = Event<std::pair<Vec2d, int>>;
template <size_t N> using Vec2dsEvent = ArrayEvent<Vec2d, N>;

using Vec3dEvent = Event<Vec3d>;
template <size_t N> using Vec3dsEvent = ArrayEvent<Vec3d, N>;

using HeightProfileSmoothEvent = Event<HeightProfileSmoothingParams>;

wxDECLARE_EVENT(EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS, SimpleEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_RIGHT_CLICK, RBtnEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_PLATE_RIGHT_CLICK, RBtnPlateEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_REMOVE_OBJECT, SimpleEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_ARRANGE, SimpleEvent);
//BBS: add arrange and orient event
wxDECLARE_EVENT(EVT_GLCANVAS_ARRANGE_PARTPLATE, SimpleEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_ORIENT, SimpleEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_ORIENT_PARTPLATE, SimpleEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_SELECT_CURR_PLATE_ALL, SimpleEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_SELECT_ALL, SimpleEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_QUESTION_MARK, SimpleEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_INCREASE_INSTANCES, Event<int>); // data: +1 => increase, -1 => decrease
wxDECLARE_EVENT(EVT_GLCANVAS_INSTANCE_MOVED, SimpleEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_FORCE_UPDATE, SimpleEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_INSTANCE_ROTATED, SimpleEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_INSTANCE_SCALED, SimpleEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_ENABLE_ACTION_BUTTONS, Event<bool>);
wxDECLARE_EVENT(EVT_GLCANVAS_UPDATE_GEOMETRY, Vec3dsEvent<2>);
wxDECLARE_EVENT(EVT_GLCANVAS_MOUSE_DRAGGING_STARTED, SimpleEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_MOUSE_DRAGGING_FINISHED, SimpleEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_UPDATE_BED_SHAPE, SimpleEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_TAB, SimpleEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_RESETGIZMOS, SimpleEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_MOVE_SLIDERS, wxKeyEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_EDIT_COLOR_CHANGE, wxKeyEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_JUMP_TO, wxKeyEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_UNDO, SimpleEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_REDO, SimpleEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_SWITCH_TO_OBJECT, SimpleEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_SWITCH_TO_GLOBAL, SimpleEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_COLLAPSE_SIDEBAR, SimpleEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_RELOAD_FROM_DISK, SimpleEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_RENDER_TIMER, wxTimerEvent/*RenderTimerEvent*/);
wxDECLARE_EVENT(EVT_GLCANVAS_TOOLBAR_HIGHLIGHTER_TIMER, wxTimerEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_GIZMO_HIGHLIGHTER_TIMER, wxTimerEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_UPDATE, SimpleEvent);
wxDECLARE_EVENT(EVT_CUSTOMEVT_TICKSCHANGED, wxCommandEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_RESET_LAYER_HEIGHT_PROFILE, SimpleEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_ADAPTIVE_LAYER_HEIGHT_PROFILE, Event<float>);
wxDECLARE_EVENT(EVT_GLCANVAS_SMOOTH_LAYER_HEIGHT_PROFILE, HeightProfileSmoothEvent);

class GLCanvas3D
{
    static const double DefaultCameraZoomToBoxMarginFactor;
    static const double DefaultCameraZoomToBedMarginFactor;
    static const double DefaultCameraZoomToPlateMarginFactor;

    static void update_render_colors();
    static void load_render_colors();

    class LayersEditing
    {
    public:
        enum EState : unsigned char
        {
            Unknown,
            Editing,
            Completed,
            Num_States
        };

        static const float THICKNESS_BAR_WIDTH;

        // Orca: Shrinkage compensation
        void set_shrinkage_compensation(const Vec3d &shrinkage_compensation) { m_shrinkage_compensation = shrinkage_compensation; };

    private:
        bool                        m_enabled{ false };
        unsigned int                m_z_texture_id{ 0 };
        // Not owned by LayersEditing.
        const DynamicPrintConfig* m_config{ nullptr };
        // ModelObject for the currently selected object (Model::objects[last_object_id]).
        const ModelObject* m_model_object{ nullptr };
        // Maximum z of the currently selected object (Model::objects[last_object_id]).
        float                       m_object_max_z{ 0.0f };
        // Owned by LayersEditing.
        SlicingParameters* m_slicing_parameters{ nullptr };
        std::vector<double>         m_layer_height_profile;

        // Orca: Shrinkage compensation to apply when we need to use object_max_z with Z compensation.
        Vec3d                       m_shrinkage_compensation{ Vec3d::Ones() };

        mutable float               m_adaptive_quality{ 0.5f };
        mutable HeightProfileSmoothingParams m_smooth_params;

        static float                s_overlay_window_width;

        struct LayersTexture
        {
            // Texture data
            std::vector<char>   data;
            // Width of the texture, top level.
            size_t              width{ 0 };
            // Height of the texture, top level.
            size_t              height{ 0 };
            // For how many levels of detail is the data allocated?
            size_t              levels{ 0 };
            // Number of texture cells allocated for the height texture.
            size_t              cells{ 0 };
            // Does it need to be refreshed?
            bool                valid{ false };
        };
        LayersTexture   m_layers_texture;

    public:
        EState state{ Unknown };
        float band_width{ 2.0f };
        float strength{ 0.005f };
        int last_object_id{ -1 };
        float last_z{ 0.0f };
        LayerHeightEditActionType last_action{ LAYER_HEIGHT_EDIT_ACTION_INCREASE };
        struct Profile
        {
            GLModel baseline;
            GLModel profile;
            GLModel background;
            float old_canvas_width{ 0.0f };
            std::vector<double> old_layer_height_profile;
        };
        Profile m_profile;

        LayersEditing() = default;
        ~LayersEditing();

        void init();

        void set_config(const DynamicPrintConfig* config);
        void select_object(const Model& model, int object_id);

        bool is_allowed() const;

        bool is_enabled() const;
        void set_enabled(bool enabled);

        void show_tooltip_information(const GLCanvas3D& canvas, std::map<wxString, wxString> captions_texts, float x, float y);
        void render_variable_layer_height_dialog(const GLCanvas3D& canvas);
        void render_overlay(const GLCanvas3D& canvas);
        void render_volumes(const GLCanvas3D& canvas, const GLVolumeCollection& volumes);

        void adjust_layer_height_profile();
        void accept_changes(GLCanvas3D& canvas);
        void reset_layer_height_profile(GLCanvas3D& canvas);
        void adaptive_layer_height_profile(GLCanvas3D& canvas, float quality_factor);
        void smooth_layer_height_profile(GLCanvas3D& canvas, const HeightProfileSmoothingParams& smoothing_params);

        static float get_cursor_z_relative(const GLCanvas3D& canvas);
        static bool bar_rect_contains(const GLCanvas3D& canvas, float x, float y);
        static Rect get_bar_rect_screen(const GLCanvas3D& canvas);
        static float get_overlay_window_width() { return LayersEditing::s_overlay_window_width; }

        float object_max_z() const { return m_object_max_z; }

        std::string get_tooltip(const GLCanvas3D& canvas) const;

    private:
        bool is_initialized() const;
        void generate_layer_height_texture();
        void render_active_object_annotations(const GLCanvas3D& canvas);
        void render_profile(const GLCanvas3D& canvas);
        void update_slicing_parameters();

        static float thickness_bar_width(const GLCanvas3D& canvas);
    };

    struct Mouse
    {
        struct Drag
        {
            static const Point Invalid_2D_Point;
            static const Vec3d Invalid_3D_Point;
            static const int MoveThresholdPx;

            Point start_position_2D;
            Vec3d start_position_3D;
            int move_volume_idx;
            bool move_requires_threshold;
            Point move_start_threshold_position_2D;

        public:
            Drag();
        };

        bool dragging;
        Vec2d position;
        Drag drag;
        bool ignore_left_up;
        bool ignore_right_up;
        // ORCA a button was pressed on toolbar empty areas, swallow events until it is released
        bool down_on_toolbar{ false };

        Mouse();

        void set_start_position_2D_as_invalid() { drag.start_position_2D = Drag::Invalid_2D_Point; }
        void set_start_position_3D_as_invalid() { drag.start_position_3D = Drag::Invalid_3D_Point; }
        void set_move_start_threshold_position_2D_as_invalid() { drag.move_start_threshold_position_2D = Drag::Invalid_2D_Point; }

        bool is_start_position_2D_defined() const { return (drag.start_position_2D != Drag::Invalid_2D_Point); }
        bool is_start_position_3D_defined() const { return (drag.start_position_3D != Drag::Invalid_3D_Point); }
        bool is_move_start_threshold_position_2D_defined() const { return (drag.move_start_threshold_position_2D != Drag::Invalid_2D_Point); }
        bool is_move_threshold_met(const Point& mouse_pos) const {
            return (std::abs(mouse_pos(0) - drag.move_start_threshold_position_2D(0)) > Drag::MoveThresholdPx)
                || (std::abs(mouse_pos(1) - drag.move_start_threshold_position_2D(1)) > Drag::MoveThresholdPx);
        }
    };

    struct SlaCap
    {
        struct Triangles
        {
            GLModel object;
            GLModel supports;
        };
        typedef std::map<unsigned int, Triangles> ObjectIdToModelsMap;
        double z;
        ObjectIdToModelsMap triangles;

        SlaCap() { reset(); }
        void reset() { z = DBL_MAX; triangles.clear(); }
        bool matches(double z) const { return this->z == z; }
    };

    enum class EWarning {
        ObjectOutside,
        ToolpathOutside,
        SlaSupportsOutside,
        SomethingNotShown,
        ObjectClashed,
        GCodeConflict,
        ToolHeightOutside,
        SpiralLiftNearBoundary  // Snapmaker: 螺旋抬升靠近边界警告
    };

    class RenderStats
    {
    private:
        std::chrono::time_point<std::chrono::high_resolution_clock> m_measuring_start;
        int m_fps_out = -1;
        int m_fps_running = 0;
    public:
        void increment_fps_counter() { ++m_fps_running; }
        int get_fps() { return m_fps_out; }
        int get_fps_and_reset_if_needed() {
            auto cur_time = std::chrono::high_resolution_clock::now();
            int elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(cur_time-m_measuring_start).count();
            if (elapsed_ms > 1000  || m_fps_out == -1) {
                m_measuring_start = cur_time;
                m_fps_out = int (1000. * m_fps_running / elapsed_ms);
                m_fps_running = 0;
            }
            return m_fps_out;
        }

    };

    class Labels
    {
        bool m_enabled{ false };
        bool m_shown{ false };
        GLCanvas3D& m_canvas;

    public:
        explicit Labels(GLCanvas3D& canvas) : m_canvas(canvas) {}
        void enable(bool enable) { m_enabled = enable; }
        void show(bool show) { m_shown = m_enabled ? show : false; }
        bool is_shown() const { return m_shown; }
        void render(const std::vector<const ModelInstance*>& sorted_instances) const;
    };

    // Orca #16291: center of mass markers in Prepare and Preview.
    class CenterOfMass
    {
        using Sum = GCodeProcessorResult::ObjectMass::Sum;
        enum MarkerKind : size_t { mkPlate, mkObject, mkSupport, mkBody, mkCount };
        // A marker's mass and the box of what it stands for.
        struct Marker
        {
            Sum           sum;
            BoundingBoxf3 box;
            // Of an object, whether it is an assembly.
            bool assembly{ false };

            Vec3d center() const { return sum.moment / sum.mass; }
        };
        // The plates', each object instance's, its supports' and each body of an assembly's.
        using Markers = std::array<std::vector<Marker>, mkCount>;

        // The marker's two colors of alternating octants.
        std::array<GLModel, 2> m_octants;
        // Mass properties at unit density of each ModelVolume's mesh, by ModelVolume id, which a new mesh changes.
        std::map<size_t, MassProperties> m_meshes;
        // The connected bodies of each assembly in its own coordinates, by ModelObject id, with the volumes they were sliced from.
        struct Bodies
        {
            struct Volume
            {
                size_t      id;
                bool        negative;
                double      density;
                Transform3d trafo;

                bool operator==(const Volume& other) const
                {
                    return id == other.id && negative == other.negative && density == other.density && trafo.matrix() == other.trafo.matrix();
                }
            };
            std::vector<Volume>    volumes;
            size_t                 slabs{ 0 };
            std::vector<SolidBody> bodies;
        };
        std::map<size_t, Bodies> m_bodies;
        // The markers drawn last: of the finished print and, in Preview, of what is printed up to the top layer shown.
        std::array<Markers, 2> m_drawn;
        size_t                 m_top_layer{ 0 };
        // The marker whose details are shown, with the number of its kind then.
        struct Pick
        {
            size_t set;
            size_t kind;
            size_t index;
            size_t count;
        };
        std::optional<Pick> m_picked;

        Markers model_markers(const GLCanvas3D& canvas);

    public:
        void render(GLCanvas3D& canvas);
        // Shows the details of the marker under the mouse, else hides them; whether it hit one.
        bool on_left_down(GLCanvas3D& canvas, const Vec2d& mouse);
        void render_details(GLCanvas3D& canvas);
    };

    class Tooltip
    {
        std::string m_text;
        std::chrono::steady_clock::time_point m_start_time;
        // Indicator that the mouse is inside an ImGUI dialog, therefore the tooltip should be suppressed.
        bool m_in_imgui = false;

    public:
        bool is_empty() const { return m_text.empty(); }
        void set_text(const std::string& text);
        void render(const Vec2d& mouse_position, GLCanvas3D& canvas);
        // Indicates that the mouse is inside an ImGUI dialog, therefore the tooltip should be suppressed.
        void set_in_imgui(bool b) { m_in_imgui = b; }
        bool is_in_imgui() const { return m_in_imgui; }
    };

    class Slope
    {
        bool m_enabled{ false };
        GLVolumeCollection& m_volumes;
    public:
        Slope(GLVolumeCollection& volumes) : m_volumes(volumes) {}

        void enable(bool enable) { m_enabled = enable; }
        bool is_enabled() const { return m_enabled; }
        void use(bool use) { m_volumes.set_slope_active(m_enabled ? use : false); }
        bool is_used() const { return m_volumes.is_slope_active(); }
        void globalUse(bool use) { m_volumes.set_slope_GlobalActive(m_enabled ? use : false); }
        bool is_GlobalUsed() const { return m_volumes.is_slope_GlobalActive(); }
        void set_normal_angle(float angle_in_deg) const {
            m_volumes.set_slope_normal_z(-::cos(Geometry::deg2rad(90.0f - angle_in_deg)));
        }
    };

    class RenderTimer : public wxTimer {
    private:
        virtual void Notify() override;
    };

    class ToolbarHighlighterTimer : public wxTimer {
    private:
        virtual void Notify() override;
    };

    class GizmoHighlighterTimer : public wxTimer {
    private:
        virtual void Notify() override;
    };

public:
    enum ECursorType : unsigned char
    {
        Standard,
        Cross
    };

    struct ArrangeSettings
    {
        float distance           = 0.f;
//        float distance_sla       = 6.;
        float accuracy           = 0.65f; // Unused currently
        bool  enable_rotation    = false;
        bool  allow_multi_materials_on_same_plate = true;
        bool  avoid_extrusion_cali_region = true;
        // EdgeSlicer: keep objects out of the strips only one nozzle reaches (H2D / H2C / X2D).
        bool  avoid_nozzle_reach_zones = false;
        //BBS: add more arrangeSettings
        // "Align to Y axis" is not here: it depends on the printer, see GLCanvas3D::align_to_y_axis().
        bool is_seq_print        = false;
    };

    struct OrientSettings
    {
        float overhang_angle = 60.f;
        bool  enable_rotation = false;
        bool  min_area = true;
    };

    //BBS: add canvas type for assemble view usage
    enum ECanvasType
    {
        CanvasView3D = 0,
        CanvasPreview = 1,
        CanvasAssembleView = 2,
        // The Showcase tab: drawn by ShowcaseRenderer, never edited (no picking, gizmos or toolbars).
        CanvasShowcase = 3,
    };

    int GetHoverId();

private:
    /** @brief Rendering paths available for the selected-object highlight. */
    enum class ESelectionHighlightMode : unsigned char
    {
        Disabled,
        UnifiedFramebuffer,
        StencilFallback
    };

    /** @brief GPU resources shared by the selection Mask, Edge, Glow and Composite passes. */
    struct SelectionHighlightResources
    {
        unsigned int fullResolutionMaskFramebuffer{ 0 };
        unsigned int fullResolutionMaskTexture{ 0 };
        unsigned int maskFramebuffer{ 0 };
        unsigned int maskTexture{ 0 };
        unsigned int edgeBlurPingPongFramebuffer{ 0 };
        unsigned int edgeBlurPingPongTexture{ 0 };
        unsigned int edgeFramebuffer{ 0 };
        unsigned int edgeTexture{ 0 };
        unsigned int glowBlurPingPongFramebuffer{ 0 };
        unsigned int glowBlurPingPongTexture{ 0 };
        unsigned int glowFramebuffer{ 0 };
        unsigned int glowTexture{ 0 };
        unsigned int fullResolutionWidth{ 0 };
        unsigned int fullResolutionHeight{ 0 };
        unsigned int width{ 0 };
        unsigned int height{ 0 };
    };

    /**
     * @brief Look of the selected-object highlight, from Preferences
     *        ("selection_highlight_style" = glow | thin | none, unknown = glow, "selection_glow_strength" = 0..200 %).
     */
    struct SelectionHighlightStyle
    {
        bool thin{ false };
        bool none{ false };           // no outline and no halo, only the faint fill
        float glowIntensity{ 1.0f };  // additive Glow multiplier; 0 skips the Glow passes
        float pixelScale{ 1.0f };     // framebuffer pixels per logical pixel (DPI scaling)
    };

    /** @brief Data-driven symmetric samples for one Gaussian blur pass. */
    struct GaussianSampleKernel
    {
        float centerWeight{ 1.0f };
        std::array<float, 4> sampleOffsets{};
        std::array<float, 4> sampleWeights{};
        int symmetricSampleCount{ 0 };
    };

    bool m_is_dark = false;
    wxGLCanvas* m_canvas;
    wxGLContext* m_context;
    SceneRaycaster m_scene_raycaster;
    Bed3D &m_bed;
    std::map<std::string, wxString> m_assembly_view_desc;
#if ENABLE_RETINA_GL
    std::unique_ptr<RetinaHelper> m_retina_helper;
#endif
    unsigned int m_last_w, m_last_h;
    bool m_in_render;
    // Edge, MCP port: set for the one frame render_and_capture() draws.
    struct FrameCapture
    {
        std::vector<unsigned char>* rgb{ nullptr };
        int          width{ 0 };
        int          height{ 0 };
        bool         done{ false };
        std::string  error;
        unsigned int fbo{ 0 };
        unsigned int color{ 0 };
        unsigned int depth{ 0 };
        bool         multisample{ false };
    };
    FrameCapture* m_frame_capture{ nullptr };
    bool _begin_frame_capture();
    void _end_frame_capture();
    // EDGE (core profile): set once this canvas has rendered a frame with no GL error; see report_frame_gl_errors().
    bool m_gl_clean_frame_logged{ false };
    // How many canvases are inside render() right now - see is_frame_in_progress().
    static int s_frames_in_progress;
    wxTimer m_timer;
    wxTimer m_timer_set_color;
    LayersEditing m_layers_editing;
    Mouse m_mouse;
    GLGizmosManager m_gizmos;
    //BBS: GUI refactor: GLToolbar
    mutable GLToolbar m_main_toolbar;
    mutable GLToolbar m_separator_toolbar;
    mutable IMToolbar m_sel_plate_toolbar;
    mutable GLToolbar m_assemble_view_toolbar;
    mutable IMReturnToolbar m_return_toolbar;
    mutable float m_paint_toolbar_right{ 0.f }; // Edge: where the gizmos start beside it
    // Edge: the sidebar's settings pages as icons at the edge the sidebar is at.
    SettingsPageTabs m_page_tabs;
    float            m_toolbars_top{ 0.f };
    float            m_panels_below{ 0.f }; // what Preview's panels leave free at the lower edge, for columns at the bottom
    SidebarSections::PreviewPanels m_preview_panels; // the legend and the layers slider, in the view's client pixels
    float            m_plate_list_right{ 0.f };      // in the last frame; 0: not shown
    Vec4f            m_assemble_control{ Vec4f::Zero() }; // Edge: left, top, right, bottom of "Assemble Control" in the last frame

    //BBS: add canvas type for assemble view usage
    ECanvasType m_canvas_type;
    std::array<ClippingPlane, 2> m_clipping_planes;
    ClippingPlane m_camera_clipping_plane;
    bool m_use_clipping_planes;
    std::array<SlaCap, 2> m_sla_caps;
    std::string m_sidebar_field;
    // when true renders an extra frame by not resetting m_dirty to false
    // see request_extra_frame()
    bool m_extra_frame_requested;
    bool m_event_handlers_bound{ false };

    GLVolumeCollection m_volumes;
    // Per-object prime towers: where reload_scene() put each tower preview (plate coordinates, by volume id), so do_move()
    // tells a dragged tower from one that only stood still.
    std::map<int, Vec2d> m_object_tower_loaded_pos;
    GCodeViewer m_gcode_viewer;
    // used to show layers times on the layers slider (libvgcode stage 3, OrcaSlicer #10735)
    std::vector<float> m_gcode_layers_times_cache;

    RenderTimer m_render_timer;

    Selection m_selection;
    const DynamicPrintConfig* m_config;
    Model* m_model;
    BackgroundSlicingProcess *m_process;
    bool m_requires_check_outside_state{ false };

    std::array<unsigned int, 2> m_old_size{ 0, 0 };

    bool m_is_touchpad_navigation{ false };

    // Screen is only refreshed from the OnIdle handler if it is dirty.
    bool m_dirty;
    bool m_initialized;
    //BBS: add flag to controll rendering
    bool m_render_preview{ true };
    bool m_enable_render { true };
    bool m_apply_zoom_to_volumes_filter;
    bool m_picking_enabled;
    bool m_moving_enabled;
    bool m_dynamic_background_enabled;
    bool m_multisample_allowed;
    bool m_selectionFramebufferAvailable{ false };
    bool m_stencilFallbackAvailable{ false };
    bool m_moving;
    bool m_tab_down;
    bool m_camera_movement;
    //BBS: add toolpath outside
    bool m_toolpath_outside{ false };
    ECursorType m_cursor_type;
    GLSelectionRectangle m_rectangle_selection;
    bool m_navigator_dragging{ false };
    // Edge: the quick view options flyout is open.
    bool m_view_options_open{ false };

    //BBS:add plate related logic
    mutable std::vector<int> m_hover_volume_idxs;
    std::vector<int> m_hover_plate_idxs;
    // Ultra: this frame's "Hide other plates while moving" exemption set (render state only).
    std::set<int> m_plate_focus_visible_plates;
    //BBS if explosion_ratio is changed, need to update volume bounding box
    mutable float m_explosion_ratio = 1.0;
    mutable Vec3d m_rotation_center{ 0.0, 0.0, 0.0};
    //BBS store camera view
    Camera camera;

    // Following variable is obsolete and it should be safe to remove it.
    // I just don't want to do it now before a release (Lukas Matena 24.3.2019)
    bool m_render_sla_auxiliaries;

public:
    // Ultra: per-object view modes in the Prepare view (session-only, keyed by
    // ModelObject/ModelVolume id). Declared here, above the member that uses it.
    enum class ObjectViewMode : int { Normal = 0, Ghost = 1, Hidden = 2 };

private:
    // Ultra: per-object view modes (Normal entries are not stored)
    std::map<size_t, ObjectViewMode> m_object_view_modes;

    std::string m_color_by;

    bool m_reload_delayed;

    RenderStats m_render_stats;
    // Orca #13538: start of the last frame let through by the FPS cap.
    std::chrono::time_point<std::chrono::steady_clock> m_last_frame_start_time{ std::chrono::steady_clock::now() };
    // Orca #15884 Stage B: per-pass timings inside the existing Render statistics
    // window. Armed only while that window is visible (no Preferences toggle).
    std::unique_ptr<FrameProfiler> m_frame_profiler;
    bool                           m_frame_profiler_armed{false};

    int m_imgui_undo_redo_hovered_pos{ -1 };
    int m_mouse_wheel{ 0 };
    int m_selected_extruder;

    Labels m_labels;
    CenterOfMass m_center_of_mass;
    // Edge: Surface Collision view option; made on first use (destroyed with the canvas, which
    // joins its worker thread).
    std::unique_ptr<SurfaceCollisionView> m_surface_collision;
    Tooltip m_tooltip;
    bool m_tooltip_enabled{ true };
    Slope m_slope;

    SelectionHighlightResources m_selectionHighlightResources;
    // Refreshed from AppConfig at the start of every highlighted frame, so a Preferences change
    // applies on the next redraw without a restart.
    SelectionHighlightStyle m_selectionHighlightStyle;

    OrientSettings m_orient_settings_fff, m_orient_settings_sla;

    ArrangeSettings m_arrange_settings_fff, m_arrange_settings_sla,
        m_arrange_settings_fff_seq_print;

    PrinterTechnology current_printer_technology() const;

    bool        m_show_world_axes{false};
    Bed3D::Axes m_axes;
    //BBS:record key botton frequency
    int auto_orient_count = 0;
    int auto_arrange_count = 0;
    int split_to_objects_count = 0;
    int split_to_part_count = 0;
    int custom_height_count = 0;
    int assembly_view_count = 0;

public:
    OrientSettings& get_orient_settings()
    {
        PrinterTechnology ptech = this->current_printer_technology();

        auto* ptr = &this->m_orient_settings_fff;

        if (ptech == ptSLA) {
            ptr = &this->m_orient_settings_sla;
        }

        return *ptr;
    }

    void load_arrange_settings();
    ArrangeSettings& get_arrange_settings();
    // EdgeSlicer: "Align to Y axis" for the selected printer, printing by layer or by object: the
    // remembered choice, else the default. Read where it is used, so it always fits the printer.
    arrangement::AlignToY align_to_y_axis(bool by_object, bool auto_rotate) const;
    std::string           align_to_y_axis_key(bool by_object) const;

    class SequentialPrintClearance
    {
        //BBS: add the height logic
        GLModel m_height_limit;
        GLModel m_fill;
        GLModel m_perimeter;
        bool m_render_fill{ true };
        bool m_visible{ false };

        std::vector<Pointf3s> m_hull_2d_cache;

    public:
        //BBS: add the height logic
        void set_polygons(const Polygons& polygons, const std::vector<std::pair<Polygon, float>>& height_polygons);
        void set_render_fill(bool render_fill) { m_render_fill = render_fill; }
        void set_visible(bool visible) { m_visible = visible; }
        void render();

        friend class GLCanvas3D;
    };

    // Color Pattern overlay (see set_color_pattern_overlay)
    struct ColorPatternSlab { double lo{ 0. }; double hi{ 0. }; ColorRGBA color; };
    struct ColorPatternOverlay
    {
        int                          object_idx{ -1 };
        std::vector<ColorPatternSlab> slabs;
        GLModel                      box;   // unit cube, scaled and moved per slab
    };
    ColorPatternOverlay m_color_pattern_overlay;
    void _render_color_pattern_overlay();

    SequentialPrintClearance m_sequential_print_clearance;
    bool m_sequential_print_clearance_first_displacement{ true };

    struct ToolbarHighlighter
    {
        void set_timer_owner(wxEvtHandler* owner, int timerid = wxID_ANY);
        void init(GLToolbarItem* toolbar_item, GLCanvas3D* canvas);
        void blink();
        void invalidate();
        bool                    m_render_arrow{ false };
        GLToolbarItem*          m_toolbar_item{ nullptr };
    private:
        GLCanvas3D*             m_canvas{ nullptr };
        int				        m_blink_counter{ 0 };
        ToolbarHighlighterTimer m_timer;
    }
    m_toolbar_highlighter;

    struct GizmoHighlighter
    {
        void set_timer_owner(wxEvtHandler* owner, int timerid = wxID_ANY);
        void init(GLGizmosManager* manager, GLGizmosManager::EType gizmo, GLCanvas3D* canvas);
        void blink();
        void invalidate();
        bool                    m_render_arrow{ false };
        GLGizmosManager::EType  m_gizmo_type;
    private:
        GLGizmosManager*        m_gizmo_manager{ nullptr };
        GLCanvas3D*             m_canvas{ nullptr };
        int				        m_blink_counter{ 0 };
        GizmoHighlighterTimer   m_timer;

    }
    m_gizmo_highlighter;

#if ENABLE_SHOW_CAMERA_TARGET
    struct CameraTarget
    {
        std::array<GLModel, 3> axis;
        Vec3d target{ Vec3d::Zero() };
    };

    CameraTarget m_camera_target;
#endif // ENABLE_SHOW_CAMERA_TARGET
    GLModel m_background;
    // Orca #13538: FXAA copy of the back buffer.
    unsigned int m_fxaa_texture_id{ 0 };
    std::array<unsigned int, 2> m_fxaa_texture_size{ 0, 0 };
    // Orca #13704: realistic view (SSAO copies of the back buffer, the plate mask of the cast shadows).
    unsigned int m_ssao_color_texture_id{ 0 };
    unsigned int m_ssao_depth_texture_id{ 0 };
    std::array<unsigned int, 2> m_ssao_texture_size{ { 0, 0 } };
    GLModel m_plate_shadow_mask;
    std::string m_plate_shadow_mask_key;
    // Orca #14702: depth-based shadow map used to cast object shadows onto other objects and themselves.
    unsigned int m_shadow_map_fbo{ 0 };
    unsigned int m_shadow_map_texture_id{ 0 };
    unsigned int m_shadow_map_size{ 0 };
    Transform3d  m_shadow_light_vp{ Transform3d::Identity() };
    bool         m_shadow_map_valid{ false };
    // The realistic view's switches when they do not come from the preferences (the Showcase
    // canvas sets its own; Prepare and Preview never set it, so they read the app config).
    std::optional<RealisticRenderSettings> m_render_settings_override;
    // Showcase canvas: draws every frame of this canvas (owned by ShowcaseView).
    ShowcaseRenderer* m_showcase_renderer{ nullptr };
    friend class ShowcaseRenderer;
    bool m_agent_sending{ false }; // inside agent_send_mouse()
public:
    explicit GLCanvas3D(wxGLCanvas* canvas, Bed3D &bed);
    ~GLCanvas3D();

    bool is_initialized() const { return m_initialized; }

    void set_context(wxGLContext* context) { m_context = context; }
    // Realistic view switches for this canvas only, in place of the preferences (Showcase).
    void set_render_settings_override(const RealisticRenderSettings& settings) { m_render_settings_override = settings; }
    void clear_render_settings_override() { m_render_settings_override.reset(); }
    void set_showcase_renderer(ShowcaseRenderer* renderer) { m_showcase_renderer = renderer; }
    void set_type(ECanvasType type) { m_canvas_type = type; }
    ECanvasType get_canvas_type() { return m_canvas_type; }

    wxGLCanvas* get_wxglcanvas() { return m_canvas; }
	const wxGLCanvas* get_wxglcanvas() const { return m_canvas; }

    bool init();
    void post_event(wxEvent &&event);

    std::shared_ptr<SceneRaycasterItem> add_raycaster_for_picking(SceneRaycaster::EType type, int id, const MeshRaycaster& raycaster,
        const Transform3d& trafo = Transform3d::Identity(), bool use_back_faces = false) {
        return m_scene_raycaster.add_raycaster(type, id, raycaster, trafo, use_back_faces);
    }
    void remove_raycasters_for_picking(SceneRaycaster::EType type, int id) {
        m_scene_raycaster.remove_raycasters(type, id);
    }
    void remove_raycasters_for_picking(SceneRaycaster::EType type) {
        m_scene_raycaster.remove_raycasters(type);
    }

    std::vector<std::shared_ptr<SceneRaycasterItem>>* get_raycasters_for_picking(SceneRaycaster::EType type) {
        return m_scene_raycaster.get_raycasters(type);
    }

    void set_raycaster_gizmos_on_top(bool value) {
        m_scene_raycaster.set_gizmos_on_top(value);
    }

    float get_explosion_ratio() { return m_explosion_ratio; }
    void reset_explosion_ratio() { m_explosion_ratio = 1.0; }
    void on_change_color_mode(bool is_dark, bool reinit = true);
    const bool get_dark_mode_status() { return m_is_dark; }
    void set_as_dirty();

    // Color Pattern: translucent bands drawn over one object (object-local Z, 0 = the object's bottom).
    // Used by the Color Pattern dialog (live) and while the pattern's object-list row is selected.
    void set_color_pattern_overlay(int object_idx, std::vector<ColorPatternSlab> slabs);
    void clear_color_pattern_overlay();
    // True while any GLCanvas3D is inside render(). The other surfaces that share the app's one
    // GL context (the UV editor canvas) check this before making themselves current: a frame interrupted
    // by another surface finishes drawing into that surface and then presents a window the context no
    // longer belongs to, which on Mesa/X11 is a fatal X error (BadMatch) rather than a no-op.
    static bool is_frame_in_progress() { return s_frames_in_progress > 0; }
    void requires_check_outside_state() { m_requires_check_outside_state = true; }

    unsigned int get_volumes_count() const;
    const GLVolumeCollection& get_volumes() const { return m_volumes; }
    // Ultra (Sculpt): the sculpt gizmo patches a volume's vertex buffer in place
    // during a stroke instead of reloading the whole scene.
    GLVolumeCollection& get_volumes() { return m_volumes; }
    enum class ResetVolumesMode {
        Normal,
        CanvasDestruction
    };
    void reset_volumes(ResetVolumesMode mode = ResetVolumesMode::Normal);

    // Ultra: per-object view modes in the Prepare view (session-only; enum declared earlier in the class).
    void set_object_view_mode(size_t object_id, ObjectViewMode mode);
    ObjectViewMode get_object_view_mode(size_t object_id) const;
    bool has_object_view_modes() const { return !m_object_view_modes.empty(); }
    void clear_object_view_modes();
    void apply_object_view_modes();
    // Ultra: "Hide other plates while moving". Recomputed from scratch every frame in render():
    // it is pure render state, never stored on the model, never pushed onto the undo stack.
    // Returns true when the plate list should draw only the plate being worked on.
    bool apply_plate_focus_hide();
    void clear_plate_focus_hide();
    // Plates exempt from this frame's "Hide other plates while moving": the plate being worked
    // on plus any plate holding part of the selection. Empty when the feature is not active.
    const std::set<int>& get_plate_focus_visible_plates() const { return m_plate_focus_visible_plates; }
    ModelInstanceEPrintVolumeState check_volumes_outside_state() const;
    bool is_all_plates_selected() { return m_sel_plate_toolbar.m_all_plates_stats_item && m_sel_plate_toolbar.m_all_plates_stats_item->selected; }
    const float get_scale() const;

    //BBS
    GCodeViewer& get_gcode_viewer() { return m_gcode_viewer; }
    void init_gcode_viewer(ConfigOptionMode mode, Slic3r::PresetBundle* preset_bundle) { m_gcode_viewer.init(mode, preset_bundle); }
    void reset_gcode_toolpaths(); // makes a context current first: glDeleteBuffers inside
    const GCodeViewer::SequentialView& get_gcode_sequential_view() const { return m_gcode_viewer.get_sequential_view(); }
    void update_gcode_sequential_view_current(unsigned int first, unsigned int last) { m_gcode_viewer.update_sequential_view_current(first, last); }
    const libvgcode::Interval& get_gcode_view_full_range() const { return m_gcode_viewer.get_gcode_view_full_range(); }
    const libvgcode::Interval& get_gcode_view_enabled_range() const { return m_gcode_viewer.get_gcode_view_enabled_range(); }
    const libvgcode::Interval& get_gcode_view_visible_range() const { return m_gcode_viewer.get_gcode_view_visible_range(); }
    const libvgcode::PathVertex& get_gcode_vertex_at(size_t id) const { return m_gcode_viewer.get_gcode_vertex_at(id); }

    void toggle_selected_volume_visibility(bool selected_visible);
    // Re-apply GLVolume::is_active onto the Volume picking raycasters (they are registered once per
    // reload_scene() and go stale whenever is_active is flipped on its own).
    void sync_volume_raycasters_state();
    void toggle_sla_auxiliaries_visibility(bool visible, const ModelObject* mo = nullptr, int instance_idx = -1);
    void toggle_model_objects_visibility(bool visible, const ModelObject* mo = nullptr, int instance_idx = -1, const ModelVolume* mv = nullptr);
    void update_instance_printable_state_for_object(size_t obj_idx);
    void update_instance_printable_state_for_objects(const std::vector<size_t>& object_idxs);

    void set_config(const DynamicPrintConfig* config);
    void set_process(BackgroundSlicingProcess* process);
    void set_model(Model* model);
    const Model* get_model() const { return m_model; }

    const Selection& get_selection() const { return m_selection; }
    Selection& get_selection() { return m_selection; }

    const GLGizmosManager& get_gizmos_manager() const { return m_gizmos; }
    GLGizmosManager& get_gizmos_manager() { return m_gizmos; }

    void bed_shape_changed();

    //BBS: add part plate related logic
    void plates_count_changed();

    //BBS get camera
    Camera& get_camera();

    void set_clipping_plane(unsigned int id, const ClippingPlane& plane)
    {
        if (id < 2)
        {
            m_clipping_planes[id] = plane;
            m_sla_caps[id].reset();
        }
    }
    void reset_clipping_planes_cache() { m_sla_caps[0].triangles.clear(); m_sla_caps[1].triangles.clear(); }
    void set_use_clipping_planes(bool use) { m_use_clipping_planes = use; }

    bool                                get_use_clipping_planes() const { return m_use_clipping_planes; }
    const std::array<ClippingPlane, 2> &get_clipping_planes() const { return m_clipping_planes; };

    void set_use_color_clip_plane(bool use) { m_volumes.set_use_color_clip_plane(use); }
    void set_color_clip_plane(const Vec3d& cp_normal, double offset) { m_volumes.set_color_clip_plane(cp_normal, offset); }
    void set_color_clip_plane_colors(const std::array<ColorRGBA, 2>& colors) { m_volumes.set_color_clip_plane_colors(colors); }
    void set_color_clip_plane_alphas(float side_1, float side_2) { m_volumes.set_color_clip_plane_alphas(side_1, side_2); }
    void set_curved_color_clip(unsigned int tex, const Transform3d& world_to_plane, double half_size_u, double half_size_v, double range = 0.) { m_volumes.set_curved_color_clip(tex, world_to_plane, half_size_u, half_size_v, range); }
    void set_draw_color_clip(unsigned int tex, const Transform3d& world_to_plane, const Vec3d& origin, const Vec3d& size) { m_volumes.set_draw_color_clip(tex, world_to_plane, origin, size); }

    void set_show_world_axes(bool flag) { m_show_world_axes = flag; }
    void refresh_camera_scene_box();
    void set_color_by(const std::string& value);

    BoundingBoxf3 volumes_bounding_box(bool current_plate_only = false) const;
    BoundingBoxf3 scene_bounding_box() const;
    BoundingBoxf3 plate_scene_bounding_box(int plate_idx) const;

    bool is_layers_editing_enabled() const;
    bool is_layers_editing_allowed() const;

    void reset_layer_height_profile();
    void adaptive_layer_height_profile(float quality_factor);
    void smooth_layer_height_profile(const HeightProfileSmoothingParams& smoothing_params);

    bool is_reload_delayed() const;

    void enable_layers_editing(bool enable);
    void enable_legend_texture(bool enable);
    void enable_picking(bool enable);
    void enable_moving(bool enable);
    void enable_gizmos(bool enable);
    void enable_selection(bool enable);
    void enable_main_toolbar(bool enable);
    //BBS: GUI refactor: GLToolbar
    void _update_select_plate_toolbar_stats_item(bool force_selected = false);
    void reset_select_plate_toolbar_selection();
    void enable_select_plate_toolbar(bool enable);
    void enable_assemble_view_toolbar(bool enable);
    void enable_return_toolbar(bool enable);
    void enable_separator_toolbar(bool enable);
    void enable_dynamic_background(bool enable);
    void enable_labels(bool enable) { m_labels.enable(enable); }
    void enable_slope(bool enable) { m_slope.enable(enable); }
    void allow_multisample(bool allow);

    void zoom_to_bed();
    void zoom_to_volumes();
    void zoom_to_selection();
    void zoom_to_gcode();
    //BBS -1 for current plate
    void zoom_to_plate(int plate_idx = -1);
    void ZoomToFit();
    void select_view(const std::string& direction);
    //BBS: add part plate related logic
    void select_plate();
    //BBS: GUI refactor: GLToolbar&&gizmo
    int get_main_toolbar_offset() const;
    // ORCA the top toolbar row: main toolbar, separator, gizmo bar and assemble view toolbar (not the collapse toolbar)
    float get_top_toolbar_width() const;
    float get_top_toolbar_height() const;
    int get_main_toolbar_height() const { return m_main_toolbar.get_height(); } // Edge: from get_toolbars_top()
    int get_main_toolbar_width() const { return m_main_toolbar.get_width(); }
    float get_assemble_view_toolbar_width() const { return m_assemble_view_toolbar.get_width(); }
    float get_assemble_view_toolbar_height() const { return m_assemble_view_toolbar.get_height(); }
    float get_assembly_paint_toolbar_right() const { return m_paint_toolbar_right; }
    float get_separator_toolbar_width() const { return m_separator_toolbar.get_width(); }
    float get_separator_toolbar_height() const { return m_separator_toolbar.get_height(); }
    bool  is_collapse_toolbar_on_left() const;
    float get_collapse_toolbar_width() const;
    float get_collapse_toolbar_height() const;
    float get_toolbars_bottom() const { return m_toolbars_top + std::max(get_top_toolbar_height(), get_collapse_toolbar_height()); }
    // Edge: what the sidebar's columns over the view take of its width between two heights.
    float get_covered_left(float from = 0.f, float to = 1e6f) const;
    float get_covered_right(float from = 0.f, float to = 1e6f) const;
    // Edge: the right end of the width that is free for the view's own panels (between two heights): all of it, or beside the
    // sidebar's columns and the settings pages' icons (SettingsPageTabs) where those stick into the view.
    float get_free_right(float from = 0.f, float to = 1e6f) const { return float(get_canvas_size().get_width()) - m_page_tabs.inset(SettingsPageTabs::Side::Right) - get_covered_right(from, to); }
    const SettingsPageTabs& get_page_tabs() const { return m_page_tabs; }
    // Edge: the height where the toolbars at the top start: 0, or below the sidebar's columns over the view when those leave
    // too little of its width. As of the last frame.
    float get_toolbars_top() const { return m_toolbars_top; }
    // Edge: as get_free_right(), for what opens below the toolbars.
    float get_panels_right() const { return get_free_right(m_toolbars_top, get_panels_bottom()); }
    float get_panels_bottom() const { return float(get_canvas_size().get_height()) - m_panels_below; }
    float get_panels_left() const { return get_covered_left(m_toolbars_top); }

    void update_volumes_colors_by_extruder();

    bool is_dragging() const { return m_gizmos.is_dragging() || m_moving; }
    bool has_mouse_capture() const;

    void render(bool only_init = false);
    // Edge, MCP port (OrcaSlicer #17819, adapted): draws this canvas's frame as render() does - scene,
    // bed, gizmos, toolbars and ImGui panels, with the current camera - into a framebuffer object of the canvas's
    // size instead of the window, and gives its pixels as packed RGB, rows top to bottom. Nothing is presented:
    // the window keeps the frame it shows. Upstream reads the window's back buffer; a framebuffer object does not
    // depend on the window being composed on a screen, which a test copy's window on a private desktop is not.
    // Left out of the frame: the picking pass (hover highlights stay as the last frame had them). False with
    // `err` when the canvas is not shown, is mid-frame, is the Showcase view, or no frame was drawn.
    bool render_and_capture(std::vector<unsigned char>& rgb, int& width, int& height, std::string& err);
    // EDGE (core profile): reads the GL error flag after a frame or thumbnail pass and logs it with the canvas
    // and the open gizmo (OpenGLManager::report_gl_errors()).
    void report_frame_gl_errors(const char* pass);
    // EDGE (core profile): at a thumbnail's entry, logs as "before a thumbnail" what is already in the GL
    // error flag, so the framebuffer set-up report that follows only covers the set-up.
    // Static: the framebuffer thumbnail renderers are static (the CLI calls them without a canvas).
    static void report_thumbnail_entry_gl_errors(unsigned int w, unsigned int h, bool for_picking);
    bool is_rendering_enabled()
    {
        return m_enable_render;
    }
    void enable_render(bool enabled)
    {
        m_enable_render = enabled;
    }

    // printable_only == false -> render also non printable volumes as grayed
    // parts_only == false -> render also sla support and pad
    void render_thumbnail(ThumbnailData& thumbnail_data, unsigned int w, unsigned int h, const ThumbnailsParams& thumbnail_params,
                                 Camera::EType           camera_type,
                                 bool                    use_top_view = false,
                                 bool                    for_picking  = false,
                                 bool                    ban_light    = false);
    void render_thumbnail(ThumbnailData& thumbnail_data, unsigned int w, unsigned int h, const ThumbnailsParams& thumbnail_params,
                                 const GLVolumeCollection &volumes,
                                 Camera::EType             camera_type,
                                 bool                      use_top_view = false,
                                 bool                      for_picking  = false,
                                 bool                      ban_light    = false);
    void render_thumbnail(ThumbnailData& thumbnail_data, unsigned int w, unsigned int h, const ThumbnailsParams& thumbnail_params,
                                 const GLVolumeCollection &volumes,
                                 std::vector<ColorRGBA>&   extruder_colors,
                                 Camera::EType             camera_type,
                                 bool                      use_top_view = false,
                                 bool                      for_picking  = false,
                                 bool                      ban_light    = false);
    // New named-viewpoint overload (pure addition; existing overloads above are unchanged).
    // The 8th param is ThumbnailView (scoped enum) vs the bool use_top_view of the overloads
    // above — overload resolution picks this one only when a ThumbnailView is passed, so the
    // ~21 existing call sites that pass bool/omit are unaffected.
    // Note: this overload forces use_top_view=false internally, so ThumbnailView::Top routes
    // through the named-view algorithm in render_thumbnail_internal, NOT the legacy
    // use_top_view=true branch. See ThumbnailView.hpp for the framing implications.
    void render_thumbnail(ThumbnailData& thumbnail_data, unsigned int w, unsigned int h, const ThumbnailsParams& thumbnail_params,
                                 const GLVolumeCollection &volumes,
                                 std::vector<ColorRGBA>&   extruder_colors,
                                 Camera::EType             camera_type,
                                 ThumbnailView             view,
                                 bool                      for_picking  = false,
                                 bool                      ban_light    = false);
    // Snapmaker-Ultra phone preview: the loaded G-code toolpaths (current layer range) from a named
    // orthographic view ("front", "rear", "left", "right", "top", "bottom", "iso"), framed on `box`
    // (world mm) with a thin floor slab spanning `bed`, into an RGBA image (transparent background).
    // zoom multiplies the fitted pixels-per-mm and (cx, cy) is the fraction of the fitted image (x right,
    // y down) placed at the centre; effective_zoom receives the factor really used (the camera caps zoom).
    void render_gcode_preview_image(ThumbnailData& data, unsigned int w, unsigned int h, const std::string& view, const BoundingBoxf3& box, const BoundingBoxf3& bed,
                                    double zoom = 1.0, double cx = 0.5, double cy = 0.5, double* effective_zoom = nullptr);
    // EDGE (multi-colour P5): frame times of the loaded toolpaths in the Tool view with the Preview
    // "Show coextruded colours" toggle off and on, alternating `rounds` times, `frames` offscreen
    // frames of w x h each (the first 3 of a run are not counted). Reports through the log and returns
    // the text. Dev only: the hidden --showcase-render job runs it when EDGESLICER_PREVIEW_MC_BENCH is set.
    std::string bench_preview_multicolour(int frames, int rounds, unsigned int w, unsigned int h);

    static void render_thumbnail_internal(ThumbnailData& thumbnail_data, const ThumbnailsParams& thumbnail_params, PartPlateList& partplate_list, ModelObjectPtrs& model_objects,
        const GLVolumeCollection& volumes, std::vector<ColorRGBA>& extruder_colors,
        GLShaderProgram* shader, Camera::EType camera_type, bool use_top_view = false, bool for_picking = false, bool ban_light = false, ThumbnailView view = ThumbnailView::Iso);
    // render thumbnail using an off-screen framebuffer
    static void render_thumbnail_framebuffer(ThumbnailData& thumbnail_data, unsigned int w, unsigned int h, const ThumbnailsParams& thumbnail_params,
        PartPlateList& partplate_list, ModelObjectPtrs& model_objects, const GLVolumeCollection& volumes, std::vector<ColorRGBA>& extruder_colors,
        GLShaderProgram* shader, Camera::EType camera_type, bool use_top_view = false, bool for_picking = false, bool ban_light = false, ThumbnailView view = ThumbnailView::Iso);
    // render thumbnail using an off-screen framebuffer when GLAD_GL_EXT_framebuffer_object is supported
    static void render_thumbnail_framebuffer_ext(ThumbnailData& thumbnail_data, unsigned int w, unsigned int h, const ThumbnailsParams& thumbnail_params,
        PartPlateList& partplate_list, ModelObjectPtrs& model_objects, const GLVolumeCollection& volumes, std::vector<ColorRGBA>& extruder_colors,
        GLShaderProgram* shader, Camera::EType camera_type, bool use_top_view = false, bool for_picking = false, bool ban_light = false, ThumbnailView view = ThumbnailView::Iso);

    //BBS
    void select_curr_plate_all();
    void select_object_from_idx(std::vector<int>& object_idxs);
    void remove_curr_plate_all();
    void update_plate_thumbnails();

    void select_all();
    void deselect_all();
    void exit_gizmo();
    void set_selected_visible(bool visible);
    void delete_selected();
    void ensure_on_bed(unsigned int object_idx, bool allow_negative_z);

    bool is_gcode_legend_enabled() const { return m_gcode_viewer.is_legend_enabled(); }
    std::vector<double> get_gcode_layers_zs() const { return m_gcode_viewer.get_layers_zs(); }
    std::vector<float> get_gcode_layers_times() const { return m_gcode_viewer.get_layers_times(); }
    const std::vector<float>& get_gcode_layers_times_cache() const { return m_gcode_layers_times_cache; }
    void reset_gcode_layers_times_cache() { m_gcode_layers_times_cache.clear(); }
    std::vector<double> get_volumes_print_zs(bool active_only) const;
    void set_volumes_z_range(const std::array<double, 2>& range);
    size_t get_gcode_extruders_count() { return m_gcode_viewer.get_extruders_count(); }

    std::vector<int> load_object(const ModelObject& model_object, int obj_idx, std::vector<int> instance_idxs);
    std::vector<int> load_object(const Model& model, int obj_idx);

    void mirror_selection(Axis axis);

    void reload_scene(bool refresh_immediately, bool force_full_scene_refresh = false);
    //Orca: shell preview improvement
    void set_shell_transparence(float alpha = 0.2f);
    void load_shells(const Print& print, bool force_previewing = false);
    void reset_shells() { m_gcode_viewer.reset_shell(); }
    void set_shells_on_previewing(bool is_preview) { m_gcode_viewer.set_shells_on_preview(is_preview); }

    //BBS: add only gcode mode
    // EDGE (#642): skip_toolpaths = the memory guard's summary-only load (no toolpaths drawn)
    void load_gcode_preview(const GCodeProcessorResult& gcode_result, const std::vector<std::string>& str_tool_colors,
        const std::vector<std::string>& str_color_print_colors, bool only_gcode, bool skip_toolpaths = false);
    void set_gcode_view_type(libvgcode::EViewType type) { return m_gcode_viewer.set_view_type(type); }
    libvgcode::EViewType get_gcode_view_type() const { return m_gcode_viewer.get_view_type(); }
    void load_sla_preview();
    //void load_preview(const std::vector<std::string>& str_tool_colors, const std::vector<CustomGCode::Item>& color_print_values);
    void bind_event_handlers();
    void unbind_event_handlers();

    void on_size(wxSizeEvent& evt);
    void on_idle(wxIdleEvent& evt);
    void on_char(wxKeyEvent& evt);
    void on_key(wxKeyEvent& evt);
    void on_mouse_wheel(wxMouseEvent& evt);
    void on_timer(wxTimerEvent& evt);
    void on_render_timer(wxTimerEvent& evt);
    void on_set_color_timer(wxTimerEvent& evt);
    void on_mouse(wxMouseEvent& evt);
    void on_gesture(wxGestureEvent& evt);
    void on_paint(wxPaintEvent& evt);
    void on_set_focus(wxFocusEvent& evt);
    void force_set_focus();

    bool is_camera_rotate(const wxMouseEvent& evt, const bool buttonsSwapped) const;
    bool is_camera_pan(const wxMouseEvent& evt, const bool buttonsSwapped) const;

    Size get_canvas_size() const;
    Vec2d get_local_mouse_position() const;

    // Edge: agent test mode only, for the canvas commands (Mcp/Tools/CanvasTools.cpp); outside it nothing is sent and
    // the answer is false. A mouse or key event for this canvas with what `state` holds (AgentPointer.hpp).
    bool agent_send_mouse(wxEventType type, const AgentPointer::State& state);
    // `taken`: whether the view kept a pressed key to itself; the system sends the character of one it did not keep.
    bool agent_send_key(int key, bool down, const AgentPointer::State& state, bool* taken = nullptr);
    bool agent_send_char(int key, int unicode, const AgentPointer::State& state);
    // One notch of the wheel, away from the hand (+1) or towards it (-1).
    bool agent_send_wheel(int notch, const AgentPointer::State& state);
    // The view loses the keyboard focus, as when another window is clicked: a text field of a panel is left.
    bool agent_leave_focus();
    // What a press at this canvas pixel meets, without moving anything: an icon of a toolbar, else the handle, part or
    // plate the picking would hover (in a painting tool, the surface its brush would touch). ImGui windows are not asked.
    struct AgentProbe
    {
        std::string            toolbar;     // main, assemble, collapse, gizmos; empty: none
        std::string            button;      // its item's name; empty between two items
        int                    gizmo = -1;  // toolbar gizmos: the tool's GLGizmosManager::EType
        SceneRaycaster::EType  type = SceneRaycaster::EType::None;
        int                    id   = -1;   // Volume: index into get_volumes(); Gizmo: the handle; Bed: plate * GRABBER_COUNT + icon
        Vec3d                  position = Vec3d::Zero(), normal = Vec3d::Zero(); // world
    };
    AgentProbe agent_probe(const Vec2d& pos) const;

    // store opening position of menu
    std::optional<Vec2d> m_popup_menu_positon; // position of mouse right click
    void  set_popup_menu_position(const Vec2d &position) { m_popup_menu_positon = position; }
    const std::optional<Vec2d>& get_popup_menu_position() const { return m_popup_menu_positon; }
    void clear_popup_menu_position() { m_popup_menu_positon.reset(); }

    void set_tooltip(const std::string& tooltip);

    // the following methods add a snapshot to the undo/redo stack, unless the given string is empty
    // BBS: force_volume_move applies volume-level transforms even in Instance selection mode (used by part alignment)
    // fix_flying_instances = false skips the pass that drops an instance floating above the bed
    // back onto it (the alignment tools use that to let one object rest on top of another).
    void do_move(const std::string& snapshot_type, bool force_volume_move = false, bool fix_flying_instances = true);
    // Whether do_move() would leave the model as it is: whole objects moved only in Z (or not at all) that
    // Auto-Drop puts straight back. Ask before it, to skip the undo step.
    bool move_changes_nothing() const;
    void do_rotate(const std::string& snapshot_type);
    void do_scale(const std::string& snapshot_type);
    void do_center();
    void do_drop();
    void do_center_plate(const int plate_idx);
    void do_mirror(const std::string& snapshot_type);

    void update_gizmos_on_off_state();
    void reset_all_gizmos() { m_gizmos.reset_all_states(); }

    void handle_sidebar_focus_event(const std::string& opt_key, bool focus_on);
    void handle_layers_data_focus_event(const t_layer_height_range range, const EditorType type);

    void update_ui_from_settings();

    int get_move_volume_id() const { return m_mouse.drag.move_volume_idx; }
    int get_first_hover_volume_idx() const { return m_hover_volume_idxs.empty() ? -1 : m_hover_volume_idxs.front(); }
    void set_selected_extruder(int extruder) { m_selected_extruder = extruder;}

    class WipeTowerInfo {
    protected:
        Vec2d m_pos = {std::nan(""), std::nan("")};
        double m_rotation = 0.;
        BoundingBoxf m_bb;
        // BBS: add partplate logic
        int m_plate_idx = -1;
        friend class GLCanvas3D;

    public:
        inline operator bool() const {
            return !std::isnan(m_pos.x()) && !std::isnan(m_pos.y());
        }

        inline const Vec2d& pos() const { return m_pos; }
        inline double rotation() const { return m_rotation; }
        inline const Vec2d bb_size() const { return m_bb.size(); }

        void apply_wipe_tower() const;
    };

    // BBS: add partplate logic
    WipeTowerInfo get_wipe_tower_info(int plate_idx) const;

    // Returns the view ray line, in world coordinate, at the given mouse position.
    Linef3 mouse_ray(const Point& mouse_pos);

    void set_mouse_as_dragging() { m_mouse.dragging = true; }
    bool is_mouse_dragging() const { return m_mouse.dragging; }
    // True when the current left up event comes from an ImGui window and was not processed by it
    // (e.g. a drag that started on a gizmo floating window and was released over the 3D scene).
    // Such a release is the end of an ImGui interaction, not a click on the scene.
    bool is_mouse_left_up_ignored() const { return m_mouse.ignore_left_up; }

    double get_size_proportional_to_max_bed_size(double factor) const;

    // BBS: get empty cells to put new object
    // start_point={-1,-1} means sort from bed center, step is the unscaled x,y stride
    std::vector<Vec2f> get_empty_cells(const Vec2f start_point, const Vec2f step = {10, 10});
    // BBS: get the nearest empty cell
    // start_point={-1,-1} means sort from bed center
    Vec2f get_nearest_empty_cell(const Vec2f start_point, const Vec2f step = {10, 10});

    void set_cursor(ECursorType type);
    void msw_rescale();

    void request_extra_frame() { m_extra_frame_requested = true; }

    void schedule_extra_frame(int miliseconds);

    int get_main_toolbar_item_id(const std::string& name) const { return m_main_toolbar.get_item_id(name); }
    void force_main_toolbar_left_action(int item_id) { m_main_toolbar.force_left_action(item_id, *this); }
    void force_main_toolbar_right_action(int item_id) { m_main_toolbar.force_right_action(item_id, *this); }

    bool has_toolpaths_to_export() const;
    void export_toolpaths_to_obj(const char* filename) const;

    void mouse_up_cleanup();

    bool are_labels_shown() const { return m_labels.is_shown(); }
    void show_labels(bool show) { m_labels.show(show); }

    bool is_overhang_shown() const { return m_slope.is_GlobalUsed(); }
    void show_overhang(bool show) { m_slope.globalUse(show); }

    bool is_using_slope() const { return m_slope.is_used(); }
    void use_slope(bool use) { m_slope.use(use); }
    void set_slope_normal_angle(float angle_in_deg) { m_slope.set_normal_angle(angle_in_deg); }

    void highlight_toolbar_item(const std::string& item_name);
    void highlight_gizmo(const std::string& gizmo_name);

    // Timestamp for FPS calculation and notification fade-outs.
    static int64_t timestamp_now() {
#ifdef _WIN32
        // Cheaper on Windows, calls GetSystemTimeAsFileTime()
        return wxGetUTCTimeMillis().GetValue();
#else
        // calls clock()
        return wxGetLocalTimeMillis().GetValue();
#endif
    }

    void reset_sequential_print_clearance() {
        m_sequential_print_clearance.set_visible(false);
        m_sequential_print_clearance.set_render_fill(false);
        //BBS: add the height logic
        m_sequential_print_clearance.set_polygons(Polygons(), std::vector<std::pair<Polygon, float>>());
    }

    void set_sequential_print_clearance_visible(bool visible) {
        m_sequential_print_clearance.set_visible(visible);
    }

    void set_sequential_print_clearance_render_fill(bool render_fill) {
        m_sequential_print_clearance.set_render_fill(render_fill);
    }

    //BBS: add the height logic
    void set_sequential_print_clearance_polygons(const Polygons& polygons, const std::vector<std::pair<Polygon, float>>& height_polygons) {
        m_sequential_print_clearance.set_polygons(polygons, height_polygons);
    }

    bool can_sequential_clearance_show_in_gizmo();
    void update_sequential_clearance();
    // Orca: by-layer counterpart, for a prime tower compacted by "No sparse layers".
    void update_compacted_wipe_tower_clearance();

    const Print* fff_print() const;
    const SLAPrint* sla_print() const;

    void reset_old_size() { m_old_size = { 0, 0 }; }

    bool is_object_sinking(int object_idx) const;

    void apply_retina_scale(Vec2d &screen_coordinate) const;

    void _perform_layer_editing_action(wxMouseEvent* evt = nullptr);

    // Convert the screen space coordinate to an object space coordinate.
    // If the Z screen space coordinate is not provided, a depth buffer value is substituted.
    Vec3d _mouse_to_3d(const Point& mouse_pos, float* z = nullptr);

    bool make_current_for_postinit();
    // The ImGui font size and style scale this canvas uses (em unit, display scale). _resize() applies
    // it; post_init applies it before the first new_frame(), so the font atlas is built once at the
    // size the first render keeps, not at the default size and again at the first resize (startup
    // round 2: each build is 0.5-1.2 s).
    void apply_imgui_scaling();
    // Ultra: make a usable GL context current and finish the one-time GL init, with no
    // dependency on this canvas ever having been shown on screen. Prefers the visible
    // canvas's context (GTK hidden-canvas SetCurrent fails) and falls back to this.
    // render() does the same work but refuses to run when not on screen; an instance
    // that serves the phone is never shown, so every offscreen path calls this first.
    // False = OpenGL unusable (fail the request, do not draw).
    bool ensure_gl_ready();

private:
    bool _is_shown_on_screen() const;

    /** @brief Framebuffer pixels per logical pixel, used to keep highlight widths DPI independent. */
    float GetSelectionHighlightPixelScale() const;

    /** @brief Selection mask resolution relative to the framebuffer (0.5 at 100 % scaling). */
    float GetSelectionMaskScale() const;

    /** @brief Reads the highlight style and Glow strength preferences. */
    SelectionHighlightStyle ReadSelectionHighlightStyle() const;

    /** @brief Selects and prepares the selection highlight path for the current frame. */
    ESelectionHighlightMode ResolveSelectionHighlightMode();

    /**
     * @brief Creates or resizes the selection highlight framebuffer resources.
     * @param canvasSize Physical framebuffer dimensions in pixels.
     * @return true when the Mask, Edge and Glow framebuffers are ready.
     */
    bool EnsureSelectionHighlightResources(const Size& canvasSize);

    /** @brief Renders selected volumes at full resolution and downscales the selection Mask. */
    bool RenderSelectionHighlightMask();

    /**
     * @brief Builds a normalized Gaussian kernel expressed in source-texture texels.
     * @param blurRadius Blur radius in target-framebuffer pixels.
     * @param sourceExtent Source texture width or height along the blur direction.
     * @param targetExtent Target framebuffer width or height along the blur direction.
     * @param outputKernel Generated kernel used by RenderSelectionGaussianPass().
     * @return true when a valid normalized kernel was generated.
     */
    static bool BuildGaussianSampleKernel(float blurRadius, unsigned int sourceExtent,
                                          unsigned int targetExtent, GaussianSampleKernel& outputKernel);

    /**
     * @brief Renders one alpha-channel Gaussian blur pass using the currently bound Gaussian shader.
     * @param targetFramebuffer Framebuffer that receives the blurred texture.
     * @param sourceTexture Texture whose alpha channel is blurred.
     * @param renderSize Physical dimensions of the target framebuffer.
     * @param sampleStepUv Normalized UV distance of one source-texture texel along the blur direction.
     * @param kernel Normalized symmetric Gaussian samples generated for this pass.
     * @return true when the pass was rendered successfully.
     */
    bool RenderSelectionGaussianPass(unsigned int targetFramebuffer, unsigned int sourceTexture,
                                     const Size& renderSize, const Vec2f& sampleStepUv,
                                     const GaussianSampleKernel& kernel);

    /** @brief Generates the main selection edge and its outer Glow from the selection Mask. */
    bool RenderSelectionOutlineTextures();

    /** @brief Composites the linearly upsampled selection Fill and Outline over the main scene. */
    void CompositeSelectionHighlight();

    /** @brief Renders an occlusion-independent selection Outline through the default framebuffer stencil. */
    void RenderSelectionStencilFallback();

    /** @brief Releases all selection highlight framebuffer resources. */
    void ReleaseSelectionHighlightResources();

    void _switch_toolbars_icon_filename();
    bool _init_toolbars();
    bool _init_main_toolbar();
    bool _init_select_plate_toolbar();
    bool _update_imgui_select_plate_toolbar();
    bool _init_assemble_view_toolbar();
    bool _init_return_toolbar();
    bool _init_separator_toolbar();
    // BBS
    //bool _init_view_toolbar();
    bool _init_collapse_toolbar();

    bool _set_current();
    bool _set_shown_canvas_current();
    void _resize(unsigned int w, unsigned int h);

    //BBS: add part plate related logic
    BoundingBoxf3 _max_bounding_box(bool include_gizmos, bool include_bed_model, bool include_plates) const;

    void _zoom_to_box(const BoundingBoxf3& box, double margin_factor = DefaultCameraZoomToBoxMarginFactor);
    void _update_camera_zoom(double zoom);

    void _refresh_if_shown_on_screen();

    void _picking_pass();
    // While the Text or SVG tool edits a volume, its padded on-screen footprint hovers that volume
    // (gaps between the glyphs included), so a press there drags it instead of the object behind.
    void _apply_emboss_footprint_hover(bool gizmo_element_hovered);
    void _rectangular_selection_picking_pass();
    // Orca #13538: graphics preferences.
    bool _is_fxaa_enabled() const;
    int _get_effective_fps_cap() const;
    bool _is_fps_overlay_enabled() const;
    void _render_fps_overlay(int fps) const;
    void _render_fxaa_pass(unsigned int width, unsigned int height);
    // Orca #13704: realistic view.
    // The switches in force: the override when a caller set one, else the preferences.
    RealisticRenderSettings _render_settings() const;
    bool _is_realistic_view_enabled() const;
    bool _is_realistic_shadows_enabled() const;
    bool _is_ssao_enabled() const;
    // phong's key light: the built-in headlight, or the settings' world-fixed light in eye space.
    static void _set_key_light_uniforms(GLShaderProgram& shader, const RealisticRenderSettings& settings, const Transform3d& view_matrix);
    void _render_ssao_pass(unsigned int width, unsigned int height);
    // Orca #14702: build the light-space depth shadow map (consumed by gouraud/phong for object and self
    // shadows) and cast it onto the build plate. Realistic view only.
    void _render_shadows(const Transform3d& view_matrix, const Transform3d& projection_matrix);
    void _render_background();
    void _render_bed(const Transform3d& view_matrix, const Transform3d& projection_matrix, bool bottom, bool show_axes);
    //BBS: add part plate related logic
    void _render_platelist(const Transform3d& view_matrix, const Transform3d& projection_matrix, bool bottom, bool only_current, bool only_body = false, int hover_id = -1, bool render_cali = false, bool show_grid = true, const std::set<int>& visible_plates = std::set<int>());
    //BBS: add outline drawing logic
    void _render_objects(GLVolumeCollection::ERenderType type, bool with_outline = true);
    // Orca #15770: X-Ray view.
    bool _is_xray_view_active() const;
    void _render_xray_volumes();
    // Orca #16681: the painting gizmos clip the selected instance at the plate; see _render_below_plate_volumes().
    bool _is_below_plate_view_active() const;
    void _render_below_plate_volumes();
    //BBS: GUI refactor: add canvas size as parameters
    void _render_gcode(int canvas_width, int canvas_height);
    //BBS: render a plane for assemble
    void _render_plane() const;
    void _render_selection();
    void _render_sequential_clearance();
    void _render_surface_collision();
#if ENABLE_RENDER_SELECTION_CENTER
    void _render_selection_center();
#endif // ENABLE_RENDER_SELECTION_CENTER
    // Edge: the view cube's corner at the lower left, between the sidebar's columns at the bottom or above them, and where the row
    // of round buttons starts: beside the cube, or above it where there is no room.
    struct CubePlace { float left, bottom, buttons_x, buttons_y; };
    CubePlace _cube_place(float size, float button_size, float gap) const;
    void _check_and_update_toolbar_icon_scale();
    // Edge: m_toolbars_top, for toolbars `height` high that want `enough` of the width (at a display scaling of 100 %); in
    // Preview m_panels_below too.
    void _place_toolbars(float enough, float height);
    // Edge: m_preview_panels, with m_toolbars_top and m_panels_below for what is beside them. Before anything is drawn.
    void _place_preview_panels();
    bool  _preview_panels_beside() const { return !m_preview_panels.left && !m_preview_panels.fits; }
    float _layers_slider_right() const;
    float _moves_slider_right() const;
    void _render_overlays();
    void _render_style_editor();
    void _render_volumes_for_picking(const Camera& camera) const;
    void _render_current_gizmo() const;
    void _render_gizmos_overlay();
    void _render_main_toolbar();
    void _render_imgui_select_plate_toolbar();
    void _render_assemble_view_toolbar() const;
    void _render_return_toolbar() const;
    void _render_separator_toolbar_right() const;
    void _render_separator_toolbar_left() const;
    bool _is_mouse_over_top_toolbar(const Vec2d& mouse_pos) const;
    void _render_collapse_toolbar() const;
    // BBS
    //void _render_view_toolbar() const;
    void _render_paint_toolbar() const;
    float _show_assembly_tooltip_information(float caption_max, float x, float y) const;
    void _render_assemble_control();
    void _render_assemble_info() const;
#if ENABLE_SHOW_CAMERA_TARGET
    void _render_camera_target();
#endif // ENABLE_SHOW_CAMERA_TARGET
    void _render_sla_slices();
    void _render_selection_sidebar_hints();
    //BBS: GUI refactor: adjust main toolbar position
    bool _render_orient_menu(float left, float right, float bottom, float top);
    void _render_arrange_menu(float left, float right, float bottom, float top);
    void _render_3d_navigator();
    /**
     * @brief Renders the fit-camera button next to the 3D navigator.
     * @param left Left position in ImGui screen coordinates.
     * @param top Top position in ImGui screen coordinates.
     * @param buttonSize Width and height of the square button.
     */
    void RenderFitCameraButton(float left, float top, float buttonSize);
    // Edge: quick view options (eye button + flyout) next to the view cube.
    struct ViewOption
    {
        std::string           name;  // untranslated, the same in every UI language: MCP widget_list names it by this
        wxString              label; // translated, shown
        wxString              tooltip;
        std::string           shortcut; // shown in the tooltip when not empty
        std::function<bool()> active;
        std::function<bool()> enabled;
        std::function<void()> toggle;
    };
    std::vector<ViewOption> _view_options() const;
    void _render_view_options();
    void _place_page_tabs();
    void _render_page_tabs();
    // Edge: the streamer mode toggle (camera button) right of the eye; see NotificationManager::set_streamer_mode().
    void _render_streamer_mode_button(float left, float top, float button_size);
    // render thumbnail using the default framebuffer
    void render_thumbnail_legacy(ThumbnailData& thumbnail_data, unsigned int w, unsigned int h, const ThumbnailsParams& thumbnail_params, PartPlateList& partplate_list, ModelObjectPtrs& model_objects, const GLVolumeCollection& volumes, std::vector<ColorRGBA>& extruder_colors, GLShaderProgram* shader, Camera::EType camera_type);

    void _update_volumes_hover_state();

    // Convert the screen space coordinate to world coordinate on the bed.
    Vec3d _mouse_to_bed_3d(const Point& mouse_pos);

    void _start_timer();
    void _stop_timer();

    // Load SLA objects and support structures for objects, for which the slaposSliceSupports step has been finished.
	void _load_sla_shells();
    void _update_sla_shells_outside_state();
    void _set_warning_notification_if_needed(EWarning warning);

    //BBS: add partplate print volume get function
    BoundingBoxf3 _get_current_partplate_print_volume();

    // generates a warning notification containing the given message
    void _set_warning_notification(EWarning warning, bool state);

    bool _is_any_volume_outside() const;
    // Snapmaker: 检查是否有任何 volume 靠近边界（螺旋抬升风险）
    bool _is_any_volume_near_boundary_for_spiral_lift() const;

    // updates the selection from the content of m_hover_volume_idxs
    void _update_selection_from_hover();

    bool _deactivate_collapse_toolbar_items();
    bool _deactivate_arrange_menu();
    //BBS: add deactivate_orient_menu
    bool _deactivate_orient_menu();
    //BBS: add _deactivate_layersediting_menu
    bool _deactivate_layersediting_menu();

    // BBS FIXME
    float get_overlay_window_width() { return 0; /*LayersEditing::get_overlay_window_width();*/ }
};

const ModelVolume *get_model_volume(const GLVolume &v, const Model &model);
ModelVolume *get_model_volume(const ObjectID &volume_id, const ModelObjectPtrs &objects);
ModelVolume *get_model_volume(const GLVolume &v, const ModelObjectPtrs &objects);
ModelVolume *get_model_volume(const GLVolume &v, const ModelObject &object);

GLVolume *get_first_hovered_gl_volume(const GLCanvas3D &canvas);
GLVolume *get_selected_gl_volume(const GLCanvas3D &canvas);

ModelObject *get_model_object(const GLVolume &gl_volume, const Model &model);
ModelObject *get_model_object(const GLVolume &gl_volume, const ModelObjectPtrs &objects);

ModelInstance *get_model_instance(const GLVolume &gl_volume, const Model &model);
ModelInstance *get_model_instance(const GLVolume &gl_volume, const ModelObjectPtrs &objects);
ModelInstance *get_model_instance(const GLVolume &gl_volume, const ModelObject &object);

} // namespace GUI
} // namespace Slic3r

#endif // slic3r_GLCanvas3D_hpp_
