#ifndef slic3r_SupportParameters_hpp_
#define slic3r_SupportParameters_hpp_

#include <algorithm>
#include <boost/log/trivial.hpp>
#include "../libslic3r.h"
#include "../Flow.hpp"
#include "../PrintConfig.hpp"

namespace Slic3r {

inline int number_of_support_interface_bottom_layers(const PrintObjectConfig& object_config)
{
    return object_config.support_interface_bottom_layers.value < 0 ?
        object_config.support_interface_top_layers.value :
        object_config.support_interface_bottom_layers.value;
}

struct SupportParameters {
    SupportParameters() = delete;
    // Ultra (support groups, plan 2026-09-02 Stage 3 3.3): the parameters are derived from a
    // PrintObjectConfig. A support GROUP is exactly that - the object's config with the part-level
    // support overrides of one group applied - so the generator needs a form that takes the config
    // rather than reading object.config() itself. This delegating constructor keeps every one of
    // the existing call sites byte-identical; only the group loop passes a different config.
    SupportParameters(const PrintObject& object) : SupportParameters(object, object.config()) {}
    SupportParameters(const PrintObject& object, const PrintObjectConfig& object_config)
    {
        const PrintConfig& print_config = object.print()->config();
        const SlicingParameters& slicing_params = object.slicing_parameters();

        this->zero_gap_interface_top = slicing_params.zero_gap_interface_top;
        this->zero_gap_interface_bottom = slicing_params.zero_gap_interface_bottom;
        const bool soluble_interface_non_soluble_base =
            // Interface extruder soluble.
            object_config.support_interface_filament.value > 0 && print_config.filament_soluble.get_at(object_config.support_interface_filament.value - 1) &&
            // Base extruder: Either "print with active extruder" not soluble.
            (object_config.support_filament.value == 0 || ! print_config.filament_soluble.get_at(object_config.support_filament.value - 1));
        const bool non_soluble_base_top = this->zero_gap_interface_top && soluble_interface_non_soluble_base;
        const bool non_soluble_base_bottom = this->zero_gap_interface_bottom && soluble_interface_non_soluble_base;

	    {
	        this->num_top_interface_layers    = std::max(0, object_config.support_interface_top_layers.value);
	        this->num_bottom_interface_layers = std::max(0, number_of_support_interface_bottom_layers(object_config));
	        this->has_top_contacts              = num_top_interface_layers    > 0;
	        this->has_bottom_contacts           = num_bottom_interface_layers > 0;
            // BBS: if support interface and support base do not use the same filament, add a base layer to improve their adhesion
            // Note: support materials (such as Supp.W) can't be used as support base now, so support interface and base are still using different filaments even if
            // support_filament==0
            bool different_support_interface_filament = object_config.support_interface_filament != 0 &&
                                                       object_config.support_interface_filament != object_config.support_filament;
 
            if (non_soluble_base_top) { // ORCA: Try to support soluble dense interfaces with non-soluble dense interfaces.
                this->num_top_base_interface_layers = size_t(std::min(int(num_top_interface_layers) / 2, 2));
            } else {
                // Keep at least one configured layer on the interface filament.
                this->num_top_base_interface_layers = different_support_interface_filament && num_top_interface_layers > 1 ? 1 : 0;
                this->adhesion_base_interface_top = this->num_top_base_interface_layers > 0;
            }

            if (non_soluble_base_bottom) { // ORCA: Try to support soluble dense interfaces with non-soluble dense interfaces.
                this->num_bottom_base_interface_layers = size_t(std::min(int(num_bottom_interface_layers) / 2, 2));
            } else {
                // Keep at least one configured layer on the interface filament.
                this->num_bottom_base_interface_layers = different_support_interface_filament && num_bottom_interface_layers > 1 ? 1 : 0;
                this->adhesion_base_interface_bottom = this->num_bottom_base_interface_layers > 0;
            }
	    }
        this->first_layer_flow = Slic3r::support_material_1st_layer_flow(&object, object_config, float(slicing_params.first_print_layer_height));
        this->support_material_flow = Slic3r::support_material_flow(&object, object_config, float(slicing_params.layer_height));
        this->support_material_interface_flow = Slic3r::support_material_interface_flow(&object, object_config, float(slicing_params.layer_height));
        // The width option support_material_flow() / support_material_interface_flow() resolve, kept for the
        // *_for_nozzle() flows below (mixed nozzle diameters, AdaptiveLayerMerge step 4).
        this->support_base_width = (object_config.support_line_width.value > 0) ? object_config.support_line_width : object_config.line_width;
        // Mixed nozzle diameters: the support width of each filament's nozzle (its per-nozzle process), and the nozzle
        // the plate width above is for, so a slab the merge plan pins to another nozzle prints at that nozzle's width.
        {
            const PrintConfig &pc = object.print()->config();
            // Without per-nozzle widths the plate width is the plate process's, and a mixed plate runs the process of its
            // finest nozzle (NozzleToolProcess PlateProcess).
            this->support_width_nozzle = min_physical_nozzle_diameter(pc);
            // nozzle_support_line_width holds one width per filament (its nozzle's process); filaments past its end keep
            // the plate width.
            const std::vector<FloatOrPercent> &widths = object_config.nozzle_support_line_width.values;
            this->support_width_per_filament.clear();
            for (const FloatOrPercent &w : widths)
                this->support_width_per_filament.emplace_back(w.value, w.percent);
        }
    	this->raft_interface_flow                = support_material_interface_flow;

        this->ironing = object_config.support_ironing;
        this->ironing_flow = support_material_interface_flow.with_height(support_material_interface_flow.height() * 0.01 * object_config.support_ironing_flow.value);
        this->ironing_spacing = float(std::max(IRONING_SPACING_MIN, object_config.support_ironing_spacing.value));
        this->ironing_pattern = object_config.support_ironing_pattern;
        // Bambu Studio 2.9.1 (SupportParameters.hpp:185, 187).
        this->ironing_inset     = float(std::max(0., object_config.support_ironing_inset.value));
        this->ironing_direction = float(object_config.support_ironing_direction.value * M_PI / 180.);

        // Calculate a minimum support layer height as a minimum over all extruders, but not smaller than 10um.
        this->support_layer_height_min = scaled<coord_t>(0.01);
        for (auto lh : print_config.min_layer_height.values)
            this->support_layer_height_min = std::min(this->support_layer_height_min, std::max(0.01, lh));
        for (auto layer : object.layers())
            this->support_layer_height_min = std::min(this->support_layer_height_min, std::max(0.01, layer->height));
        
        if (this->num_top_interface_layers == 0 && this->num_bottom_interface_layers == 0) {
            // No interface layers allowed, print everything with the base support pattern.
            this->support_material_interface_flow = this->support_material_flow;
        }
        
        // Evaluate the XY gap between the object outer perimeters and the support structures.
        // Evaluate the XY gap between the object outer perimeters and the support structures.
        coordf_t external_perimeter_width = 0.;
        coordf_t bridge_flow_ratio = 0;
        for (size_t region_id = 0; region_id < object.num_printing_regions(); ++ region_id) {
            const PrintRegion &region = object.printing_region(region_id);
            external_perimeter_width = std::max(external_perimeter_width, coordf_t(region.flow(object, frExternalPerimeter, slicing_params.layer_height).width()));
            bridge_flow_ratio += region.config().bridge_flow;
        }
        // BBS port: with Z-overrides-X/Y, cap the xy gap at the top z distance so
        // supports still appear directly beneath overhangs.
        this->gap_xy = !print_config.top_z_overrides_xy_distance ?
                           object_config.support_object_xy_distance.value :
                           std::min(object_config.support_object_xy_distance.value, std::max(0.2, object_config.support_top_z_distance.value));
        this->gap_xy_first_layer = object_config.support_object_first_layer_gap.value;
        bridge_flow_ratio /= object.num_printing_regions();

        this->support_material_bottom_interface_flow = this->zero_gap_interface_bottom || !object_config.thick_bridges ?
            this->support_material_interface_flow.with_flow_ratio(bridge_flow_ratio) :
            Flow::bridging_flow(bridge_flow_ratio * this->support_material_interface_flow.nozzle_diameter(), this->support_material_interface_flow.nozzle_diameter());
        
        this->can_merge_support_regions = object_config.support_filament.value == object_config.support_interface_filament.value;
        if (!this->can_merge_support_regions && (object_config.support_filament.value == 0 || object_config.support_interface_filament.value == 0)) {
            // One of the support extruders is of "don't care" type.
            auto object_extruders = object.object_extruders();
            if (object_extruders.size() == 1 &&
                *object_extruders.begin() == std::max<unsigned int>(object_config.support_filament.value, object_config.support_interface_filament.value))
                // Object is printed with the same extruder as the support.
                this->can_merge_support_regions = true;
        }


        this->base_angle = Geometry::deg2rad(float(object_config.support_angle.value));
        this->interface_angle = Geometry::deg2rad(float(object_config.support_angle.value + 90.));
        // ORCA: split top/bottom interface spacing and density, and force solid top when ironing.
        this->top_interface_spacing = (this->ironing ? 0 : object_config.support_interface_spacing.value) + this->support_material_interface_flow.spacing();
        this->top_interface_density = std::min(1., this->support_material_interface_flow.spacing() / this->top_interface_spacing);
        // ORCA: bottom interface spacing/density separated from top settings.
        this->bottom_interface_spacing = object_config.support_bottom_interface_spacing.value + this->support_material_interface_flow.spacing();
        this->bottom_interface_density = std::min(1., this->support_material_interface_flow.spacing() / this->bottom_interface_spacing);
        // ORCA: force solid raft interface when ironing (top spacing).
        double raft_interface_spacing = (this->ironing ? 0 : object_config.support_interface_spacing.value) + this->raft_interface_flow.spacing();
        this->raft_interface_density = std::min(1., this->raft_interface_flow.spacing() / raft_interface_spacing);
        this->support_spacing = object_config.support_base_pattern_spacing.value + this->support_material_flow.spacing();
        this->support_density = std::min(1., this->support_material_flow.spacing() / this->support_spacing);
        this->top_interface_gap    = this->ironing ? 0. : object_config.support_interface_spacing.value;
        this->bottom_interface_gap = object_config.support_bottom_interface_spacing.value;
        this->support_base_gap     = object_config.support_base_pattern_spacing.value;
        if (this->num_top_interface_layers == 0) {
            // No top interface layers allowed; keep unused top interface parameters aligned with base support.
            this->top_interface_spacing = this->support_spacing;
            this->top_interface_density = this->support_density;
        }

        SupportMaterialPattern  support_pattern = object_config.support_base_pattern;
        this->with_sheath = object_config.tree_support_wall_count > 0;
        this->base_fill_pattern =
            support_pattern == smpHoneycomb ? ipHoneycomb :
            this->support_density > 0.95 || this->with_sheath ? ipRectilinear : ipSupportBase;
        this->interface_fill_pattern = (this->top_interface_density > 0.95 ? ipRectilinear : ipSupportBase);
        this->raft_interface_fill_pattern = this->raft_interface_density > 0.95 ? ipRectilinear : ipSupportBase;
        const coordf_t contact_interface_density = this->num_top_interface_layers > 0 ?
            this->top_interface_density : this->bottom_interface_density;
        const bool zero_gap_contact_interface = this->num_top_interface_layers > 0 ?
            this->zero_gap_interface_top : this->zero_gap_interface_bottom;
        if (object_config.support_interface_pattern == smipGrid)
            this->contact_fill_pattern = ipGrid;
        else if (object_config.support_interface_pattern == smipRectilinearInterlaced)
            this->contact_fill_pattern = ipRectilinear;
        else if (object_config.support_interface_pattern == smipSpiralInset)
            this->contact_fill_pattern = ipSpiralInset;
        else
            this->contact_fill_pattern =
            (object_config.support_interface_pattern == smipAuto && zero_gap_contact_interface) ||
            object_config.support_interface_pattern == smipConcentric ?
            ipConcentric :
            (contact_interface_density > 0.95 ? ipRectilinear : ipSupportBase);

        this->raft_angle_1st_layer  = 0.f;
        this->raft_angle_base       = 0.f;
        this->raft_angle_interface  = 0.f;
        if (slicing_params.base_raft_layers > 1) {
            assert(slicing_params.raft_layers() >= 4);
            // There are all raft layer types (1st layer, base, interface & contact layers) available.
            this->raft_angle_1st_layer  = this->interface_angle;
            this->raft_angle_base       = this->base_angle;
            this->raft_angle_interface  = this->interface_angle;
            if ((slicing_params.interface_raft_layers & 1) == 0)
                // Allign the 1st raft interface layer so that the object 1st layer is hatched perpendicularly to the raft contact interface.
                this->raft_angle_interface += float(0.5 * M_PI);
        } else if (slicing_params.base_raft_layers == 1 || slicing_params.interface_raft_layers > 1) {
            assert(slicing_params.raft_layers() == 2 || slicing_params.raft_layers() == 3);
            // 1st layer, interface & contact layers available.
            this->raft_angle_1st_layer  = this->base_angle;
            this->raft_angle_interface  = this->interface_angle + 0.5 * M_PI;
        } else if (slicing_params.interface_raft_layers == 1) {
            // Only the contact raft layer is non-empty, which will be printed as the 1st layer.
            assert(slicing_params.base_raft_layers == 0);
            assert(slicing_params.interface_raft_layers == 1);
            assert(slicing_params.raft_layers() == 1);
            this->raft_angle_1st_layer = float(0.5 * M_PI);
            this->raft_angle_interface = this->raft_angle_1st_layer;
        } else {
            // No raft.
            assert(slicing_params.base_raft_layers == 0);
            assert(slicing_params.interface_raft_layers == 0);
            assert(slicing_params.raft_layers() == 0);
        }

	    const auto     nozzle_diameter = print_config.nozzle_diameter.get_at(object_config.support_interface_filament - 1);
        const coordf_t extrusion_width = object_config.line_width.get_abs_value(nozzle_diameter);
        support_extrusion_width        = object_config.support_line_width.get_abs_value(nozzle_diameter);
        support_extrusion_width        = support_extrusion_width > 0 ? support_extrusion_width : extrusion_width;

        independent_layer_height = print_config.independent_support_layer_height;

        // force double walls everywhere if wall count is larger than 1        
        tree_branch_diameter_double_wall_area_scaled = object_config.tree_support_wall_count.value > 1  ? 0.1 :
                                                       object_config.tree_support_wall_count.value == 0 ? 0.25 * sqr(scaled<double>(5.0)) * M_PI :
                                                                                                          std::numeric_limits<double>::max();

        support_style = object_config.support_style;
        support_interface_pattern = object_config.support_interface_pattern;
        if (support_style != smsDefault) {
            if ((support_style == smsSnug || support_style == smsGrid) && is_tree(object_config.support_type)) support_style = smsDefault;
            if ((support_style == smsTreeSlim || support_style == smsTreeStrong || support_style == smsTreeHybrid || support_style == smsTreeOrganic) &&
                !is_tree(object_config.support_type))
                support_style = smsDefault;
        }
        if (support_style == smsDefault) {
            if (is_tree(object_config.support_type)) {
                // Orca: use organic as default
                support_style = smsTreeOrganic;
            } else {
                support_style = smsGrid;
            }
        }

        // EdgeSlicer (support interface interlock, phase 1; design D1-D7): weave the
        // interlock_layers interface layers under the top contact layer into the support body.
        // Needs a separate interface filament (D4: any two different filaments), top interfaces only
        // (D3), off with Chameleon matching (D6) and room for the woven layers under the untouched
        // top contact layer (top interface layers >= woven layers + 1). Otherwise 0, and nothing
        // below reads any of the other interlock fields.
        this->interlock_layers = 0;
        // The GUI no longer greys the interlock out under matching (it asks which one to keep), but a
        // project or CLI config can still carry both: matching wins and the weave is left off.
        if (object_config.support_interface_interlock.value && object_config.support_filament_matching.value)
            BOOST_LOG_TRIVIAL(info) << "Support interface interlock ignored: Support Filament Matching is on and wins.";
        if (object_config.support_interface_interlock.value &&
            object_config.support_interface_filament.value != 0 &&
            object_config.support_interface_filament.value != object_config.support_filament.value &&
            ! object_config.support_filament_matching.value) {
            const int woven = std::clamp(object_config.support_interface_interlock_layers.value, 2, 4);
            if (int(this->num_top_interface_layers) >= woven + 1)
                this->interlock_layers = size_t(woven);
        }
        // One line spacing for both filaments, so the stripes of both kinds hold whole lines on one
        // grid. On printers with two nozzle sizes the larger spacing wins (design, risk 2).
        this->interlock_line_spacing = std::max(this->support_material_flow.spacing(), this->support_material_interface_flow.spacing());
        this->interlock_beam_lines   = std::clamp(object_config.support_interface_interlock_beam_lines.value, 1, 4);
    }

    // EdgeSlicer (support interface interlock): number of woven layers under each top contact
    // layer, 0 = off.
    size_t                  interlock_layers { 0 };
    // Fill line spacing of the woven stripes (mm), the same for the body and the interface stripes.
    double                  interlock_line_spacing { 0. };
    // Stripe width in lines.
    int                     interlock_beam_lines { 2 };
    // Stripe width (scaled): a whole number of fill line spacings, as FillRectilinear rounds them.
    coord_t                 interlock_beam_width() const { return coord_t(this->interlock_beam_lines) * coord_t(scale_(this->interlock_line_spacing)); }
    // Direction of the woven stripes at `depth` layers under the top contact layer (1 = the layer
    // right under it). The layer under the top contact runs across the contact's lines, so every
    // contact line crosses an interface stripe; each layer further down is turned 90 degrees.
    float                   interlock_angle(size_t depth) const {
        const float contact = this->support_interface_pattern == smipRectilinearInterlaced ?
            this->interface_angle : this->support_interface_angle(0);
        return (depth & 1) ? contact + float(0.5 * M_PI) : contact;
    }

    // Zero-gap interface flags for top / bottom contact.
    bool                    zero_gap_interface_top;
    bool                    zero_gap_interface_bottom;

    // Is there at least a top contact layer extruded above support base?
    bool                    has_top_contacts;
    // Is there at least a bottom contact layer extruded below support base?
    bool                    has_bottom_contacts;
    // User-configured number of top interface layers, including the contact layer.
    size_t                  num_top_interface_layers;
    // User-configured number of bottom interface layers, including the contact layer.
    size_t                  num_bottom_interface_layers;
    // Number of top base interface layers.
    size_t                  num_top_base_interface_layers;
    // Number of bottom base interface layers.
    size_t                  num_bottom_base_interface_layers;
    // True when the base interface layer above is the BBS adhesion layer (interface filament differs from the base
    // filament), not the Orca soluble-interface one.
    bool                    adhesion_base_interface_top { false };
    bool                    adhesion_base_interface_bottom { false };
    // Support groups (owner hand test of #1337): a labelled group prints every interface layer it asks for with its
    // own interface filament, so it drops the adhesion layer, which would print the bottom one of its stack with the
    // base filament. The soluble-interface base layers stay.
    void                    drop_adhesion_base_interfaces() {
        if (this->adhesion_base_interface_top)    { this->num_top_base_interface_layers = 0;    this->adhesion_base_interface_top = false; }
        if (this->adhesion_base_interface_bottom) { this->num_bottom_base_interface_layers = 0; this->adhesion_base_interface_bottom = false; }
    }

    bool                    has_contacts() const { return this->has_top_contacts || this->has_bottom_contacts; }
    bool                    has_interfaces() const { return this->num_top_interface_layers + this->num_bottom_interface_layers > 0; }
    bool                    has_base_interfaces() const { return this->num_top_base_interface_layers + this->num_bottom_base_interface_layers > 0; }
    size_t                  num_top_interface_layers_only() const { return this->num_top_interface_layers - this->num_top_base_interface_layers; }
    size_t                  num_bottom_interface_layers_only() const { return this->num_bottom_interface_layers - this->num_bottom_base_interface_layers; }

	// Flow at the 1st print layer.
	Flow 					first_layer_flow;
	// Flow at the support base (neither top, nor bottom interface).
	// Also flow at the raft base with the exception of raft interface and contact layers.
	Flow 					support_material_flow;
	// Flow at the top interface and contact layers.
	Flow 					support_material_interface_flow;
	// Flow at the bottom interfaces and contacts.
	Flow 					support_material_bottom_interface_flow;
	// Flow at raft interface & contact layers.
	Flow    				raft_interface_flow;
	// Mixed nozzle diameters (AdaptiveLayerMerge step 4, BambuStudio v02.09.01.70 SupportParameters.hpp:342-356):
	// the base / interface flow for the nozzle the support merge plan pinned a slab to, at the given height. The
	// width option is the one support_material_flow() resolves, so for a nozzle equal to the support filament's the
	// result is support_material_flow.with_height(height).
	ConfigOptionFloatOrPercent support_base_width;
	// Owner hand test 2026-12-03 (plate 4): support on Default merged into 0.8 slabs printed at the 0.2 process's
	// 0.22 mm. A slab pinned to `filament` (1-based, 0 = unknown) takes that filament's nozzle width
	// (nozzle_support_line_width); without a per-nozzle process an absolute plate width is scaled from the nozzle it was
	// set for, the finest (Bambu Studio extrusion_width_for_nozzle()). A slab on the finest nozzle keeps the plate width;
	// single-diameter plates never get here (no slab is pinned).
	std::vector<ConfigOptionFloatOrPercent> support_width_per_filament;
	double                                  support_width_nozzle { 0. };
	ConfigOptionFloatOrPercent support_width_for(int filament, double nozzle_diameter) const {
		// A 0 entry (auto) falls back like the plate width does (support_line_width 0 -> line_width).
		if (filament >= 1 && size_t(filament) <= support_width_per_filament.size() && support_width_per_filament[size_t(filament - 1)].value > 0.)
			return support_width_per_filament[size_t(filament - 1)];
		if (! support_base_width.percent && support_base_width.value > 0. && support_width_nozzle > EPSILON &&
			std::abs(nozzle_diameter - support_width_nozzle) > EPSILON)
			return ConfigOptionFloatOrPercent(support_base_width.value * nozzle_diameter / support_width_nozzle, false);
		return support_base_width;
	}
	// The same gaps as the densities above, for lines of `spacing` (a slab on another nozzle): density = spacing / (gap +
	// spacing), so the gap between lines stays what the user set while the line spacing follows the nozzle.
	double support_base_gap { 0. };
	double top_interface_gap { 0. };
	double bottom_interface_gap { 0. };
	static double density_for_gap(double gap, double spacing) { return spacing > 0. ? std::min(1., spacing / (gap + spacing)) : 1.; }
	double support_density_for(double spacing) const { return density_for_gap(support_base_gap, spacing); }
	double top_interface_density_for(double spacing) const {
		return num_top_interface_layers == 0 ? support_density_for(spacing) : density_for_gap(top_interface_gap, spacing);
	}
	double bottom_interface_density_for(double spacing) const { return density_for_gap(bottom_interface_gap, spacing); }
	Flow support_material_flow_for_nozzle(double nozzle_diameter, float layer_height, int filament = 0) const {
		return Flow::new_from_config_width(frSupportMaterial, support_width_for(filament, nozzle_diameter), float(nozzle_diameter), layer_height);
	}
	Flow support_material_interface_flow_for_nozzle(double nozzle_diameter, float layer_height, int filament = 0) const {
		return Flow::new_from_config_width(frSupportMaterialInterface, support_width_for(filament, nozzle_diameter), float(nozzle_diameter), layer_height);
	}
    coordf_t support_extrusion_width;
	// Is merging of regions allowed? Could the interface & base support regions be printed with the same extruder?
	bool 					can_merge_support_regions;

    coordf_t 				support_layer_height_min;
//	coordf_t				support_layer_height_max;

    coordf_t	gap_xy;
    coordf_t	gap_xy_first_layer;

    float    				base_angle;
    float    				interface_angle;
    coordf_t 				top_interface_spacing;
    coordf_t 				bottom_interface_spacing;
    coordf_t				support_expansion=0;
    // Density of the top interface and contact layers.
    coordf_t 				top_interface_density;
    // Density of the bottom interface and contact layers.
    coordf_t 				bottom_interface_density;
    // Density of the raft interface and contact layers.
    coordf_t 				raft_interface_density;
    coordf_t 				support_spacing;
    // Density of the base support layers.
    coordf_t 				support_density;
    SupportMaterialStyle    support_style = smsDefault;
    SupportMaterialInterfacePattern support_interface_pattern = smipAuto;

    // Pattern of the sparse infill including sparse raft layers.
    InfillPattern           base_fill_pattern;
    // Pattern of the top / bottom interface and contact layers.
    InfillPattern           interface_fill_pattern;
    // Pattern of the raft interface and contact layers.
    InfillPattern           raft_interface_fill_pattern;
    // Pattern of the contact layers.
    InfillPattern 			contact_fill_pattern;
    // Shall the sparse (base) layers be printed with a single perimeter line (sheath) for robustness?
    bool                    with_sheath;
    // Branches of organic supports with area larger than this threshold will be extruded with double lines.
    double                  tree_branch_diameter_double_wall_area_scaled = 0.25 * sqr(scaled<double>(5.0)) * M_PI;;

    float 					raft_angle_1st_layer;
    float 					raft_angle_base;
    float 					raft_angle_interface;

    // Produce a +/-45deg alternating raft interface angle for a given SupportLayer::interface_id().
    float 					raft_interface_angle(size_t interface_id) const 
    	{ return this->raft_angle_interface + ((interface_id & 1) ? float(- M_PI_4) : float(+ M_PI_4)); }

    // Produce support interface angle for a given SupportLayer::interface_id().
    // Angle will be shifted/rotated based on interface pattern.
    float 					support_interface_angle(size_t interface_id) const 
    	{ 
            float angle;
            
            switch (this->support_interface_pattern) {
                case SupportMaterialInterfacePattern::smipRectilinear:
                    angle = support_style == SupportMaterialStyle::smsSnug ? this->interface_angle - float(M_PI_4) : this->interface_angle;
                    break;
                case SupportMaterialInterfacePattern::smipRectilinearInterlaced:
                    angle = this->interface_angle + ((interface_id & 1) ? float(M_PI_4) : float(-M_PI_4));
                    break;
                case SupportMaterialInterfacePattern::smipGrid:
                    angle = this->base_angle;
                    break;
                default:
                    angle = this->interface_angle;
                    break;
            }

            return angle;
        }
		
    bool independent_layer_height = false;
    const double thresh_big_overhang = Slic3r::sqr(scale_(10));

	bool          ironing;
    Flow          ironing_flow; // Flow at the interface ironing.
    InfillPattern ironing_pattern;
    float         ironing_spacing;
    // Bambu Studio 2.9.1: the ironed area is shrunk by ironing_inset (mm); ironing_direction (radians)
    // turns the ironing lines away from the interface lines.
    float         ironing_inset     = 0.f;
    float         ironing_direction = 0.f;
};

} // namespace Slic3r

#endif /* slic3r_SupportParameters_hpp_ */
