#ifndef slic3r_GLGizmoMeasure_hpp_
#define slic3r_GLGizmoMeasure_hpp_

#include "GLGizmoBase.hpp"
#include "slic3r/GUI/GLModel.hpp"
#include "slic3r/GUI/GUI_Utils.hpp"
#include "slic3r/GUI/MeshUtils.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/UltraExactFootprint.hpp"
#include "libslic3r/Measure.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Color.hpp"
#include "slic3r/GUI/GUI_Colors.hpp"

namespace Slic3r {

enum class ModelVolumeType : int;
namespace Measure { class Measuring; }
namespace GUI {

enum class SLAGizmoEventType : unsigned char;
enum class EMeasureMode : unsigned char {
    ONLY_MEASURE,
    ONLY_ASSEMBLY
};
enum class AssemblyMode : unsigned char {
    FACE_FACE,
    POINT_POINT,
    // Ultra: appended in this order -- the mode combo maps its item index straight to this enum.
    TRIANGLE_TRIANGLE, // pick one raw mesh facet on each part
    CURVE_CURVE,       // pick a low-curvature patch (mostly flat but curved) on each part
};
// selection colors follow the color set
inline const Slic3r::ColorRGBA& selected_1st_color() { return ui_colors().measure_pair[0]; }
inline const Slic3r::ColorRGBA& selected_2nd_color() { return ui_colors().measure_pair[1]; }
static const Slic3r::ColorRGBA NEUTRAL_COLOR      = {0.5f, 0.5f, 0.5f, 1.0f};
static const Slic3r::ColorRGBA HOVER_COLOR        = ColorRGBA::GREEN();

static const int POINT_ID        = 100;
static const int EDGE_ID         = 200;
static const int CIRCLE_ID       = 300;
static const int PLANE_ID        = 400;
static const int SEL_SPHERE_1_ID = 501;
static const int SEL_SPHERE_2_ID = 502;

static const float TRIANGLE_BASE   = 10.0f;
static const float TRIANGLE_HEIGHT = TRIANGLE_BASE * 1.618033f;

static const std::string CTRL_STR =
#ifdef __APPLE__
    "⌘"
#else
    "Ctrl"
#endif //__APPLE__
    ;

class TransformHelper
{
    struct Cache
    {
        std::array<int, 4> viewport;
        Matrix4d           ndc_to_ss_matrix;
        Transform3d        ndc_to_ss_matrix_inverse;
    };
    static Cache s_cache;

public:
    static Vec3d             model_to_world(const Vec3d &model, const Transform3d &world_matrix);
    static Vec4d             world_to_clip(const Vec3d &world, const Matrix4d &projection_view_matrix);
    static Vec3d             clip_to_ndc(const Vec4d &clip);
    static Vec2d             ndc_to_ss(const Vec3d &ndc, const std::array<int, 4> &viewport);
    static Vec4d             model_to_clip(const Vec3d &model, const Transform3d &world_matrix, const Matrix4d &projection_view_matrix);
    static Vec3d             model_to_ndc(const Vec3d &model, const Transform3d &world_matrix, const Matrix4d &projection_view_matrix);
    static Vec2d             model_to_ss(const Vec3d &model, const Transform3d &world_matrix, const Matrix4d &projection_view_matrix, const std::array<int, 4> &viewport);
    static Vec2d             world_to_ss(const Vec3d &world, const Matrix4d &projection_view_matrix, const std::array<int, 4> &viewport);
    static const Matrix4d &  ndc_to_ss_matrix(const std::array<int, 4> &viewport);
    static const Transform3d ndc_to_ss_matrix_inverse(const std::array<int, 4> &viewport);

private:
    static void update(const std::array<int, 4> &viewport);
};

class GLGizmoMeasure : public GLGizmoBase
{
protected:
    using PickRaycaster = SceneRaycasterItem;
	enum GripperType {
        UNDEFINE,
        POINT,
        EDGE,
        CIRCLE,
        PLANE,
        SPHERE_1,
        SPHERE_2,
    };

    enum class EMode : unsigned char
    {
        FeatureSelection,
        PointSelection
    };

    struct SelectedFeatures
    {
        struct Item
        {
            bool is_center{ false };
            std::optional<Measure::SurfaceFeature> source;
            std::optional<Measure::SurfaceFeature> feature;

            bool operator == (const Item& other) const {
                return this->is_center == other.is_center && this->source == other.source && this->feature == other.feature;
            }

            bool operator != (const Item& other) const {
                return !operator == (other);
            }

            void reset() {
                is_center = false;
                source.reset();
                feature.reset();
            }
        };

        Item first;
        Item second;

        void reset() {
            first.reset();
            second.reset();
        }

        bool operator == (const SelectedFeatures & other) const {
            if (this->first != other.first) return false;
            return this->second == other.second;
        }

        bool operator != (const SelectedFeatures & other) const {
            return !operator == (other);
        }
    };

    //struct VolumeCacheItem
    //{
    //    const ModelObject* object{ nullptr };
    //    const ModelInstance* instance{ nullptr };
    //    const ModelVolume* volume{ nullptr };
    //    Transform3d world_trafo;

    //    bool operator == (const VolumeCacheItem& other) const {
    //        return this->object == other.object && this->instance == other.instance && this->volume == other.volume &&
    //            this->world_trafo.isApprox(other.world_trafo);
    //    }
    //};

    //std::vector<VolumeCacheItem> m_volumes_cache;

    EMode m_mode{ EMode::FeatureSelection };
    Measure::MeasurementResult m_measurement_result;
    Measure::AssemblyAction    m_assembly_action;
    std::map<GLVolume*, std::shared_ptr<Measure::Measuring>> m_mesh_measure_map;
    // Orca #17549 (Edge form): m_mesh_measure_map detects features on the mesh with the volume's
    // stretch applied (Measure::detection_stretch; identity unless nonuniformly scaled). Feature
    // coordinates map to the view with world_tran * stretch^-1.
    std::map<GLVolume*, Transform3d>                         m_mesh_measure_transform;
    // The volume's own mesh, for code that pairs raw vertices or facet lists with world_tran.
    std::map<GLVolume*, std::shared_ptr<const TriangleMesh>> m_mesh_local_map;
    Transform3d                 measure_stretch(const void *volume) const;
    const indexed_triangle_set *measure_local_its(GLVolume *v) const;
    std::shared_ptr<Measure::Measuring>                      m_curr_measuring{nullptr};

    //first feature
    PickingModel m_sphere;
    PickingModel m_cylinder;
    struct CircleGLModel
    {
        PickingModel circle;
        std::optional<Measure::SurfaceFeature> last_circle_feature;
        float                    inv_zoom{0};
    };
    CircleGLModel  m_curr_circle;
    CircleGLModel  m_feature_circle_first;
    CircleGLModel  m_feature_circle_second;
    // GripperType::UNDEFINE builds the circle without a gripper, for the selected circles.
    void           init_circle_glmodel(GripperType gripper_type, const Measure::SurfaceFeature &feature, CircleGLModel &circle_gl_model, float inv_zoom);

    struct PlaneGLModel {
        int                      plane_idx{0};
        PickingModel plane;
    };
    PlaneGLModel m_curr_plane;
    PlaneGLModel m_feature_plane_first;
    PlaneGLModel m_feature_plane_second;
    // GripperType::UNDEFINE builds the plane without a gripper, for the selected planes.
    void  init_plane_glmodel(GripperType gripper_type, const Measure::SurfaceFeature &feature, PlaneGLModel &plane_gl_model);

    struct Dimensioning
    {
        GLModel line;
        GLModel triangle;
        GLModel arc;
    };
    Dimensioning m_dimensioning;

    std::map<GLVolume*, std::shared_ptr<PickRaycaster>>   m_mesh_raycaster_map;
    std::map<GripperType, std::shared_ptr<PickRaycaster>> m_gripper_id_raycast_map;
    std::vector<GLVolume*>                                m_hit_different_volumes;
    std::vector<GLVolume*>                                m_hit_order_volumes;
    GLVolume*                                             m_last_hit_volume{nullptr};
    //std::vector<std::shared_ptr<GLModel>>                 m_plane_models_cache;
    unsigned int                                          m_last_active_item_imgui{0};
    Vec3d                                                 m_buffered_distance;
    Vec3d                                                 m_distance;
    double                                                m_buffered_parallel_distance{0};
    double                                                m_buffered_around_center{0};
    // used to keep the raycasters for point/center spheres
    //std::vector<std::shared_ptr<PickRaycaster>> m_selected_sphere_raycasters;
    std::optional<Measure::SurfaceFeature> m_curr_feature;
    std::optional<Vec3d> m_curr_point_on_feature_position;

    // These hold information to decide whether recalculation is necessary:
    std::optional<Measure::SurfaceFeature> m_last_circle_feature;
    int m_last_plane_idx{ -1 };

    bool m_mouse_left_down{ false }; // for detection left_up of this gizmo

    KeyAutoRepeatFilter m_shift_kar_filter;

    SelectedFeatures m_selected_features;
    int m_pending_scale{ 0 };
    bool m_set_center_coincidence{false};
    bool m_editing_distance{ false };
    bool m_is_editing_distance_first_frame{ true };
    bool m_can_set_xyz_distance{false};
    void update_if_needed();

    void disable_scene_raycasters();
    void restore_scene_raycasters_state();

    void render_dimensioning();

#if ENABLE_MEASURE_GIZMO_DEBUG
    void render_debug_dialog();
#endif // ENABLE_MEASURE_GIZMO_DEBUG

public:
    GLGizmoMeasure(GLCanvas3D& parent, const std::string& icon_filename, unsigned int sprite_id);
    /// <summary>
    /// Apply rotation on select plane
    /// </summary>
    /// <param name="mouse_event">Keep information about mouse click</param>
    /// <returns>Return True when use the information otherwise False.</returns>
    bool on_mouse(const wxMouseEvent &mouse_event) override;

    void data_changed(bool is_serializing) override;

    virtual bool gizmo_event(SLAGizmoEventType action, const Vec2d& mouse_position, bool shift_down, bool alt_down, bool control_down);

    bool wants_enter_leave_snapshots() const override { return true; }
    std::string get_gizmo_entering_text() const override { return _u8L("Entering Measure gizmo"); }
    std::string get_gizmo_leaving_text() const override { return _u8L("Leaving Measure gizmo"); }
    //std::string get_action_snapshot_name() const override { return _u8L("Measure gizmo editing"); }

protected:
    bool on_init() override;
    std::string on_get_name() const override;
    bool on_is_activable() const override;
    void on_render() override;
    void on_set_state() override;

    //virtual void on_render_for_picking() override;
    void         show_selection_ui();
    void         show_distance_xyz_ui();
    //void         show_point_point_assembly();
    void         show_face_face_assembly_common();
    void         show_face_face_assembly_senior();
    void         init_render_input_window();
    virtual void on_render_input_window(float x, float y, float bottom_limit) override;

    virtual void render_input_window_warning(bool same_model_object);
    void remove_selected_sphere_raycaster(int id);
    void update_measurement_result();

    void show_tooltip_information(float caption_max, float x, float y);
    void reset_all_pick();
    // EDGESLICER-8: every cached GLVolume* (pick map, measure map, hit lists, Ultra caches) must still
    // be a live volume of m_parent that owns the same mesh raycaster. volume_refs_are_stale() checks
    // that without dereferencing a cached pointer; drop_volume_refs() forgets all of them (and any
    // pending partial update); repair_stale_volume_refs() does both and re-registers the selection.
    bool volume_refs_are_stale() const;
    void drop_volume_refs();
    bool repair_stale_volume_refs();
    void reset_gripper_pick(GripperType id);
    void reset_hover_gripper_pick();
    // Returns true when a click can select a live selection sphere under the cursor, or else the hovered feature
    // and, in point selection, the point on it. The hovered feature needs no gripper hit, since its highlight can be thinner than its hover band.
    bool can_pick() const;
    // Records the volume of a newly selected feature, as the first or the second selection.
    void record_hit_volume(const SelectedFeatures::Item &item, bool is_second);
    void register_single_mesh_pick();
    //void update_single_mesh_pick(GLVolume* v);

    std::string format_double(double value);
    std::string format_vec3(const Vec3d &v);
    std::string surface_feature_type_as_string(Measure::SurfaceFeatureType type);
    std::string point_on_feature_type_as_string(Measure::SurfaceFeatureType type, int hover_id);
    std::string center_on_feature_type_as_string(Measure::SurfaceFeatureType type);
    bool is_feature_with_center(const Measure::SurfaceFeature &feature);
    Vec3d get_feature_offset(const Measure::SurfaceFeature &feature);

    void reset_all_feature();
    void reset_feature1_render();
    void reset_feature2_render();
    void reset_feature1();
    void reset_feature2();
    bool is_two_volume_in_same_model_object();
    Measure::Measuring* get_measuring_of_mesh(GLVolume *v, Transform3d &tran);
    void update_world_plane_features(Measure::Measuring *cur_measuring, Measure::SurfaceFeature &feautre);
    void update_feature_by_tran(Measure::SurfaceFeature & feature);
    void set_distance(bool same_model_object, const Vec3d &displacement, bool take_shot = true);
    void set_to_parallel(bool same_model_object, bool take_shot = true, bool is_anti_parallel = false);
    void set_to_reverse_rotation(bool same_model_object,int feature_index);
    void set_to_around_center_of_faces(bool same_model_object,float rotate_degree, bool take_shot = true);
    void set_to_center_coincidence(bool same_model_object);
    void set_parallel_distance(bool same_model_object,float dist);
    // Ultra (guided Auto-Fit): mate the two picked features on the PRINT transform (view-independent),
    // then merge the two objects into one multi-part object. Reassembles for printing, deterministically.
    void ultra_fit_for_print_and_merge();
    // Ultra: in-plane reference axis (world, in the feature's world_tran frame) for a picked Plane,
    // from its longest boundary edge. Lets the mate align faces' EDGES (roll), not just their normals.
    bool ultra_plane_axis_world(GLVolume* v, const Measure::SurfaceFeature& f, Vec3d& axis_world, double& aspect,
                                std::vector<Vec3d>* boundary_world = nullptr);
    // Ultra (Point/Point mode): translate part 2 so its picked point / circle centre lands on part 1's.
    void ultra_coincide_points();
    // Ultra assembly actions + live adjust (all modes). Auto-fit = ultra_fit_for_print_and_merge (mates on
    // both transforms, keeps the objects separate + picks alive); "Merge parts" fuses them afterwards.
    void ultra_merge_parts();
    void ultra_adjust_rotate(double deg_delta, bool take_shot); // spin part 2 about the mating axis
    void ultra_adjust_offset(double mm_delta,  bool take_shot); // slide part 2 along the mating axis
    void ultra_show_adjust_ui();                                // the two sliders
    bool ultra_w2p(GLVolume* v, const Measure::SurfaceFeature& f, Transform3d& out); // view -> print world
    void ultra_apply_attachment_print_pose(const Transform3d& new_print);            // print + mirrored assembly pose
    // Ultra (Curve mode): the region-grow parameters for the next Curve pick, from the two persisted
    // settings below. Returns the library default (8 / 20 / 20000) when the slider is at 20 and the
    // Smooth-shell toggle is off, so a default Curve pick is bit-for-bit the legacy one.
    Measure::CurvePickParams ultra_curve_pick_params() const;
    // Ultra (Curve mode): fit the picked patch analytically (cylinder axis+radius vs sphere centre+radius,
    // chosen by residual) and express the result in PRINT world. Returns a Plane fit -- i.e. "use the
    // legacy (mean normal, centroid) mate" -- for any feature that is not a Curve pick.
    Measure::PatchFit ultra_curve_fit_print(GLVolume* v, const Measure::SurfaceFeature& f);
    // Ultra (Curve mode): the "Curve angle" slider + "Smooth shell" toggle. Both persist in app config.
    void ultra_show_curve_pick_ui();
    void ultra_load_curve_pick_settings();
    // Ultra ("Exact highlight", Face and Curve modes): once the target is picked, the moving part highlights
    // only the TARGET face's own shape at the cursor, and Auto-fit lands exactly that footprint on the
    // target (instead of mating the whole, larger, moving face centre to centre).
    struct UltraExactAnchor
    {
        GLVolume* volume{nullptr};
        Vec3d     hit_mesh{Vec3d::Zero()};      // cursor point on the moving part, its mesh coords
        Vec3d     normal_mesh{Vec3d::UnitZ()};  // outward facet normal there, mesh coords
        bool      valid{false};
    };
    bool ultra_exact_active() const;            // toggle on, in a mode it applies to
    bool ultra_exact_axis(GLVolume* v, const Measure::SurfaceFeature& f, Vec3d& axis, double& aspect);
    bool ultra_exact_footprint(const UltraExactAnchor& a, const Measure::SurfaceFeature& fb, UltraFit::ExactFootprint& out,
                               UltraFit::ExactRollState& roll, std::vector<double>& roll_key);
    void ultra_exact_init_model(const UltraFit::ExactFootprint& fp, PickingModel& model);
    void ultra_exact_refresh_models();           // per frame: hover + picked footprint highlights
    bool ultra_exact_fit();                      // Auto-fit through the footprint; false = not applicable
    void ultra_show_exact_ui();
    void ultra_load_exact_setting();

    bool is_pick_meet_assembly_mode(const SelectedFeatures::Item& item);
 protected:
    // This map holds all translated description texts, so they can be easily referenced during layout calculations
    // etc. When language changes, GUI is recreated and this class constructed again, so the change takes effect.
    std::map<std::string, wxString> m_desc;
    bool                     m_show_reset_first_tip{false};
    bool                     m_selected_wrong_feature_waring_tip{false};
    EMeasureMode             m_measure_mode{EMeasureMode::ONLY_MEASURE};
    AssemblyMode             m_assembly_mode{AssemblyMode::FACE_FACE};
    bool                     m_flip_volume_2{false};
    float                    m_space_size;
    float                    m_input_size_max;
    bool                     m_use_inches;
    bool                     m_only_select_plane{false};
    float                    m_ultra_adjust_rot{0.f}; // Ultra: cumulative slider spin (deg) since the last mate / pick
    float                    m_ultra_adjust_off{0.f}; // Ultra: cumulative slider offset (mm) since the last mate / pick
    // Ultra: Auto-fit keeps both picks even when the canvas rebuilds the GLVolumes afterwards (see
    // ultra_restore_kept_picks): the picks are remembered by (object, volume, instance) index.
    struct UltraKeptPick { int obj{-1}, vol{-1}, inst{-1}; SelectedFeatures::Item item; };
    UltraKeptPick            m_ultra_kept[2];
    bool                     m_ultra_kept_armed{false};
    std::chrono::steady_clock::time_point m_ultra_kept_time;
    void ultra_arm_kept_picks();
    bool ultra_restore_kept_picks();
    void ultra_adjust_orbit(double deg_delta, bool take_shot); // carry part 2 round part 1 about the mating axis
    double                   m_ultra_para_buf{0.0};   // Ultra: typed Parallel distance (display units)
    bool                     m_ultra_para_editing{false};
    bool                     m_ultra_para_sliding{false};
    bool                     m_ultra_adjusting{false}; // an Adjust slider/box is active this frame
    float                    m_ultra_para_sval{0.f};
    double                   m_ultra_rot_buf{0.0}, m_ultra_off_buf{0.0}, m_ultra_cen_buf{0.0};
    float                    m_ultra_cen_rot{0.f}; // Ultra: cumulative Rotate-around-center slider (deg)
    bool                     m_ultra_rot_editing{false}, m_ultra_off_editing{false}, m_ultra_cen_editing{false};
    // Ultra (Curve mode): total normal spread a Curve pick may grow across, and the "no total cap, stop
    // only at sharp edges" mode. Loaded from app config on first use, saved on every change.
    float                    m_ultra_curve_angle{20.f};
    bool                     m_ultra_curve_smooth_shell{false};
    bool                     m_ultra_curve_settings_loaded{false};
    // Ultra (Exact highlight): persisted toggle, the cursor anchor this frame, the clicked anchor, and the
    // two footprint highlights (rebuilt only when their inputs change).
    bool                     m_ultra_exact{false};
    bool                     m_ultra_exact_loaded{false};
    UltraExactAnchor         m_ultra_exact_hover;
    UltraExactAnchor         m_ultra_exact_pick;
    PickingModel             m_ultra_exact_hover_model;
    PickingModel             m_ultra_exact_pick_model;
    bool                     m_ultra_exact_hover_shown{false};
    bool                     m_ultra_exact_pick_shown{false};
    std::vector<double>      m_ultra_exact_hover_key;
    std::vector<double>      m_ultra_exact_pick_key;
    // The footprints' edge roll, kept per (target face, moving part) so a cursor move only slides the highlight.
    // The clicked footprint takes over the hovered one's roll, which is what makes Auto-fit land what was shown.
    UltraFit::ExactRollState m_ultra_exact_hover_roll;
    UltraFit::ExactRollState m_ultra_exact_pick_roll;
    std::vector<double>      m_ultra_exact_hover_roll_key;
    std::vector<double>      m_ultra_exact_pick_roll_key;
    struct UltraExactAxisCache { GLVolume* v{nullptr}; std::vector<double> key; Vec3d axis{Vec3d::Zero()}; double aspect{1.0}; bool ok{false}; };
    UltraExactAxisCache      m_ultra_exact_axis_cache[2];
    std::string              m_units;
    mutable bool             m_same_model_object;
    mutable unsigned int     m_current_active_imgui_id;
};

} // namespace GUI
} // namespace Slic3r

#endif // slic3r_GLGizmoMeasure_hpp_
