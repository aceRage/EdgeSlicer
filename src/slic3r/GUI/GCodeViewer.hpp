#ifndef slic3r_GCodeViewer_hpp_
#define slic3r_GCodeViewer_hpp_

// EDGE (libvgcode stage 3): the G-code viewer renders through libvgcode (PrusaSlicer 2.8, via
// OrcaSlicer #10735). Taken from OrcaSlicer c833ccdf6f (2026-09-17, before #15674 / #15809) and
// adapted to EdgeSlicer; EdgeSlicer additions are marked EDGE.

#include "3DScene.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/GCode/LayerTimeSpread.hpp"
#include "libslic3r/CostEstimate.hpp"
#include "libslic3r/CostPricing.hpp"
#include "libslic3r/GCode/ThumbnailData.hpp"
#include "libslic3r/Showcase/MultiColourGlsl.hpp"
#include "libslic3r/Showcase/GlowFilament.hpp"
#include "IMSlider.hpp"
#include "GLModel.hpp"
#include "GUI_Colors.hpp"
#include "I18N.hpp"

#include <boost/iostreams/device/mapped_file.hpp>

#include "LibVGCode/LibVGCodeWrapper.hpp"
// needed for tech VGCODE_ENABLE_COG_AND_TOOL_MARKERS
#include <libvgcode/include/Types.hpp>

#include <array>
#include <cstdint>
#include <float.h>
#include <optional>
#include <set>
#include <unordered_set>

namespace Slic3r {

class Print;
class TriangleMesh;
class PresetBundle;

namespace GUI {

class PartPlateList;
class OpenGLManager;

static const float GCODE_VIEWER_SLIDER_SCALE = 0.6f;
static const float SLIDER_DEFAULT_RIGHT_MARGIN  = 10.0f;
static const float SLIDER_DEFAULT_BOTTOM_MARGIN = 10.0f;
// ORCA: match right margin to the vertical slider window width to prevent overlap.
static inline const float SLIDER_RIGHT_MARGIN = IMSlider::vertical_slider_window_width();
static const float SLIDER_BOTTOM_MARGIN = 64.0f;
class GCodeViewer
{
public:
    struct SequentialView
    {
#if ENABLE_ACTUAL_SPEED_DEBUG
        struct ActualSpeedImguiWidget
        {
            std::pair<float, float> y_range = { 0.0f, 0.0f };
            std::vector<std::pair<float, ColorRGBA>> levels;
            struct Item
            {
              float pos{ 0.0f };
              float speed{ 0.0f };
              bool internal{ false };
            };
            std::vector<Item> data;
            int plot(const char* label, const std::array<float, 2>& frame_size = { 0.0f, 0.0f });
        };
#endif // ENABLE_ACTUAL_SPEED_DEBUG

        class Marker
        {
            GLModel m_model;
            Vec3f m_world_position;
            // for seams, the position of the marker is on the last endpoint of the toolpath containing it
            // the offset is used to show the correct value of tool position in the "ToolPosition" window
            // see implementation of render() method
            Vec3f m_world_offset;
            float m_z_offset{ 0.0f };
            // z offset of the model
            float m_model_z_offset{ 0.5f };
            bool m_visible{ true };
            bool m_is_dark = false;
            float m_scale_factor{ 1.0f };
#if ENABLE_ACTUAL_SPEED_DEBUG
            ActualSpeedImguiWidget m_actual_speed_imgui_widget;
#endif // ENABLE_ACTUAL_SPEED_DEBUG

        public:
            float m_scale = 1.0f;

            void init(std::string filename);

            const BoundingBoxf3& get_bounding_box() const { return m_model.get_bounding_box(); }

            void set_world_position(const Vec3f& position) { m_world_position = position; }
            void set_world_offset(const Vec3f& offset) { m_world_offset = offset; }
            void set_z_offset(float z_offset) { m_z_offset = z_offset; }

#if ENABLE_ACTUAL_SPEED_DEBUG
            void set_actual_speed_y_range(const std::pair<float, float>& y_range) {
                m_actual_speed_imgui_widget.y_range = y_range;
            }
            void set_actual_speed_levels(const std::vector<std::pair<float, ColorRGBA>>& levels) {
                m_actual_speed_imgui_widget.levels = levels;
            }
            void set_actual_speed_data(const std::vector<ActualSpeedImguiWidget::Item>& data) {
                m_actual_speed_imgui_widget.data = data;
            }
#endif // ENABLE_ACTUAL_SPEED_DEBUG

            bool is_visible() const { return m_visible; }
            void set_visible(bool visible) { m_visible = visible; }

            void render(int canvas_width, int canvas_height, const libvgcode::EViewType& view_type);
            void render_position_window(const libvgcode::Viewer* viewer, float middle, int canvas_height, const libvgcode::EViewType& view_type);
            void on_change_color_mode(bool is_dark) { m_is_dark = is_dark; }
        };

        class GCodeWindow
        {
            struct Line
            {
                std::string command;
                std::string parameters;
                std::string comment;
            };
            bool m_is_dark = false;
            uint64_t m_selected_line_id{ 0 };
            size_t m_last_lines_size{ 0 };
            std::string m_filename;
            boost::iostreams::mapped_file_source m_file;
            // map for accessing data in file by line number
            std::vector<size_t> m_lines_ends;
            // current visible lines
            std::vector<Line> m_lines;

        public:
            float m_scale = 1.0f;
            GCodeWindow() = default;
            ~GCodeWindow() { stop_mapping_file(); }
            void load_gcode(const std::string& filename, const std::vector<size_t> &lines_ends);
            void reset() {
                stop_mapping_file();
                m_lines_ends.clear();
                m_lines_ends.shrink_to_fit();
                m_lines.clear();
                m_lines.shrink_to_fit();
                m_filename.clear();
                m_filename.shrink_to_fit();
            }

            //BBS: GUI refactor: add canvas size
            //void render(float top, float bottom, uint64_t curr_line_id) const;
            // Edge: `edge`: its left edge when `left`, else its right one.
            void render(float top, float bottom, float edge, bool left, uint64_t curr_line_id) const;
            void on_change_color_mode(bool is_dark) { m_is_dark = is_dark; }

            void stop_mapping_file();
        };

        Marker marker;
        GCodeWindow gcode_window;
        float m_scale = 1.0;
        bool m_show_marker = false;
        // Edge: `gcode_edge`, `left`: as in GCodeWindow::render(); `gcode_bottom`: it ends there or higher.
        void render(const bool has_render_path, float legend_height, const libvgcode::Viewer* viewer, uint32_t gcode_id, int canvas_width, int canvas_height, float gcode_bottom, float gcode_edge, bool left, float middle, const libvgcode::EViewType& view_type);
    };
    // helper to render shells
    struct Shells
    {
        GLVolumeCollection volumes;
        bool               visible{false};
        // BBS: always load shell when preview
        int  print_id{-1};
        int  print_modify_count{-1};
        bool previewing{false};
    };
    //BBS
    ConflictResultOpt m_conflict_result;
    Shells            m_shells;

private:
    std::vector<int> m_plater_extruder;
    bool m_gl_data_initialized{ false };
    unsigned int m_last_result_id{ 0 };
    //BBS: save m_gcode_result as well
    const GCodeProcessorResult* m_gcode_result{ nullptr };
    std::array<unsigned int, static_cast<size_t>(EMoveType::Count)> m_move_type_counts{};
    std::array<std::array<float, static_cast<size_t>(PrintEstimatedStatistics::ETimeMode::Count)>, static_cast<size_t>(EMoveType::Count)> m_move_type_times{};
    std::array<float, static_cast<size_t>(EMoveType::Count)> m_move_type_distances{};
    //BBS: add only gcode mode
    bool m_only_gcode_in_preview {false};

    // bounding box of toolpaths
    BoundingBoxf3 m_paths_bounding_box;
    // bounding box of toolpaths + marker tools
    BoundingBoxf3 m_max_bounding_box;
    //BBS: add shell bounding box
    BoundingBoxf3 m_shell_bounding_box;
    float m_max_print_height{ 0.0f };
    float m_z_offset{ 0.0f };

    // Edge (support highlight, phase 2): each layer's supported overhangs (what the support
    // generator holds up, red) and unsupported overhangs (yellow), drawn over the toolpaths and
    // following the layer slider. Built from the slice (support_overhang_overlay()) the first time
    // one of the two legend toggles is on after a G-code load.
    struct SupportOverhangOverlay
    {
        struct Part
        {
            GLModel model;
            // Per vgcode layer id present in the model, sorted: {layer id, first index}.
            std::vector<std::pair<size_t, size_t>> layer_starts;
            size_t indices_count{ 0 };
            // Index range [first, second) of the triangles on layers [min_layer, max_layer].
            std::pair<size_t, size_t> range(size_t min_layer, size_t max_layer) const;
            void reset() { model.reset(); layer_starts.clear(); indices_count = 0; }
        };
        Part   supported;
        Part   unsupported;
        bool   show_supported{ false };
        bool   show_unsupported{ false };
        bool   dirty{ true };      // rebuild before the next render that shows it
        bool   available{ false }; // the last build found a sliced print with layers
        double build_ms{ 0. };     // CPU time of the last build (log)
        void reset() { supported.reset(); unsupported.reset(); dirty = true; available = false; }
    };
    SupportOverhangOverlay m_support_overlay;
    void load_support_overhang_overlay();
    void render_support_overhang_overlay();

    ConfigOptionMode m_user_mode;
    bool m_fold = {false};

    size_t m_extruders_count{ 0 };
    std::vector<float> m_filament_diameters;
    std::vector<float> m_filament_densities;
    SequentialView m_sequential_view;
    IMSlider* m_moves_slider;
    IMSlider* m_layers_slider;
#if VGCODE_ENABLE_COG_AND_TOOL_MARKERS
    // whether or not to render the cog model with fixed screen size
    bool m_cog_marker_fixed_screen_size{ true };
    float m_cog_marker_size{ 1.0f };
    bool m_tool_marker_fixed_screen_size{ false };
    float m_tool_marker_size{ 1.0f };
#endif // VGCODE_ENABLE_COG_AND_TOOL_MARKERS

    /*BBS GUI refactor, store displayed items in color scheme combobox */
    std::vector<libvgcode::EViewType> view_type_items;
    std::vector<std::string> view_type_items_str;
    int       m_view_type_sel = 0;
    // ORCA (#15769): which default view type was last applied, see apply_default_view_type(). Empty until the first one is applied.
    std::string m_applied_default_view_type_key;
    std::vector<EMoveType> options_items;

    bool m_legend_visible{ true };
    bool m_legend_enabled{ true };

    float m_legend_height{ 0.0f };
    PrintEstimatedStatistics m_print_statistics;
    // EDGE (#358): cost of the loaded G-code (current plate), and whether the breakdown under "Cost" is unfolded.
    CostBreakdown m_cost_breakdown;
    // Per filament slot: your price (Costs) it sliced with, or -1 for the preset's own.
    std::vector<double> m_cost_your_price;
    // The machine rate of yours it sliced with, or -1 for the preset's time cost.
    double m_cost_your_rate{ -1. };
    mutable bool m_cost_expanded{ false };
    mutable bool m_all_plates_cost_expanded{ false };
    std::array<float, 2> m_detected_point_sizes = { 0.0f, 0.0f };
    GCodeProcessorResult::SettingsIds m_settings_ids;

    std::vector<CustomGCode::Item> m_custom_gcode_per_print_z;
    // Orca #16291: centers of mass of the loaded G-code.
    GCodeProcessorResult::ObjectMass              m_plate_mass;
    std::vector<GCodeProcessorResult::ObjectMass> m_object_masses;
    std::vector<GCodeProcessorResult::ObjectMass> m_body_masses;
    std::vector<GCodeProcessorResult::ObjectMass> m_support_masses;

    bool m_contained_in_bed{ true };
    // EDGE (#642 memory guard): set when the toolpaths were not loaded because memory ran low while
    // slicing; libvgcode then holds only a per-layer summary (layers, times, roles) and draws nothing.
    mutable bool m_no_render_path { false };
    // EDGE (Low RAM mode PR 3, D6): the toolpaths were loaded without travel moves (travel hidden in Low RAM).
    // Showing travel loads them again with it, at the next idle (m_travel_reload_queued).
    bool m_travels_skipped { false };
    bool m_travel_reload_queued { false };
    bool m_is_dark = false;
    // color set of the palette in use, see update_ranges_colors()
    UIColorSet m_ui_color_set{};

    libvgcode::Viewer m_viewer;
    bool m_loaded_as_preview{ false };

    // EDGE (consistent layer time PR 1): the layer time spread shown under the Layer Time legend, cached for the
    // per-layer times it was computed from (the legend is drawn every frame).
    std::vector<float> m_layer_time_spread_input;
    LayerTimeSpread    m_layer_time_spread;
    const LayerTimeSpread &layer_time_spread_cached();

    // EDGE (consistent layer time PR 6): the "; CONSISTENT_LAYER_TIME" records of the loaded G-code (empty with the
    // mode off), their summary for the Layer Time legend and their per-layer states for the layer slider strip.
    ConsistentLayerTimeSummary      m_clt_summary;
    std::vector<LayerTimeBandState> m_clt_states;
    void                            set_consistent_layer_time(const GCodeProcessorResult &gcode_result);
    void                            clear_consistent_layer_time();

    // EDGE (Showcase S5): the Preview's settings, kept aside while Showcase draws the toolpaths.
    struct ShowcaseSaved
    {
        bool                                                   active = false;
        libvgcode::EViewType                                   view_type = libvgcode::EViewType::FeatureType;
        std::array<bool, libvgcode::OPTION_TYPES_COUNT>        options{};
        std::vector<std::pair<libvgcode::EGCodeExtrusionRole, bool>> roles;
        bool                                                   top_layer_only = false;
        bool                                                   dim_previous   = false;
        libvgcode::Interval                                    layers{ 0, 0 };
        libvgcode::Interval                                    visible{ 0, 0 };
        // What Showcase set last, so a frame like the one before changes nothing.
        int                                                    top_layer = -2;
        double                                                 top_progress = -1.;
        bool                                                   hide_wipe_tower = false;
        bool                                                   show_infill     = true;   // S5b
        bool                                                   show_supports   = true;   // S5b
        bool                                                   show_skirt      = true;   // 1h-2b
    };
    ShowcaseSaved m_showcase;
    // Realism 1b: the prelude libvgcode's material program was last built from, and why it failed.
    std::string   m_showcase_prelude;
    std::string   m_showcase_prelude_error;
    // Puts the Preview's settings back; `ranges` = also its layer and move ranges (not after a load).
    void restore_from_showcase(bool ranges);
    // Multi-colour P3: libvgcode's segments program with the coextruded-colour prelude (0 = not
    // built), and whether building it failed (not retried).
    unsigned int m_showcase_mc_program = 0;
    bool         m_showcase_mc_failed  = false;
    // (apply_showcase_multicolour() is declared after ShowcaseLook, below.)
    // Multi-colour P5 (tests/design_multicolour_filament_view.md 7.4): the Preview toggle "Show
    // coextruded colours", kept in the app config ("preview_multicolour"), on by default (a saved untick keeps it off). It colours
    // the Tool and Color Print views' toolpaths by the split slots' make-up, through the same shader
    // functions as Showcase. The slot table is rebuilt only when the project's values change.
    bool                      m_preview_multicolour = true;
    bool                      m_preview_multicolour_read = false;
    bool                      m_preview_mc_volume = false;     // the extruded-volume buffer is ours (twist)
    std::string               m_preview_mc_signature;
    std::vector<float>        m_preview_mc_diameters;
    MultiColour::UniformTable m_preview_mc_table;
    bool                      m_preview_mc_has_split = false;  // a slot the G-code uses is a split one
    bool                      m_preview_mc_has_twist = false;
    bool preview_multicolour_enabled();
    void refresh_preview_multicolour_table();
    void apply_preview_multicolour();
    bool preview_multicolour_view() const;
    // Glow in the dark G1 (tests/design_multicolour_filament_view.md section 10): the legend's "Lights off
    // (glow)" toggle, shown in the Tool view when a slot the G-code uses glows. Session only, off by default.
    // Preview has no shader of its own for it: the tool colours (and the split slots' table) are swapped
    // for their lights-off versions on the CPU and put back when the toggle goes off.
    bool                      m_preview_lights_off = false;
    bool                      m_preview_lights_applied = false;     // m_preview_saved_tool_colors is the palette to put back
    std::string               m_preview_lights_key;                 // what the applied colours were made from
    libvgcode::Palette        m_preview_saved_tool_colors;
    std::string               m_preview_glow_signature;
    std::vector<Glow::Slot>   m_preview_glow_slots;
    float                     m_preview_glow_intensity = 1.f;
    bool                      m_preview_has_glow = false;           // a slot the G-code uses glows
    bool preview_glow_view() const;
    void refresh_preview_glow();
    void apply_preview_lights_off();

public:
    GCodeViewer();
    ~GCodeViewer();

    void on_change_color_mode(bool is_dark);
    float m_scale = 1.0;
    void set_scale(float scale = 1.0);
    void init(ConfigOptionMode mode, Slic3r::PresetBundle* preset_bundle);
    void update_by_mode(ConfigOptionMode mode);

    // extract rendering data from the given parameters
    //BBS: add only gcode mode
    // EDGE (#642): skip_toolpaths loads only the per-layer summary (no toolpaths on the GPU), for the
    // memory guard's "continue" answer.
    void load_as_gcode(const GCodeProcessorResult& gcode_result, const Print& print, const std::vector<std::string>& str_tool_colors,
        const std::vector<std::string>& str_color_print_colors, const BuildVolume& build_volume,
        const std::vector<BoundingBoxf3>& exclude_bounding_box, ConfigOptionMode mode, bool only_gcode = false, bool skip_toolpaths = false);
    void load_as_preview(libvgcode::GCodeInputData&& data);
    void update_shells_color_by_extruder(const DynamicPrintConfig* config);
    void set_shell_transparency(float alpha = 0.15f);

    void reset();
    //BBS: always load shell at preview
    void reset_shell();
    void load_shells(const Print& print, bool initialized, bool force_previewing = false);
    void set_shells_on_preview(bool is_previewing) { m_shells.previewing = is_previewing; }
    //BBS: add all plates filament statistics
    void render_all_plates_stats(const std::vector<const GCodeProcessorResult*>& gcode_result_list, bool show = true) const;
    //BBS: GUI refactor: add canvas width and height
    // Edge: where the panels are in the canvas (GLCanvas3D::_place_preview_panels()).
    struct Panels
    {
        // The layers slider, and the legend with the G-code window: right of the slider when they are at the left edge, else left of it.
        bool                 left{ false };
        int                  slider_right{ 0 };
        float                top{ 0.f };
        float                bottom{ 0.f };
        bool                 low{ false };    // they have a part of the canvas' height only
        // The moves slider with the position window above it.
        int                  moves_right{ 0 };
        int                  moves_below{ 0 };   // what is left free below it
        std::array<float, 2> moves_covered{};    // what the sidebar's columns take there at the left and the right
    };
    void render(int canvas_width, int canvas_height, int right_margin, const Panels &panels);
    bool has_data() const { return !m_viewer.get_extrusion_roles().empty(); }
    // EDGE (phone / remote preview, GLCanvas3D::render_gcode_preview_image): the toolpaths alone,
    // with whatever camera is current on the Plater; no legend, sliders or other ImGui.
    void render_toolpaths_for_capture();
    // EDGE (Showcase S5): the toolpaths in a presentation render, through the same libvgcode viewer as
    // Preview. Showcase sets the viewer up for it (the whole print, or the layer build-up; extrusions
    // only; colours by filament; nothing dimmed or greyed), keeping the Preview's own settings aside
    // until end_showcase() - which Preview's render() also calls first, so Preview never sees them.
    struct ShowcaseLook
    {
        int    top_layer       = -1;    // the last layer shown, 0-based; -1 = all of them
        double top_progress    = 1.;    // how much of that layer, by moves (0..1)
        bool   hide_wipe_tower = false;
        bool   show_infill     = true;  // S5b: sparse and internal solid infill, internal bridges
        bool   show_supports   = true;  // S5b: supports, their interfaces and transitions
        bool   show_skirt      = true;  // Showcase 1h-2b: skirt and brim
        bool   smooth          = false; // the smooth bead look (D13)
        std::array<float, 128> looks{}; // per extruder: see libvgcode::Viewer::set_smooth_look()
        bool   set_light       = false;
        std::array<float, 3> light_dir_eye{ { -0.4574957f, 0.4574957f, 0.7624929f } };   // to the key light
        float  exposure        = 1.f;
        // Realism 1b: light the smooth look with the prelude program (showcase_material_program()),
        // whose uniforms the caller has set; false keeps libvgcode's own lighting.
        bool   material        = false;

        // ---- Multi-colour (coextruded) filaments, P3 (tests/design_multicolour_filament_view.md 7.2) ----
        // The slot table for Showcase/MultiColourGlsl.hpp's uniforms (MultiColour::pack_uniforms()),
        // drawn only with the smooth look. coextruded_look = false (the scene's "Coextruded colours"
        // switch, P2) draws every slot in its plain colour.
        bool                         coextruded_look = true;
        MultiColour::UniformTable    multicolour;
        // ---- end multi-colour ----
    };
    void render_for_showcase(const ShowcaseLook &look);
    // Realism 1b: libvgcode's segments program with Showcase's material lighting put in front of its
    // fragment shader (libvgcode::Viewer::set_fragment_prelude). Built once per distinct prelude, and
    // not retried after a failure (`error` then says why). 0 = none.
    unsigned int showcase_material_program(const std::string &prelude, const std::vector<std::pair<std::string, int>> &sampler_units,
                                           std::string &error);
    // Multi-colour P3: builds the coextruded-colour prelude into libvgcode's programs (the built-in
    // one and 1b's material one) and loads the slot table into both. render_for_showcase() calls it;
    // call it also before showcase_material_program() so that program is built with it first.
    void apply_showcase_multicolour(const ShowcaseLook &look);
    void end_showcase();
    bool showcase_active() const { return m_showcase.active; }
    size_t layers_count() const { return m_viewer.get_layers_count(); }
    // EDGE: id of the GCodeProcessorResult loaded last (the phone preview checks it is current).
    unsigned int loaded_result_id() const { return m_last_result_id; }
    // EDGE (#642): true while only the per-layer summary is loaded (memory guard).
    bool toolpaths_skipped() const { return m_no_render_path; }

    bool can_export_toolpaths() const;
    std::vector<int> get_plater_extruder();

    const float                get_max_print_height() const { return m_max_print_height; }
    const BoundingBoxf3& get_paths_bounding_box() const { return m_paths_bounding_box; }
    const BoundingBoxf3& get_max_bounding_box() const { return m_max_bounding_box; }
    const BoundingBoxf3& get_shell_bounding_box() const { return m_shell_bounding_box; }
    std::vector<double> get_layers_zs() const {
        const std::vector<float> zs = m_viewer.get_layers_zs();
        std::vector<double> ret;
        std::transform(zs.begin(), zs.end(), std::back_inserter(ret), [](float z) { return static_cast<double>(z); });
        return ret;
    }
    std::vector<float> get_layers_times() const { return m_viewer.get_layers_estimated_times(); }

    const libvgcode::Interval& get_layers_z_range() const { return m_viewer.get_layers_view_range(); }
    const GCodeProcessorResult::ObjectMass&              get_plate_mass() const { return m_plate_mass; }
    const std::vector<GCodeProcessorResult::ObjectMass>& get_object_masses() const { return m_object_masses; }
    const std::vector<GCodeProcessorResult::ObjectMass>& get_body_masses() const { return m_body_masses; }
    const std::vector<GCodeProcessorResult::ObjectMass>& get_support_masses() const { return m_support_masses; }

    const SequentialView& get_sequential_view() const { return m_sequential_view; }
    void update_sequential_view_current(unsigned int first, unsigned int last);

    /* BBS IMSlider */
    IMSlider *get_moves_slider() const { return m_moves_slider; }
    IMSlider *get_layers_slider() const { return m_layers_slider; }
    void enable_moves_slider(bool enable) const;
    void update_moves_slider(bool set_to_max = false);
    void update_layers_slider_mode();
    // gives the range views (speed, flow, layer time...) the palette of the color set
    void update_ranges_colors();

    const libvgcode::Interval& get_gcode_view_full_range() const { return m_viewer.get_view_full_range(); }
    const libvgcode::Interval& get_gcode_view_enabled_range() const { return m_viewer.get_view_enabled_range(); }
    const libvgcode::Interval& get_gcode_view_visible_range() const { return m_viewer.get_view_visible_range(); }
    const libvgcode::PathVertex& get_gcode_vertex_at(size_t id) const { return m_viewer.get_vertex_at(id); }

    bool is_contained_in_bed() const { return m_contained_in_bed; }
    //BBS: add only gcode mode
    bool is_only_gcode_in_preview() const { return m_only_gcode_in_preview; }

    void set_view_type(libvgcode::EViewType type) {
        m_viewer.set_view_type(type);
    }
    // Multi-colour P5: the benchmark behind EDGESLICER_PREVIEW_MC_BENCH (GLCanvas3D::bench_preview_multicolour)
    // turns the toggle and the Tool view on or off without touching the app config.
    void bench_preview_multicolour(bool on) {
        m_viewer.set_view_type(libvgcode::EViewType::Tool);
        m_preview_multicolour_read = true;
        m_preview_multicolour      = on;
    }
    size_t bench_vertices_count() const { return m_viewer.get_vertices_count(); }
    bool   bench_multicolour_active() const { return m_viewer.is_multicolour_preview_active(); }
    // ORCA (#15769): select a view type in the preview combo box and apply it
    void select_view_type(libvgcode::EViewType type);
    // ORCA: apply the "preview_default_view_type" preference, or the view of the calibration being previewed
    void apply_default_view_type(std::optional<libvgcode::EViewType> calibration_view = std::nullopt);
    // ORCA: stable, locale independent name of a view type, as stored in the application config
    static std::string view_type_to_config_name(libvgcode::EViewType type);
    static bool view_type_from_config_name(const std::string& name, libvgcode::EViewType& type);
    // ORCA: (config value, translated label) pairs for the "preview_default_view_type" preference combo box
    static std::vector<std::pair<std::string, std::string>> default_view_type_choices();
    void reset_visible(libvgcode::EViewType type) {
        if (type == libvgcode::EViewType::FeatureType) {
            auto roles = m_viewer.get_extrusion_roles();
            for (size_t i = 0; i < roles.size(); ++i) {
                auto role = roles[i];
                if (!m_viewer.is_extrusion_role_visible(role)) {
                    m_viewer.toggle_extrusion_role_visibility(role);
                }
            }
        }
    }

    libvgcode::EViewType get_view_type() const { return m_viewer.get_view_type(); }
    // RemoteAccess (phone preview v2): the libvgcode viewer itself, so a phone frame can be coloured,
    // have features hidden and moves shown, and the PC's own choice be put back after rendering.
    libvgcode::Viewer&       get_libvgcode_viewer() { return m_viewer; }
    const libvgcode::Viewer& get_libvgcode_viewer() const { return m_viewer; }

    // ORCA: darken the layers not scrubbed to while using the preview layer slider
    void set_dim_previous_layers(bool value) { m_viewer.set_dim_previous_layers(value); }
    bool is_dim_previous_layers() const { return m_viewer.is_dim_previous_layers(); }
    // ORCA: brightness of those darkened layers, 1.0 = unchanged, 0.0 = black
    void set_dim_previous_layers_brightness(float value) { m_viewer.set_dim_previous_layers_brightness(value); }
    float get_dim_previous_layers_brightness() const { return m_viewer.get_dim_previous_layers_brightness(); }

    void set_layers_z_range(const std::array<unsigned int, 2>& layers_z_range);

    bool is_legend_shown() const { return m_legend_visible && m_legend_enabled; }
    void show_legend(bool show) { m_legend_visible = show; }
    bool is_legend_enabled() const { return m_legend_enabled; }
    void enable_legend(bool enable) { m_legend_enabled = enable; }
    float get_legend_height() { return m_legend_height; }

    void export_toolpaths_to_obj(const char* filename) const;

    size_t get_extruders_count() { return m_extruders_count; }
    void push_combo_style();
    void pop_combo_style();

    void invalidate_legend() { /*TODO: m_legend_resizer.reset();*/ }

#if VGCODE_ENABLE_COG_AND_TOOL_MARKERS
    float get_cog_marker_scale_factor() const { return m_viewer.get_cog_marker_scale_factor(); }
    void set_cog_marker_scale_factor(float factor) { return m_viewer.set_cog_marker_scale_factor(factor); }
#endif // VGCODE_ENABLE_COG_AND_TOOL_MARKERS

private:
    //BBS: always load shell at preview
    //void load_shells(const Print& print);
    void render_toolpaths();
    void render_shells(int canvas_width, int canvas_height);

    //BBS: GUI refactor: add canvas size
    void render_legend(float &legend_height, float edge, float max_height, const Panels &panels);
    // EDGE (#358, #371): the one "Cost" section of every statistics view (current plate, Feature type summary, all
    // plates): the total on one line, a click on [+] unfolds filament per slot (model / support /
    // flush / tower), machine time, the fees of Costs > Project, the total cost, the markup and the
    // selling price. value_x 0 puts the value right after the label. `priced` is `cost` with the
    // fees and markup (CostPricing.hpp), display only.
    void render_cost_section(const CostBreakdown &cost, const PricedCost &priced, const std::string &label, float value_x,
                             float window_padding, bool &expanded, const char *imgui_id) const;
    void render_slider(int canvas_height, const Panels &panels);
};

} // namespace GUI
} // namespace Slic3r

#endif // slic3r_GCodeViewer_hpp_
