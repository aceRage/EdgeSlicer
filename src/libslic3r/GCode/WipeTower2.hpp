// Orca: WipeTower2 for all non bbl printers, support all MMU device and toolchanger

#ifndef WipeTower2_
#define WipeTower2_

#include <cmath>
#include <string>
#include <sstream>
#include <utility>
#include <algorithm>
#include <optional>

#include "libslic3r/Point.hpp"
#include "libslic3r/Polygon.hpp"
#include "WipeTower.hpp"
#include "WipeTowerInterface.hpp"
namespace Slic3r
{

class WipeTowerWriter2;
class PrintRegionConfig;
class ConfigBase;

class WipeTower2
{
public:
    static const std::string never_skip_tag() { return "_GCODE_WIPE_TOWER_NEVER_SKIP_TAG"; }
    // Orca #15144: comment on the wait_for_temp_on_wipe_tower M109 the tower emits. Upstream needs it
    // so its interface-temperature pass in append_tcr2 keeps the M109; EdgeSlicer has no such pass,
    // the tag is kept so the G-code (and tests) identify the wait the same way upstream does.
    static const std::string wait_for_temp_tag() { return "_WAIT_FOR_TEMP_ON_WIPE_TOWER"; }
    // Orca #15144: whether the blocking toolchange temperature wait moves onto the wipe tower.
    // Shared with the defer flag in GCode.cpp append_tcr2 so the deferral and the tower's tagged
    // M109 can never disagree. SEMM runs its own unload/load temperature sequence; the GUI hides
    // the option there but a profile may still carry it set.
    static bool wait_for_temp_enabled(const PrintConfig& config);
    // Edge (U1 tower pre-cool, design 6.2): the filament's precooling target the tower pre-cool may use, or 0 when it
    // cannot act: enable_pre_heating off, ooze prevention off or SEMM, not a tower_precool_printer(), no standby line
    // (idle_temperature and standby_temperature_delta both 0), or no target. Whether the target is below the print
    // temperature is checked at each change.
    static int tower_precool_target(const PrintConfig& config, size_t filament);
    // Edge (tower cool phase 3, tests/design_u1_tower_cool_phase3.md 5.1): the temperature the pre-cool line sets for a
    // tool that is used again, P = max(target, standby), the standby being the filament's idle_temperature or else
    // print temperature + standby_temperature_delta (OozePrevention::standby_temperature() in GCode.cpp); 0 for no target.
    static int tower_precool_temperature(int print_temperature, int target, int idle_temperature, int standby_delta);
    // The computed part of the outgoing tool's dwell on the tower: (print temperature - P) / rate seconds, at most `cap`.
    // 0 when the rate or the cap is 0 or P is not below the print temperature. `needed` gets the uncapped time.
    static float tower_precool_dwell(int print_temperature, int precool_temperature, float cooling_rate, float cap, float* needed = nullptr);
    // The same from the config, for filament `filament` printing at `print_temperature` (the slicing notice, tests).
    static float tower_precool_dwell(const PrintConfig& config, size_t filament, int print_temperature, float* needed = nullptr);
    // hotend_cooling_rate for the tool that prints `filament` (one value per tool, or per extruder variant), 0 if unset.
    static float tower_precool_cooling_rate(const PrintConfig& config, size_t filament);
    // Orca #15035: whether the tower cuts wall openings ("skip points") at the toolchange entries
    // (Edge: wipe_tower_wall_gap, Bambu's prime_tower_skip_points). Shared with the entry routing in
    // GCode.cpp so the router and the tower agree. Edge's cone wall has the gaps too.
    static bool use_gap_wall(const PrintConfig& config);
	static std::pair<double, double> get_wipe_tower_cone_base(double width, double height, double depth, double angle_deg);
	// First-layer outline of a cone-wall tower in tower-local (scaled) coordinates: body box
	// unioned with the cone's base ellipse — the model first_layer_wipe_tower_corners uses,
	// and generate_support_cone_wall stays within it. Brim not included.
	static Polygon cone_base_polygon(double width, double depth, double height, double angle_deg);
	static std::vector<std::vector<float>> extract_wipe_volumes(const PrintConfig& config);
	// Estimated total flush volume of a SEMM print with the given number of filaments,
	// used to reserve wipe tower space before the tower is generated.
	static float estimate_semm_flush_volume(const ConfigBase& config, size_t filaments_cnt);
	// Orca #15149: flush_volumes_matrix with one block per nozzle folded (std::max) into one
	// filaments x filaments block; a single block, or any other shape, comes back as it is.
	static std::vector<float> fold_flush_volumes_matrix(const ConfigBase& config, const std::vector<double>& raw);

    // The rows one tool change takes on the tower, as plan_toolchange() and set_toolchange() plan them and as
    // estimate_footprint() counts them before slicing: ram rows of the outgoing tool, then whole purge rows
    // of the incoming one.
    struct ChangeRows
    {
        float ramming_line_width = 0.f;   // outgoing tool: its line width x its ramming line width multiplicator
        float ramming_volume     = 0.f;   // mm3
        float ramming_step       = 1.f;   // row pitch over the ramming line width
        float ramming_spacing    = 1.f;   // wipe_tower_extra_spacing
        bool  has_ramming        = false;
        float wipe_line_width    = 0.f;   // incoming tool
        float extra_flow         = 1.f;
        float wipe_spacing       = 1.f;   // wipe_planning_spacing() of the layer
        float wipe_volume        = 0.f;   // mm3
    };
    struct ChangeDepth
    {
        float ramming_depth   = 0.f;
        float wiping_depth    = 0.f;
        float first_wipe_line = 0.f;
    };
    // row_width: the tower width less one structure line and two ramming lines.
    static ChangeDepth plan_change_depth(const ChangeRows &rows, float row_width, float layer_height);

    // What the pre-slice estimate knows of a tower without material bands (estimate_wipe_tower_footprint()).
    struct FootprintInput
    {
        struct Filament
        {
            float line_width         = 0.f; // its nozzle x Width_To_Nozzle_Ratio
            float ramming_line_width = 0.f;
            float ramming_volume     = 0.f;
            float ramming_step       = 1.f;
            bool  has_ramming        = false;
            float wipe_volume        = 0.f; // purged after a change to it
        };
        std::vector<Filament> filaments;
        size_t                changes            = 0;   // tool changes of the worst layer
        double                changes_factor     = 1.;  // > 1: mixed layer heights, a tower layer holds several layers' changes
        float                 width              = 0.f; // prime_tower_width
        float                 structure_width    = 0.f; // the tower's own line width (m_perimeter_width)
        float                 extra_flow         = 1.f;
        float                 ramming_spacing    = 1.f; // m_extra_spacing_ramming
        float                 wipe_spacing       = 1.f; // m_extra_spacing_wipe
        float                 first_layer_height = 0.f;
        float                 layer_height       = 0.f;
        float                 height             = 0.f; // tallest object
        bool                  rib_wall           = false;
        bool                  fillet             = false;
        float                 rib_width          = 0.f;
        float                 extra_rib_length   = 0.f;
    };
    // get_footprint_size() of the tower generate() would make: the body, or the box around a rib tower's first-layer
    // wall. Zero when the rows do not fit the width.
    static Vec2f estimate_footprint(const FootprintInput &in);

    // Wipe-tower entry stagger (Snap #934). Slot is (layer*7 + tc*5) % 17 when enabled.
    // The Edge-safe offset is 0 on the first printed tower layer, on local-Z changes
    // (tc_idx_in_normal == size_t(-1)), on tower-interface changes, and on the extra
    // end-of-print layer (final purge rams in place; do not walk the start). Otherwise
    // it is min(slot * line_spacing, max(0, required_depth - ramming_depth - 4 * line_width)).
    static size_t toolchange_entry_stagger_slot(bool enabled, size_t layer_idx, size_t toolchange_idx);
    static float  toolchange_entry_stagger_offset(bool enabled, size_t layer_idx, size_t toolchange_idx, float line_spacing);
    static float  stagger_offset_for(bool     enabled,
                                     size_t   layer_id,
                                     size_t   first_layer_idx,
                                     size_t   tc_idx_in_normal,
                                     bool     is_interface,
                                     float    line_spacing,
                                     float    required_depth,
                                     float    ramming_depth,
                                     float    line_width,
                                     bool     is_final_purge = false);

    
    // Construct ToolChangeResult from current state of WipeTower2 and WipeTowerWriter2.
    // WipeTowerWriter2 is moved from !
    WipeTower::ToolChangeResult construct_tcr(WipeTowerWriter2& writer,
                                   bool priming,
                                   size_t old_tool,
								   bool is_finish) const;

	// x			-- x coordinates of wipe tower in mm ( left bottom corner )
	// y			-- y coordinates of wipe tower in mm ( left bottom corner )
	// width		-- width of wipe tower in mm ( default 60 mm - leave as it is )
	// wipe_area	-- space available for one toolchange in mm
    WipeTower2(const PrintConfig& config,
	          const PrintRegionConfig& default_region_config,
			  int plate_idx, Vec3d plate_origin,
			  const std::vector<std::vector<float>>& wiping_matrix,
			  size_t initial_tool);
    // The tower at wipe_tower_pos (its left front corner, in mm) instead of the plate's wipe_tower_x / wipe_tower_y. The
    // constructor above passes the plate's position here.
    WipeTower2(const PrintConfig& config,
	          const PrintRegionConfig& default_region_config,
			  const Vec2d &wipe_tower_pos, Vec3d plate_origin,
			  const std::vector<std::vector<float>>& wiping_matrix,
			  size_t initial_tool);

	// Set the extruder properties.
    void set_extruder(size_t idx, const PrintConfig& config);

	// Appends into internal structure m_plan containing info about the future wipe tower
	// to be used before building begins. The entries must be added ordered in z.
    void plan_toolchange(float z_par, float layer_height_par, unsigned int old_tool, unsigned int new_tool, float wipe_volume = 0.f);
    void plan_local_z_toolchange(float z_par, float layer_height_par, unsigned int old_tool, unsigned int new_tool, float wipe_volume = 0.f);
    void plan_local_z_reserve(float z_par, float layer_height_par, size_t reserve_slot_count, float wipe_volume = 0.f);

	// Iterates through prepared m_plan, generates ToolChangeResults and appends them to "result"
	void generate(std::vector<std::vector<WipeTower::ToolChangeResult>> &result,
                  std::vector<std::vector<WipeTower::ToolChangeResult>> &local_z_result);

    float get_depth() const { return m_wipe_tower_depth; }
	std::vector<std::pair<float, float>> get_z_and_depth_pairs() const;
    std::vector<std::vector<WipeTower::box_coordinates>> get_local_z_reserve_boxes() const;
    // The brim, or the room tower interface run-ins need when that is wider: what the plate has to
    // keep clear around the tower (see TowerInterface::run_in_reserve()).
    float get_brim_width() const { return std::max(m_wipe_tower_brim_width_real, m_run_in_reserve); }
	float get_wipe_tower_height() const { return m_wipe_tower_height; }
    // Orca #15035 (Edge: applied in the writer, like WipeTower::set_rib_offset()): shift of the whole
    // tower output that puts the rib wall's first-layer bounding box at the configured tower position,
    // so the ribs no longer reach past it to the left and front. Zero unless the rib wall is used.
    // Every move, extrusion, wipe path and park the tower writes already includes it: tower-local
    // coordinates of the body run from the rib offset to rib offset + (width, depth).
    Vec2f get_rib_offset() const { return m_rib_offset; }
    // The box around the first-layer wall that starts at the tower position: the rib footprint for a
    // rib wall, the body otherwise.
    Vec2f get_footprint_size() const;
    // The rib wall's first-layer outline in the shifted tower-local frame (scaled, no brim); empty
    // unless the rib wall is used.
    const Polygon& get_first_layer_wall() const { return m_first_layer_wall; }
    bool  is_rib_wall() const;
    float get_rib_length() const { return m_rib_length; }
    float get_rib_width() const { return m_rib_width; }





	// The extra set_layer used for the end-of-print purge sits one step past m_plan.
	// Without this flag, is_over_tower_height would skip ramming on that last unload.
	void set_final_purge_on_tower(bool v = true) { m_final_purge_on_tower = v; }
	// One-layer towers reset m_num_layer_changes in set_layer (is_first_layer stays true
	// because the iterator cannot advance past the only plan entry), so the height guard
	// never trips. The no-drop final-purge variant sets this so toolchange_Unload skips
	// ramming even then.
	void set_suppress_ramming(bool v = true) { m_suppress_ramming = v; }

	// Edge (consistent layer time PR 5, tests/design_consistent_layer_time.md 6.4 and 8.3): the single-filament time
	// tower on WipeTower2, as WipeTower::set_time_tower() on the Type 1 tower. The plan has a layer at every object layer
	// and no tool change; the tower keeps one depth on every layer, at least the height-based stability minimum (a rib
	// tower is a square of it). Above the first layer a layer prints the wall and `loops` loops inside it (no sparse
	// grid: nothing is ever purged on it), all but the last between the CLT_PACE tags (the G-code stage slows them down
	// to spend the time a layer lacks), the last at the part's outer-wall flow rate from `conditioning` ((print_z,
	// mm3/s), as WipeTower::set_time_tower()). The first layer and the chamfer brim loops are printed as without it.
	// Call before generate().
	void set_time_tower(int loops, std::vector<std::pair<float, float>> conditioning)
	{
		m_time_tower              = true;
		m_time_tower_loops        = std::max(0, loops);
		m_time_tower_conditioning = std::move(conditioning);
		std::sort(m_time_tower_conditioning.begin(), m_time_tower_conditioning.end());
	}
	bool time_tower() const { return m_time_tower; }

	// A tower of "Prime tower per object": see wipe_tower_sparse_layers_skipped(). Call before generate().
	void set_object_tower(const PrintConfig &config);

	// Edge: Type 2 material-category bands (wipe_tower_material_blocks, design
	// tests/design_type2_tower_material_blocks.md). The constructor reads it from the config; every tower (the plate's
	// and each copy's own) then decides from its own plan. Call before generate().
	void set_material_blocks(bool on) { m_material_blocks = on; }
	// Whether generate() laid this tower out in bands (the key on, two or more categories, nothing that falls
	// back to today's plan).
	bool material_blocks_active() const { return m_blocks_active; }
	// For tests: false lays the D3 prism (every band up to the last tool change, first-appearance order) instead of
	// shrinking bands (the D3 follow-up, design section 10). Call before generate().
	void set_material_blocks_shrink(bool on) { m_block_shrink = on; }
	// D7 (owner go 2026-12-01): a banded tower prints its wall, brim and shell fills with one filament where it can
	// (plan_block_wall()). For tests: false keeps the per-layer rule (first_toolchange_to_nonsoluble()). Call before
	// generate().
	void set_material_blocks_one_wall(bool on) { m_block_one_wall = on; }
	// D7, for tests: the tower's wall filament (-1: none, every layer keeps the per-layer rule), and per banded layer the
	// filament that prints the shell (wall, brim, rule 2 fills). Empty when no bands are active.
	int              material_blocks_wall_filament() const { return m_blocks_active ? m_block_wall_tool : -1; }
	std::vector<int> material_blocks_shell_tools() const { return m_blocks_active ? m_block_shell_tool : std::vector<int>(); }
	// One band: its adhesiveness category and its span in tower-local Y before the 180 degree turn and the rib
	// offset (the G-code Y of a move is this Y plus get_rib_offset().y(), on every layer).
	struct MaterialBand { int category = 0; float y_min = 0.f; float y_max = 0.f; };
	std::vector<MaterialBand> material_bands() const;
	// Per planned layer, each band's span as that layer lays it, mapped back through the layer's turn: the
	// spans material_bands() gives, for every layer up to the last tool change. Empty when no bands are active.
	std::vector<std::vector<MaterialBand>> material_bands_per_layer() const;
	// Whether G-code export lays planned layer `idx` of this tower (see plan_layer_laid()); for tests.
	bool material_blocks_layer_laid(size_t idx) const { return plan_layer_laid(idx); }
	// D8, for tests: per planned layer, per tool change (the Local-Z ones first, D6), the filament under the first row the wipe prints (-1: none),
	// whether that row starts slowly (D5), whether the change is a tower interface, and the filaments under the
	// staggered and the unstaggered first row. Empty when no bands are active.
	struct BlockSubstrate { int tool = -1; bool slow = false; bool is_interface = false; int staggered = -1; int flat = -1; };
	std::vector<std::vector<BlockSubstrate>> material_blocks_substrates() const;

	// Copy that reseats m_layer_info / m_active_tool_change into this instance's m_plan.
	WipeTower2(const WipeTower2 &other);
	WipeTower2 &operator=(const WipeTower2 &other);

	// Switch to a next layer.
	void set_layer(
		// Print height of this layer.
		float print_z,
		// Layer height, used to calculate extrusion the rate.
		float layer_height,
		// Maximum number of tool changes on this layer or the layers below.
		size_t max_tool_changes,
		// Is this the first layer of the print? In that case print the brim first. (OBSOLETE)
		bool /*is_first_layer*/,
		// Is this the last layer of the waste tower?
		bool is_last_layer)
	{
		m_z_pos 				= print_z;
		m_layer_height			= layer_height;
		m_depth_traversed  = 0.f;
        m_current_layer_finished = false;

		
        // Advance m_layer_info iterator, making sure we got it right
		while (!m_plan.empty() && m_layer_info->z < print_z - WT_EPSILON && m_layer_info+1 != m_plan.end())
			++m_layer_info;

		//m_current_shape = (! this->is_first_layer() && m_current_shape == SHAPE_NORMAL) ? SHAPE_REVERSED : SHAPE_NORMAL;
        m_current_shape = SHAPE_NORMAL;
		if (this->is_first_layer()) {
            m_num_layer_changes = 0;
            m_num_tool_changes 	= 0;
        } else
            ++ m_num_layer_changes;
		
		// Calculate extrusion flow from desired line width, nozzle diameter, filament diameter and layer_height:
		m_extrusion_flow = extrusion_flow(layer_height);
	}

	// Return the wipe tower position.
	const Vec2f& 		 position() const { return m_wipe_tower_pos; }
	// Return the wipe tower width.
	float     		 width()    const { return m_wipe_tower_width; }
	// The wipe tower is finished, there should be no more tool changes or wipe tower prints.
	bool 	  		 finished() const { return m_max_color_changes == 0; }

	// Returns gcode to prime the nozzles at the front edge of the print bed.
	std::vector<WipeTower::ToolChangeResult> prime(
		// print_z of the first layer.
		float 						first_layer_height, 
		// Extruder indices, in the order to be primed. The last extruder will later print the wipe tower brim, print brim and the object.
		const std::vector<unsigned int> &tools,
		// If true, the last priming are will be the same as the other priming areas, and the rest of the wipe will be performed inside the wipe tower.
		// If false, the last priming are will be large enough to wipe the last extruder sufficiently.
		bool 						last_wipe_inside_wipe_tower);

	// Returns gcode for a toolchange and a final print head position.
	// On the first layer, extrude a brim around the future wipe tower first.
    WipeTower::ToolChangeResult tool_change(size_t new_tool);
    WipeTower::ToolChangeResult local_z_tool_change(size_t new_tool, const WipeTower::box_coordinates& cleaning_box, float wipe_volume);
    void set_current_tool(size_t tool) { m_current_tool = tool; }
    size_t current_tool() const { return m_current_tool; }

	// Fill the unfilled space with a sparse infill.
	// Call this method only if layer_finished() is false.
	WipeTower::ToolChangeResult finish_layer();

	// Is the current layer finished?
	bool 			 layer_finished() const {
        return m_current_layer_finished;
	}

    std::vector<float> get_used_filament() const { return m_used_filament_length; }
    std::vector<std::pair<float, std::vector<float>>> get_used_filament_until_layer() const { return m_used_filament_length_until_layer; }
    int get_number_of_toolchanges() const { return m_num_tool_changes; }

    struct FilamentParameters {
        std::string 	    material = "PLA";
        bool                is_soluble = false;
        bool                is_support = false; // Orca #15035
        int  			    temperature = 0;
        int  			    first_layer_temperature = 0;
        float               loading_speed = 0.f;
        float               loading_speed_start = 0.f;
        float               unloading_speed = 0.f;
        float               unloading_speed_start = 0.f;
        float               delay = 0.f ;

		float               filament_stamping_loading_speed = 0.f;
		float               filament_stamping_distance = 0.f;

        int                 cooling_moves = 0;
        float               cooling_initial_speed = 0.f;
        float               cooling_final_speed = 0.f;
        float               ramming_line_width_multiplicator = 1.f;
        float               ramming_step_multiplicator = 1.f;
        float               max_e_speed = std::numeric_limits<float>::max();
        // Edge: the filament's flow by layer height (empty = none), and max_e_speed held to it.
        AdaptiveFlowTable   flow_table;
        float               max_e_speed_at(float layer_height) const
            { return flow_table.empty() ? max_e_speed : std::min(max_e_speed, float(flow_table.max_flow_at(layer_height)) / filament_area); }
        // Edge: filament_max_print_speed in mm/min, 0 = no limit. Holds the wall, brim and fill, not the purge or ramming.
        float               max_print_feedrate = 0.f;
        float               cap_print_feedrate(float f) const { return max_print_feedrate > 0.f ? std::min(f, max_print_feedrate) : f; }
        std::vector<float>  ramming_speed;
        float               nozzle_diameter = 0.f;
        // Orca #15841: tallest layer this filament's nozzle can lay down; caps the sparse layer combination.
        float               max_layer_height = 0.f;
        float               filament_area;
		bool			    multitool_ramming;
		float               multitool_ramming_time = 0.f;
		float               multitool_ramming_volume = 0.f;
		float               filament_minimal_purge_on_wipe_tower = 0.f;
        float               retract_length;
        float               retract_speed;
        float               retract_min_travel;
        float               flat_iron_area;
        // The filament's own pressure advance, when its profile sets one (enable_pressure_advance).
        bool                pressure_advance_enabled = false;
        float               pressure_advance         = 0.f;
        // Whether the slicer's G-code sets this filament's pressure advance again after a tool change:
        // its profile value, or a pressure advance command in its filament start G-code or in the
        // printer's change filament G-code. Only then may the ram change it.
        bool                pressure_advance_reset = false;
        // Tower interface (TowerInterface::): the filament as the trigger sees it, and its values.
        TowerInterface::FilamentKind kind;
        // Edge (material blocks): WipeTower::adhesiveness_category() of the filament, and the profile's
        // filament_multitool_ramming bit as Print reads it for the final purge.
        int                 category = 0;
        // D7: a flexible filament (TPU, TPE, FLEX by type, or the TPU adhesiveness category), never the tower's wall.
        bool                is_flexible = false;
        bool                multitool_ramming_config = false;
        int                 interface_temperature = 0;
        float               run_in_distance       = 0.f;
        float               extra_prime_length    = 0.f;
        // Edge (U1 tower pre-cool, design 6.2): the filament's "Extruder change" precooling target when the tower
        // pre-cool can act for it (enable_pre_heating, ooze prevention with a standby target, a tower_precool_printer()),
        // else 0; and its travel time after the ram (filament_ramming_travel_time, 0 without a target).
        int                 precool_target      = 0;
        float               precool_travel_time = 0.f;
        // Edge (tower cool phase 3): what sizes the computed dwell: the filament's idle_temperature and the
        // hotend_cooling_rate of its tool (0 without a precooling target).
        int                 precool_idle_temperature = 0;
        float               precool_cooling_rate     = 0.f;
    };

    const std::map<float, Polylines>& get_outer_wall() const { return m_outer_wall; }
    // The wall and the brim loops of every layer that is printed, where the G-code lays them in the tower's frame. The
    // conflict checker reads it; the object brim does not.
    const std::map<float, Polylines>& get_printed_wall() const { return m_printed_wall; }
    // The outermost line on the bed, in the tower's frame: the last brim loop, or the wall without a brim, of the lowest
    // layer that is printed. What the object brims keep to.
    const Polyline& get_bed_outline() const { return m_bed_outline; }

private:
    struct WipeTowerInfo;

	enum wipe_shape // A fill-in direction
	{
		SHAPE_NORMAL = 1,
		SHAPE_REVERSED = -1
	};

    const float Width_To_Nozzle_Ratio = 1.25f; // desired line width (oval) in multiples of nozzle diameter - may not be actually neccessary to adjust
    const float WT_EPSILON            = 1e-3f;
    float filament_area() const {
        return m_filpar[0].filament_area; // all extruders are assumed to have the same filament diameter at this point
    }

	bool   m_change_pressure         = true;
    float  m_change_pressure_value   = 0.0;
    float  m_ramming_width_ratio     = 2.0;
	bool   m_semm               = true; // Are we using a single extruder multimaterial printer?
	bool   m_enable_filament_ramming = true;
	bool   m_is_mk4mmu3         = false;
	std::string m_printer_model;    // Printer model name (e.g., "Snapmaker U1")
    Vec2f  m_wipe_tower_pos; 			// Left front corner of the wipe tower in mm.
	float  m_wipe_tower_width; 			// Width of the wipe tower.
	float  m_wipe_tower_depth 	= 0.f; 	// Depth of the wipe tower
	float  m_wipe_tower_height  = 0.f;
	float  m_wipe_tower_cone_angle = 0.f;
    float  m_wipe_tower_brim_width      = 0.f; 	// Width of brim (mm) from config
    float  m_wipe_tower_brim_width_real = 0.f; 	// Width of brim (mm) after generation
    bool   m_prime_tower_brim_chamfer          = true;   // Enable/disable brim chamfer
    float  m_prime_tower_brim_chamfer_max_width = 4.f;   // Max chamfer width (mm)
	float  m_wipe_tower_rotation_angle = 0.f; // Wipe tower rotation angle in degrees (with respect to x axis)
    float  m_internal_rotation  = 0.f;
	float  m_y_shift			= 0.f;  // y shift passed to writer
	float  m_z_pos 				= 0.f;  // Current Z position.
	float  m_layer_height 		= 0.f; 	// Current layer height.
	size_t m_max_color_changes 	= 0; 	// Maximum number of color changes per layer.
    int    m_old_temperature    = -1;   // To keep track of what was the last temp that we set (so we don't issue the command when not neccessary)
    float  m_travel_speed       = 0.f;
	float  m_infill_speed       = 0.f;
    float  m_wipe_tower_max_purge_speed   = 90.f;
	float  m_perimeter_speed    = 0.f;
    float  m_first_layer_speed  = 0.f;
    // Edge (tower cool phase 3): initial_layer_travel_speed (mm/s), the shuttle's limit on the first layer; the
    // standby_temperature_delta and tower_precool_max_time the computed dwell reads.
    float  m_first_layer_travel_speed = 0.f;
    int    m_standby_temperature_delta = 0;
    float  m_precool_max_time   = 0.f;
    size_t m_first_layer_idx    = size_t(-1);

	int m_wall_type;
    bool   m_used_fillet                  = true;
    bool   m_use_gap_wall                 = true;
    bool   m_stagger_toolchange_start     = false;
    float  m_rib_width                    = 10;
    float  m_extra_rib_length             = 0;
    std::vector<std::vector<Vec2f>> m_wall_skip_points;
    // Tower interface run-in gaps on the layers below an interface, per layer (tower-local).
    std::vector<std::vector<TowerInterface::GapPoint>> m_interface_gap_points;
    TowerInterface::Settings m_interface;
    BoundingBoxf           m_shared_bed;        // printable area every nozzle reaches, plate coordinates
    float                  m_run_in_reserve = 0.f;
    bool                   m_wait_for_temp_on_wipe_tower = false; // Orca #15144
    Polygon                m_bed_polygon;       // Orca #15144: printable_area contour (scaled, plate coordinates)
    float  m_rib_length                   = 0;
    Vec2f  m_rib_offset                   = Vec2f::Zero(); // see get_rib_offset()
    Vec2f  m_rib_footprint                = Vec2f::Zero(); // size of the rib wall's first-layer bounding box
    Polygon m_first_layer_wall;                            // see get_first_layer_wall()
    // Orca #15035: the current toolchange prints no ram, so its box was planned as whole wipe rows that
    // continue the previous block's row lattice, and the wipe fills the box (set by emit_planned_tool_change()).
    bool   m_whole_row_wipe               = false;
    // Edge (U1 tower pre-cool, D5): the current tool change's unload travelled to the tower with no ram (ToolChangeResult::precool_visit).
    bool   m_precool_visit                = false;
    bool   m_wipe_tower_filament_forced   = false; // wipe_tower_filament > 0
    // Edge (consistent layer time PR 5): see set_time_tower().
    bool                                 m_time_tower       = false;
    int                                  m_time_tower_loops = 0;
    std::vector<std::pair<float, float>> m_time_tower_conditioning;
    // The conditioning rate (mm3/s) for the tower layer at m_z_pos, 0 when unknown (WipeTower's rule).
    float time_tower_conditioning_rate() const;
    // Every plan layer at one depth, at least the stability minimum (after each plan_tower()); a rib tower is squared.
    void  apply_time_tower_depth();
    // The time tower's loops inside `wall` (tower-local, scaled), outermost first; fewer when the tower is too small.
    Polygons time_tower_loops(const Polygon &wall) const;

    // Edge: Type 2 material-category bands (see set_material_blocks()). All of this stays at its default, and
    // no code path reads it, unless m_blocks_active.
    bool                            m_material_blocks     = false; // wipe_tower_material_blocks
    bool                            m_blocks_active       = false; // generate() laid the tower out in bands
    bool                            m_block_shrink        = true;  // D3 follow-up: bands drop out above their last use
    std::vector<int>                m_block_categories;            // band order (by last use, then first appearance)
    std::vector<float>              m_block_start;                 // per band, unturned cursor frame
    std::vector<float>              m_block_depth;                 // per band
    float                           m_block_total         = 0.f;   // sum of the band depths (the tower body, the widest layer)
    size_t                          m_block_last_layer    = 0;     // last m_plan index with a tool change (nominal or Local-Z)
    std::vector<size_t>             m_block_last_use;              // per band: the last banded layer that lays it (D3 follow-up)
    std::vector<std::vector<float>> m_block_local_start;           // per banded layer, per band (after the turn)
    std::vector<std::vector<float>> m_block_used;                  // per banded layer, per band
    std::vector<bool>               m_block_layer_turned;          // per banded layer
    std::vector<float>              m_block_layer_depth;           // per banded layer: its live bands' depth (m_block_total unshrunk)
    std::vector<float>              m_block_layer_shift;           // per banded layer: its m_y_shift (0 unshrunk)
    float                           m_block_rib_floor     = 0.f;   // F1: rib towers lay no layer shallower than this
    bool                            m_slow_first_wipe_row = false; // D5: this wipe's first row lands on another material
    // PR 2: the band the end-of-print unload (tool_change(-1)) rams into: the last filament's, -1 for none (the tower
    // has layers above its last tool change, so the unload keeps today's place).
    int                             m_block_final_band    = -1;
    // D7: the one wall filament (-1: none qualifies), and per banded layer the nominal change after which the shell is
    // laid (first_toolchange_to_nonsoluble()'s convention: -1 in front of the first nominal change) and its filament.
    bool                            m_block_one_wall      = true;
    int                             m_block_wall_tool     = -1;
    std::vector<int>                m_block_shell_idx;
    std::vector<int>                m_block_shell_tool;

    bool   m_enable_arc_fitting           = false;
    std::map<float, Polylines> m_outer_wall; // for wipe tower out wall and brim
    std::map<float, Polylines> m_printed_wall; // see get_printed_wall()
    Polyline                   m_bed_outline;  // see get_bed_outline()

	// G-code generator parameters.
    float           m_cooling_tube_retraction   = 0.f;
    float           m_cooling_tube_length       = 0.f;
    float           m_parking_pos_retraction    = 0.f;
    float           m_extra_loading_move        = 0.f;
    float           m_bridging                  = 0.f;
    bool            m_sparse_layers_skipped     = false;
    bool            m_sparse_layers_combined    = false;
    bool            m_set_extruder_trimpot      = false;
    bool            m_adhesion                  = true;
    GCodeFlavor     m_gcode_flavor;
    bool            m_use_firmware_retraction   = false;

    // Bed properties
    enum {
        RectangularBed,
        CircularBed,
        CustomBed
    } m_bed_shape;
    float m_bed_width; // width of the bed bounding box
    Vec2f m_bed_bottom_left; // bottom-left corner coordinates (for rectangular beds)

	float m_perimeter_width = 0.4f * Width_To_Nozzle_Ratio; // Width of an extrusion line, also a perimeter spacing for 100% infill.
	float m_extrusion_flow = 0.038f; //0.029f;// Extrusion flow is derived from m_perimeter_width, layer height and filament diameter.

	// Extruder specific parameters.
    std::vector<FilamentParameters> m_filpar;

	// State of the wipe tower generator.
	unsigned int m_num_layer_changes = 0; // Layer change counter for the output statistics.
	unsigned int m_num_tool_changes  = 0; // Tool change change counter for the output statistics.

	// A fill-in direction (positive Y, negative Y) alternates with each layer.
	wipe_shape   	m_current_shape = SHAPE_NORMAL;
    size_t 	m_current_tool  = 0;
    const std::vector<std::vector<float>> wipe_volumes;

	float           m_depth_traversed = 0.f; // Current y position at the wipe tower.
    bool            m_current_layer_finished = false;
    bool            m_final_purge_on_tower = false;
    bool            m_suppress_ramming     = false;
	bool 			m_left_to_right   = true;
	float			m_extra_flow      = 1.f;
	float			m_extra_spacing_wipe    = 1.f;
	float			m_extra_spacing_ramming = 1.f;
    float           m_local_z_wipe_tower_purge_lines = 3.f;

    bool is_first_layer() const { return size_t(m_layer_info - m_plan.begin()) == m_first_layer_idx; }
    // Whether toolchange_Unload() rams this (old) tool out (Orca #15035: the planner reserves ramming
    // rows on exactly this condition).
    bool tool_ramming_enabled(size_t tool) const { return (m_semm && m_enable_filament_ramming) || m_filpar[tool].multitool_ramming; }

    // Orca #12491: row spacing the wipe-depth planning must assume. toolchange_Wipe() advances the purge
    // rows by m_extra_flow * m_perimeter_width on the first layer and by m_extra_spacing_wipe * m_perimeter_width
    // on every later one, so the reserved depth has to use the same factor or the first-layer rows leave gaps.
    float wipe_planning_spacing(bool first_layer) const { return first_layer ? m_extra_flow : m_extra_spacing_wipe; }

	// Calculates extrusion flow needed to produce required line width for given layer height
	float extrusion_flow(float layer_height = -1.f) const	// negative layer_height - return current m_extrusion_flow
	{
		if ( layer_height < 0 )
			return m_extrusion_flow;
		return layer_height * ( m_perimeter_width - layer_height * (1.f-float(M_PI)/4.f)) / filament_area();
	}

    // Mixed nozzle diameters (per-nozzle P2), FOrca 0b1f80cd22 (AGPL-3.0): the line width a tool lays
    // its own tower lines at (ramming by the outgoing tool, the wipe by the incoming one), its nozzle x
    // Width_To_Nozzle_Ratio. m_perimeter_width stays the tower's structure width (footprint, box walls,
    // brim, sparse fill, finish layer). With uniform nozzles both are the same float, computed by the same
    // expression, so every tower is unchanged.
    float tool_line_width(size_t tool) const
    {
        if (tool < m_filpar.size() && m_filpar[tool].nozzle_diameter > 0.f)
            return m_filpar[tool].nozzle_diameter * Width_To_Nozzle_Ratio;
        return m_perimeter_width;
    }
    // The extrusion flow of tool's line width at the current layer height; exactly m_extrusion_flow when
    // the tool's width is the structure width.
    float tool_extrusion_flow(size_t tool) const
    {
        const float w = tool_line_width(tool);
        if (w == m_perimeter_width)
            return m_extrusion_flow;
        return m_layer_height * (w - m_layer_height * (1.f - float(M_PI) / 4.f)) / filament_area();
    }


	// Calculates depth for all layers and propagates them downwards
	void plan_tower();

    // Goes through m_plan, calculates border and finish_layer extrusions and subtracts them from last wipe
    void save_on_last_wipe();

    // to store information about tool changes for a given layer
	struct WipeTowerInfo{
		struct ToolChange {
            size_t old_tool;
            size_t new_tool;
			float required_depth;
            float ramming_depth;
            float first_wipe_line;
            float wipe_volume;
			float wipe_volume_total;
            // Tower interface: whether the trigger picks this change, and where its run-in crosses
            // the outer wall (tower-local; x is 0 or the tower width). Set by plan_interfaces().
            bool  is_interface = false;
            bool  run_in    = false;
            Vec2f run_in_cross = Vec2f::Zero();
            // Edge (material blocks, set by plan_material_blocks()): a change between categories with a ram
            // rams into the old filament's band and wipes on fresh rows (block_wipe_depth) in the new one's.
            // The cursors are this layer's m_depth_traversed for the box (ram) and the wipe.
            bool  block_split      = false;
            float block_wipe_depth = 0.f;
            float block_ram_y      = 0.f;
            float block_wipe_y     = 0.f;
            // Edge (material blocks, D8; set by plan_block_substrates(), settled by plan_interfaces()): the filament under
            // the wipe's first row, as the last laid layer left that spot of the band (-1: nothing laid there yet). The
            // row is staggered (wipe_tower_stagger_toolchange_start) unless the change is an interface, so both are kept:
            // the interface trigger reads the staggered row, the one a change that is no interface prints; an interface
            // prints the unstaggered row. block_substrate_tool is the row the change prints, and block_slow_first_row
            // whether that row lies on another category (D5).
            int   block_substrate_staggered = -1;
            int   block_substrate_flat      = -1;
            int   block_substrate_tool      = -1;
            bool  block_slow_first_row      = false;
            ToolChange(size_t old, size_t newtool, float depth=0.f, float ramming_depth=0.f, float fwl=0.f, float wv=0.f)
            : old_tool{old}, new_tool{newtool}, required_depth{depth}, ramming_depth{ramming_depth}, first_wipe_line{fwl}, wipe_volume{wv}, wipe_volume_total{wv} {}
		};
		float z;		// z position of the layer
		float height;	// layer height
		float depth;	// depth of the layer based on all layers above
		// Orca #15841: folded into a later, thicker layer, so this one prints nothing at all.
		bool  combined_away{false};
        float normal_toolchanges_depth() const { float sum = 0.f; for (const auto &a : tool_changes) sum += a.required_depth; return sum; }
        float local_z_toolchanges_depth() const { float sum = 0.f; for (const auto &a : local_z_tool_changes) sum += a.required_depth; return sum; }
		float toolchanges_depth() const { return normal_toolchanges_depth() + local_z_toolchanges_depth(); }
        float local_z_reserve_slot_depth { 0.f };
        size_t local_z_reserve_slot_count { 0 };
        float local_z_reserve_depth() const { return local_z_reserve_slot_depth * float(local_z_reserve_slot_count); }
        float planned_depth() const { return toolchanges_depth() + local_z_reserve_depth(); }

		std::vector<ToolChange> tool_changes;
        std::vector<ToolChange> local_z_tool_changes;

		WipeTowerInfo(float z_par, float layer_height_par)
			: z{z_par}, height{layer_height_par}, depth{0} {}
	};

	std::vector<WipeTowerInfo> m_plan; 	// Stores information about all layers and toolchanges for the future wipe tower (filled by plan_toolchange(...))
	std::vector<WipeTowerInfo>::iterator m_layer_info = m_plan.end();
    const WipeTowerInfo::ToolChange     *m_active_tool_change = nullptr;
    // Mixed nozzle diameters (per-nozzle P2): the incoming tool of a local-Z tool change, which has no
    // m_active_tool_change, so toolchange_Unload() aligns the wipe with that tool's width. -1 = none.
    int                                  m_local_z_new_tool = -1;

	// This sums height of all extruded layers, not counting the layers which
	// will be later removed when the "no_sparse_layers" is used.
	float m_current_height = 0.f;

    // Stores information about used filament length per extruder:
    std::vector<float> m_used_filament_length;
	std::vector<std::pair<float, std::vector<float>>> m_used_filament_length_until_layer;

    // Index of the toolchange whose new filament prints the layer's shell (sparse infill, wall, brim):
    // the first to a non-soluble, non-support filament; -1 for the incoming filament. See the .cpp.
    int first_toolchange_to_nonsoluble(
            const std::vector<WipeTowerInfo::ToolChange>& tool_changes) const;
    bool layer_has_soluble_toolchange(const WipeTowerInfo &layer) const;
    float cumulative_toolchange_depth_before(const WipeTowerInfo::ToolChange *tool_change) const;
    float stagger_offset_for(size_t layer_id, const WipeTowerInfo::ToolChange &tc, size_t tc_idx_in_normal) const;
    WipeTower::ToolChangeResult emit_planned_tool_change(const WipeTowerInfo::ToolChange *tool_change);

    // Edge (U1 tower pre-cool): the no-extrusion travel after the ram (see the .cpp).
    void precool_travel_moves(WipeTowerWriter2& writer, float xl, float xr, float seconds, float max_speed) const;
    // Edge (tower cool phase 3, D7): whether the tower plan changes back to `tool` after the current tool change.
    bool tool_used_after_active_change(size_t tool) const;

	void toolchange_Unload(
		WipeTowerWriter2 &writer,
		const WipeTower::box_coordinates  &cleaning_box,
		const std::string&	 	current_material,
		const int 				old_temperature,
		const int 				new_temperature,
		bool                tower_precool = false); // Edge: a real tool change, where the tower pre-cool may act

    // Orca #15144: wait_for_temp > 0 with wait_for_temp_on_wipe_tower on blocks for that temperature
    // here (the Tn was issued without a wait): parked beside the tower when wait_beside_tower,
    // otherwise in place (priming lines, Local-Z reserve slots).
    void toolchange_Change(WipeTowerWriter2 &writer, const size_t new_tool,
        const std::string& new_material, const int wait_for_temp = 0, const bool wait_beside_tower = false);
    // Orca #15144: tower-local X of the heat-up park beside the tower, or nullopt to wait in place.
    std::optional<float> wait_for_temp_park_x(const WipeTowerWriter2 &writer);
    // Orca #15144: the tagged blocking wait for `temperature`.
    void wait_for_temp_on_tower(WipeTowerWriter2 &writer, int temperature) const;

	void toolchange_Load(
		WipeTowerWriter2 &writer,
		const WipeTower::box_coordinates  &cleaning_box);

	void toolchange_Wipe(
		WipeTowerWriter2 &writer,
		const WipeTower::box_coordinates  &cleaning_box,
		float wipe_volume);

    Polygon generate_support_rib_wall(WipeTowerWriter2&                 writer,
                                      const WipeTower::box_coordinates& wt_box,
                                      double                 feedrate,
                                      bool                   first_layer,
                                      bool                   rib_wall,
                                      bool                   extrude_perimeter,
                                      const std::vector<Vec2f>&         skip_points,
                                      const std::vector<TowerInterface::GapPoint>& interface_gaps = {});

    void get_all_wall_skip_points();
    // Tower interface: marks the interface tool changes and sets the run-in reserve.
    void plan_interfaces();
    // Run-in gaps of the current layer from interfaces above it (empty for most layers).
    std::vector<TowerInterface::GapPoint> interface_gaps_of_layer() const;
    // The legacy gap points (each on the side it is on) followed by the interface ones.
    std::vector<TowerInterface::GapPoint> combined_gaps(const std::vector<Vec2f> &skip_points,
                                                        const std::vector<TowerInterface::GapPoint> &interface_gaps) const;
    // Tower interface steps around a purge; the writer stands at the start of the purge.
    void interface_before_wipe(WipeTowerWriter2 &writer, const WipeTowerInfo::ToolChange &tool_change);
    void interface_after_wipe(WipeTowerWriter2 &writer, const WipeTowerInfo::ToolChange &tool_change);
    // Retrieve pre-computed gap points for a specific layer. Returns empty if layer_id out of bounds.
    std::vector<Vec2f> get_wall_skip_points(size_t layer_id);
    // Predict nozzle X after toolchange_Unload ramming, matching its xl/xr and do_ramming logic.
    // old_tool: extruder index of the filament being unloaded
    float predict_ramming_end_x(int old_tool, float layer_height) const;

    Polygon generate_support_cone_wall(
        WipeTowerWriter2& writer, 
		const WipeTower::box_coordinates& wt_box, 
		double feedrate, 
		bool infill_cone, 
		float spacing,
		const std::vector<Vec2f>& skip_points = {},
		const std::vector<TowerInterface::GapPoint>& interface_gaps = {});

    // The rib wall's geometry on one layer.
    struct RibShape
    {
        float width = 0.f, depth = 0.f; // of the tower body
        float rib_width = 0.f, rib_length = 0.f;
        float z = 0.f, height = 0.f;    // the ribs shorten linearly from z = 0 to nothing at height
        float y_shift = 0.f;
        bool  fillet = false;
    };
    RibShape       rib_shape() const;
    static Polygon rib_polygon(const RibShape& shape, const WipeTower::box_coordinates& wt_box);
    static Polygon wall_polygon(const RibShape& shape, const WipeTower::box_coordinates& wt_box, bool rib_wall);
    // The rib length of a tower with this body: its diagonal, or longer below the height-based stability minimum
    // (stabilize), plus the extra length.
    static float   planned_rib_length(float width, float depth, float height, float extra_rib_length, bool stabilize);

    Polygon generate_rib_polygon(const WipeTower::box_coordinates& wt_box);
    // The wall generate_support_rib_wall() prints for this box before any gap is cut: the rib or
    // rectangle polygon, rounded and united with the box when the fillet is on.
    Polygon support_rib_wall_polygon(const WipeTower::box_coordinates& wt_box, bool rib_wall);
    // Orca #15035: measures the first printed layer's rib wall and sets m_rib_offset,
    // m_rib_footprint and m_first_layer_wall from it (same state generate() sets for that layer).
    void set_rib_offset();

    WipeTowerInfo::ToolChange set_toolchange(int old_tool, int new_tool, float layer_height, float wipe_volume, bool first_layer = false);

    // Edge material blocks. The activation rule of the design (2.1 plus the PR 1 fallbacks); logs why not.
    bool material_blocks_wanted() const;
    // Runs the band planner over m_plan (after plan_tower()), stores the bands and each change's cursors,
    // and sets every layer up to the last tool change to the full band depth (the prism, D3).
    void plan_material_blocks();
    // D7: picks m_block_wall_tool and each banded layer's shell position (m_block_shell_idx). See the .cpp.
    void plan_block_wall();
    // The nominal change of banded plan layer `li` after which the shell is laid (-1: in front of the first one).
    int block_shell_index(size_t li) const;
    // D3 follow-up: whether band `band` is laid on plan layer `layer_idx` (bands drop out above their last use).
    bool block_band_live(size_t layer_idx, size_t band) const;
    // D3 follow-up: whether some band drops out below the last tool change (otherwise the tower is the prism).
    bool block_shrunk() const;
    // D3 follow-up: m_y_shift of plan layer `layer_idx` of depth `depth` on a banded tower. A banded layer is placed so its
    // live bands keep their spans; a layer above the last tool change is centred on the last banded layer's footprint (the
    // plain tower's centring, about the narrowed top). nullopt: keep the plain tower's rule.
    std::optional<float> block_layer_y_shift(size_t layer_idx, float depth) const;
    // One band's leftover on the current layer, to be filled (finish_layer_bands()).
    struct BandFill
    {
        WipeTower::box_coordinates box;
        bool                       solid;
    };
    // The band leftover of `band` on plan layer `layer_idx`, as a fill box in the writer's local frame; height
    // <= 0 when there is nothing to fill.
    WipeTower::box_coordinates band_fill_box(size_t layer_idx, size_t band) const;
    // The current tool fills `fills`; with_shell also lays the wall and the brim and closes the layer, as
    // finish_layer() does (which this is with the single sparse region replaced by the band fills).
    WipeTower::ToolChangeResult finish_layer_bands(const std::vector<BandFill> &fills, bool with_shell);
    // finish_layer() (band_fills null: today's single region) and finish_layer_bands().
    WipeTower::ToolChangeResult finish_layer_impl(const std::vector<BandFill> *band_fills, bool with_shell);
    // The fill of one region (finish_layer()'s inner perimeter and sparse or solid grid).
    void fill_region(WipeTowerWriter2 &writer, const WipeTower::box_coordinates &fill_box, float feedrate, bool first_layer,
                     bool solid_infill);
    // Writer-local Y of the first wipe row of a banded change laid as whole rows (a split change's wipe, or a change
    // whose old filament does not ram): the bead's lower edge half a perimeter width above the cursor, as a ram
    // row's, so every banded box keeps its beads in [cursor + pw/2, top + pw/2] and the mirror keeps them in place.
    float banded_first_wipe_row_y(const WipeTowerInfo::ToolChange &tc, bool first_layer) const;
    // The band of `tool`'s category.
    size_t block_band_of_tool(size_t tool) const;
    // D5: whether tc's printed first row (block_substrate_tool) lies on another category than its own band's.
    bool block_substrate_foreign(const WipeTowerInfo::ToolChange &tc) const;
    // Fill rules 1 and 2 (design 2.4) on a banded layer whose first change starts with `t0` loaded: per band, the index
    // of the change after whose wipe the band's own category fills its leftover, -1 while t0 is loaded at the start of
    // the layer, -2 when the shell filament fills it (rule 2).
    std::vector<int> band_fill_after(const std::vector<WipeTowerInfo::ToolChange> &changes, size_t t0) const;
    // D8: what each banded change's wipe lands on. Walks the laid banded layers in order, keeps per band what the last
    // laid layer left on top of each spot (in the unturned band frame, so laid layers of the same turn line up), and
    // sets every change's block_substrate_tool and block_slow_first_row. Runs before plan_interfaces(), which reads them.
    void plan_block_substrates();
    // generate()'s per-layer step on a banded layer: the Local-Z changes' results (D6) go to local_z_layer_result.
    void generate_banded_layer(std::vector<WipeTower::ToolChangeResult> &layer_result,
                               std::vector<WipeTower::ToolChangeResult> &local_z_layer_result);
    // D6: a banded layer's changes in the order the tower lays them: the Local-Z ones, then the nominal ones. Pointers
    // into the layer, or a copy of the list.
    static std::vector<WipeTowerInfo::ToolChange *> banded_changes(WipeTowerInfo &layer);
    static std::vector<WipeTowerInfo::ToolChange>   banded_change_list(const WipeTowerInfo &layer);
    // PR 2: whether plan layer `idx` is laid at all: not folded into a later layer (sparse layer combination) and, with
    // no sparse layers, one with a tool change (the plan's first layer included).
    bool plan_layer_laid(size_t idx) const;
    // PR 2: the depth the old filament's ram rows take (plan_toolchange()'s arithmetic), 0 when it does not ram.
    float ramming_depth_of(size_t tool, float layer_height) const;
    // PR 2: whether the end-of-print unload rams `tool` (Print::_make_wipe_tower()'s need_final_purge && will_ram, as far
    // as the tower knows it: the drop variant).
    bool final_purge_rams(size_t tool) const;

    void copy_assign_from(const WipeTower2 &other);
    friend void reseat_wipe_tower2_iterators(WipeTower2 &dst, const WipeTower2 &src);
};




} // namespace Slic3r

#endif // slic3r_GCode_WipeTower_hpp_ 
