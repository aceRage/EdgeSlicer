#include "Model.hpp"
#include "libslic3r.h"
#include "AutoDrop.hpp"
#include "BuildVolume.hpp"
#include "Exception.hpp"
#include "Model.hpp"
#include "ModelArrange.hpp"
#include "Arrange.hpp"
#include "Geometry.hpp"
#include "MTUtils.hpp"
#include "TriangleMeshSlicer.hpp"
#include "TriangleSelector.hpp"
#include "PaintTransfer.hpp"
#include "Airbrush/AirbrushBake.hpp"

#include "Format/AMF.hpp"
#ifdef SLIC3R_TEXTURE_IMPORT
#include "Format/AssimpImport.hpp"
#endif
#include "Format/DRC.hpp"
#include "Format/GLTF.hpp"
#include "Format/svg.hpp"
#include "TexturePainting.hpp"
// BBS
#include "ImageFill.hpp"
#include "FaceDetector.hpp"

#include "libslic3r/Geometry/ConvexHull.hpp"

#include <algorithm>
#include <float.h>
#include <memory>
#include <mutex>
#include <tuple>
#include <utility>

#include <boost/algorithm/string/predicate.hpp>
#include <boost/algorithm/string/replace.hpp>
#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#ifdef _WIN32
#include <boost/nowide/convert.hpp>
#endif
#include <boost/nowide/iostream.hpp>

#include "SVG.hpp"
#include <Eigen/Dense>
#include <functional>
#include "GCodeWriter.hpp"

// BBS: for segment
#include "MeshBoolean.hpp"
#include "Format/3mf.hpp"

// Transtltion
#include "I18N.hpp"

// ModelIO support
#ifdef __APPLE__
#include "Format/ModelIO.hpp"
#endif

#define _L(s) Slic3r::I18N::translate(s)

namespace Slic3r {
bool CutConnectorAttributes::operator==(const CutConnectorAttributes& other) const
{
    return type == other.type && style == other.style && shape == other.shape;
}

bool CutConnector::operator==(const CutConnector& other) const
{
    return pos == other.pos && rotation_m.matrix() == other.rotation_m.matrix() && radius == other.radius && height == other.height &&
           radius_tolerance == other.radius_tolerance && height_tolerance == other.height_tolerance && z_angle == other.z_angle &&
           attribs == other.attribs && flexi == other.flexi && pushfit == other.pushfit && tac_joint == other.tac_joint;
}

const std::vector<std::string> CONST_FILAMENTS = {
    "", "4", "8", "0C", "1C", "2C", "3C", "4C", "5C", "6C", "7C", "8C", "9C", "AC", "BC", "CC", "DC",
}; // 5                           10                            15    16
    // BBS initialization of static variables
    std::map<size_t, ExtruderParams> Model::extruderParamsMap = { {0,{"",0,0}}};
    GlobalSpeedMap Model::printSpeedMap{};
Model& Model::assign_copy(const Model &rhs)
{
    this->copy_id(rhs);
    // copy materials
    this->clear_materials();
    this->materials = rhs.materials;
    for (std::pair<const t_model_material_id, ModelMaterial*> &m : this->materials) {
        // Copy including the ID and m_model.
        m.second = new ModelMaterial(*m.second);
        m.second->set_model(this);
    }
    // copy objects
    this->clear_objects();
    this->objects.reserve(rhs.objects.size());
	for (const ModelObject *model_object : rhs.objects) {
        // Copy including the ID, leave ID set to invalid (zero).
        auto mo = ModelObject::new_copy(*model_object);
        mo->set_model(this);
		this->objects.emplace_back(mo);
    }

    // copy custom code per height
    // BBS
    this->plates_custom_gcodes = rhs.plates_custom_gcodes;
    this->curr_plate_index = rhs.curr_plate_index;
    this->calib_pa_pattern.reset();

    if (rhs.calib_pa_pattern) {
        this->calib_pa_pattern = std::make_unique<CalibPressureAdvancePattern>(
            CalibPressureAdvancePattern(*rhs.calib_pa_pattern)
        );
    }

    if (rhs.calib_pa_pattern) {
        this->calib_pa_pattern = std::make_unique<CalibPressureAdvancePattern>(CalibPressureAdvancePattern(*rhs.calib_pa_pattern));
    }

    // BBS: for design info
    this->design_info = rhs.design_info;
    this->model_info = rhs.model_info;
    this->pricing = rhs.pricing;
    this->stl_design_id = rhs.stl_design_id;
    this->stl_design_country = rhs.stl_design_country;
    this->profile_info = rhs.profile_info;

    this->mk_name = rhs.mk_name;
    this->mk_version = rhs.mk_version;
    this->md_name = rhs.md_name;
    this->md_value = rhs.md_value;

    // Image Fill (Phase 2): a plain value member, so it copies like any other. Costs no id.
    this->image_assets = rhs.image_assets;
    this->showcase     = rhs.showcase;
    this->texture_mesh = rhs.texture_mesh;

    return *this;
}

Model& Model::assign_copy(Model &&rhs)
{
    this->copy_id(rhs);
	// Move materials, adjust the parent pointer.
    this->clear_materials();
    this->materials = std::move(rhs.materials);
    for (std::pair<const t_model_material_id, ModelMaterial*> &m : this->materials)
        m.second->set_model(this);
    rhs.materials.clear();
    // Move objects, adjust the parent pointer.
    this->clear_objects();
	this->objects = std::move(rhs.objects);
    for (ModelObject *model_object : this->objects)
        model_object->set_model(this);
    rhs.objects.clear();

    // copy custom code per height
    // BBS
    this->plates_custom_gcodes = std::move(rhs.plates_custom_gcodes);
    this->curr_plate_index = rhs.curr_plate_index;
    this->calib_pa_pattern.reset();
    this->calib_pa_pattern.swap(rhs.calib_pa_pattern);

    //BBS: add auxiliary path logic
    // BBS: backup, all in one temp dir
    this->stl_design_id = rhs.stl_design_id;
    this->stl_design_country = rhs.stl_design_country;
    this->mk_name = rhs.mk_name;
    this->mk_version = rhs.mk_version;
    this->md_name = rhs.md_name;
    this->md_value = rhs.md_value;
    this->backup_path = std::move(rhs.backup_path);
    this->object_backup_id_map = std::move(rhs.object_backup_id_map);
    this->next_object_backup_id = rhs.next_object_backup_id;
    this->design_info = rhs.design_info;
    rhs.design_info.reset();
    this->pricing = std::move(rhs.pricing);
    this->model_info = rhs.model_info;
    rhs.model_info.reset();
    this->profile_info = rhs.profile_info;
    rhs.profile_info.reset();
    // Image Fill (Phase 2): move the image store with everything else.
    this->image_assets = std::move(rhs.image_assets);
    rhs.image_assets.clear();
    this->showcase = std::move(rhs.showcase);
    rhs.showcase.clear();
    this->texture_mesh = std::move(rhs.texture_mesh);
    return *this;
}

void Model::assign_new_unique_ids_recursive()
{
    this->set_new_unique_id();
    for (std::pair<const t_model_material_id, ModelMaterial*> &m : this->materials)
        m.second->assign_new_unique_ids_recursive();
    for (ModelObject *model_object : this->objects)
        model_object->assign_new_unique_ids_recursive();
}

void Model::update_links_bottom_up_recursive()
{
	for (std::pair<const t_model_material_id, ModelMaterial*> &kvp : this->materials)
		kvp.second->set_model(this);
	for (ModelObject *model_object : this->objects) {
		model_object->set_model(this);
		for (ModelInstance *model_instance : model_object->instances)
			model_instance->set_model_object(model_object);
		for (ModelVolume *model_volume : model_object->volumes)
			model_volume->set_model_object(model_object);
	}
}

Model::~Model()
{
    this->clear_objects();
    this->clear_materials();
    // BBS: clear backup dir of temparary model
    if (!backup_path.empty())
        Slic3r::remove_backup(*this, true);
}

Model Model::read_from_step(const std::string&                                      input_file,
                            LoadStrategy                                            options,
                            ImportStepProgressFn                                    stepFn,
                            StepIsUtf8Fn                                            stepIsUtf8Fn,
                            std::function<int(Slic3r::Step&, double&, double&, bool&)>     step_mesh_fn,
                            double                                                  linear_defletion,
                            double                                                  angle_defletion,
                            bool                                                   is_split_compound)
{
    Model model;
    bool result = false;
    bool is_cb_cancel = false;
    std::string message;
    Step step_file(input_file);
    step_file.load();
    if (step_mesh_fn) {
        if (step_mesh_fn(step_file, linear_defletion, angle_defletion, is_split_compound) == -1) {
            Model empty_model;
            return empty_model;
        }
    }
    result = load_step(input_file.c_str(), &model, is_cb_cancel, linear_defletion, angle_defletion, is_split_compound, stepFn, stepIsUtf8Fn);
    if (is_cb_cancel) {
        Model empty_model;
        return empty_model;
    }

    if (!result) {
        if (message.empty())
            throw Slic3r::RuntimeError(_L("Loading of a model file failed."));
        else
            throw Slic3r::RuntimeError(message);
    }

    if (model.objects.empty())
        throw Slic3r::RuntimeError(_L("The supplied file couldn't be read because it's empty"));

    for (ModelObject *o : model.objects)
        o->input_file = input_file;

    if (options & LoadStrategy::AddDefaultInstances)
        model.add_default_instances();

    return model;
}

#ifdef SLIC3R_TEXTURE_IMPORT
// Build a plain geometry ModelObject from a textured mesh. The texture itself is carried
// separately on Model::texture_mesh and consumed by the texture import dialog (FBX path).
static void add_textured_mesh_to_model(Model& model, const TexturedMesh& tex_mesh, const std::string& input_file)
{
    std::string object_name = boost::filesystem::path(input_file).filename().string();

    indexed_triangle_set its;
    its.vertices.resize(tex_mesh.vertices.size());
    for (size_t i = 0; i < tex_mesh.vertices.size(); ++i)
        its.vertices[i] = Vec3f(tex_mesh.vertices[i][0], tex_mesh.vertices[i][1], tex_mesh.vertices[i][2]);
    its.indices.resize(tex_mesh.indices.size());
    for (size_t i = 0; i < tex_mesh.indices.size(); ++i)
        its.indices[i] = Vec3i32(tex_mesh.indices[i][0], tex_mesh.indices[i][1], tex_mesh.indices[i][2]);

    its_merge_vertices(its);
    its_remove_degenerate_faces(its);
    its_compactify_vertices(its);

    model.add_object(object_name.c_str(), input_file.c_str(), TriangleMesh(std::move(its)));
}
#endif // SLIC3R_TEXTURE_IMPORT

// BBS: add part plate related logic
// BBS: backup & restore
// Loading model from a file, it may be a simple geometry file as STL or OBJ, however it may be a project file as well.
Model Model::read_from_file(const std::string&                                  input_file,
                            DynamicPrintConfig*                                 config,
                            ConfigSubstitutionContext*                          config_substitutions,
                            LoadStrategy                                        options,
                            PlateDataPtrs*                                      plate_data,
                            std::vector<Preset*>*                               project_presets,
                            bool                                                *is_xxx,
                            Semver*                                             file_version,
                            Import3mfProgressFn                                 proFn,
                            ImportstlProgressFn                                 stlFn,
                            BBLProject *                                        project,
                            int                                                 plate_id,
                            ObjImportColorFn                                    objFn,
                            std::string*                                        import_warning)
{
    Model model;

    DynamicPrintConfig temp_config;
    ConfigSubstitutionContext temp_config_substitutions_context(ForwardCompatibilitySubstitutionRule::EnableSilent);
    if (config == nullptr)
        config = &temp_config;
    if (config_substitutions == nullptr)
        config_substitutions = &temp_config_substitutions_context;
    //BBS: plate_data
    PlateDataPtrs temp_plate_data;
    bool temp_is_xxx;
    Semver temp_version;
    if (plate_data == nullptr)
        plate_data = &temp_plate_data;
    if (is_xxx == nullptr)
        is_xxx = &temp_is_xxx;
    if (file_version == nullptr)
        file_version = &temp_version;

    bool result = false;
    bool is_cb_cancel = false;
    std::string message;
    if (boost::algorithm::iends_with(input_file, ".stl"))
        result = load_stl(input_file.c_str(), &model, nullptr, stlFn);
    else if (boost::algorithm::iends_with(input_file, ".oltp"))
        result = load_stl(input_file.c_str(), &model, nullptr, stlFn,256);
    else if (boost::algorithm::iends_with(input_file, ".obj")) {
        ObjInfo                 obj_info;
        result = load_obj(input_file.c_str(), &model, obj_info, message);
        // Keep the model's own UV channel on the volume, whatever the colour import then does with
        // the mesh: it is what TextureProjectionMethod::ModelUV maps a texture-displacement layer
        // through, so a model that arrives with a UV layout is textured on that layout instead of on
        // a fresh unwrap. load_obj() fills obj_info.uvs per face of the mesh it built, in the same
        // order (and only when every face named a known material, hence the size check). V is flipped
        // on the way in, to the convention DecodedHeightTexture samples in.
        if (result && !obj_info.uvs.empty() && !model.objects.empty() && !model.objects.back()->volumes.empty()) {
            ModelVolume                &volume = *model.objects.back()->volumes[0];
            const indexed_triangle_set &its    = volume.mesh().its;
            if (obj_info.uvs.size() == its.indices.size()) {
                volume.texture_uv.resize(its.indices.size() * 3);
                for (size_t fi = 0; fi < obj_info.uvs.size(); ++fi)
                    for (int k = 0; k < 3; ++k)
                        volume.texture_uv[fi * 3 + size_t(k)] =
                            Vec2f(obj_info.uvs[fi][size_t(k)].x(), 1.f - obj_info.uvs[fi][size_t(k)].y());
            }
        }
        if (result){
            unsigned char first_extruder_id;
            if (obj_info.vertex_colors.size() > 0) {
                std::vector<unsigned char> vertex_filament_ids;
                if (objFn) { // 1.result is ok and pop up a dialog
                    objFn(obj_info.vertex_colors, false, vertex_filament_ids, first_extruder_id);
                    if (vertex_filament_ids.size() > 0) {
                        result = obj_import_vertex_color_deal(vertex_filament_ids, first_extruder_id, & model);
                    }
                }
            } else if (obj_info.face_colors.size() > 0 && obj_info.has_uv_png == false) { // mtl file
                std::vector<unsigned char> face_filament_ids;
                if (objFn) { // 1.result is ok and pop up a dialog
                    objFn(obj_info.face_colors, obj_info.is_single_mtl, face_filament_ids, first_extruder_id);
                    if (face_filament_ids.size() > 0) {
                        result = obj_import_face_color_deal(face_filament_ids, first_extruder_id, &model);
                    }
                }
            } else if (obj_info.has_uv_png && objFn && !model.objects.empty() &&
                       model.objects.back()->volumes.size() == 1 &&
                       obj_info.uvs.size() == model.objects.back()->volumes[0]->mesh().its.indices.size() &&
                       obj_info.face_colors.size() == obj_info.uvs.size()) {
                // ImageMap phase 5d: a textured OBJ (an mtl map_Kd image). Sample the image per
                // triangle and per sub-facet through the OBJ's own UVs, then take the path a glTF
                // base colour texture takes: the colour dialog picks the filaments, and the
                // ImageFill service decides each sub-facet among them.
                std::vector<std::string> face_texture(obj_info.uvs.size());
                for (const auto &[face, png] : obj_info.uv_map_pngs)
                    if (face >= 0 && size_t(face) < face_texture.size())
                        face_texture[size_t(face)] = png;
                const int         depth = 2;   // 16 samples a triangle, as for glTF
                std::vector<RGBA> face_colors, sub_face_colors;
                std::string       texture_warning;
                const bool sampled = sample_obj_textures(boost::filesystem::path(input_file).parent_path().string(),
                                                         face_texture, obj_info.uvs, obj_info.face_colors, depth,
                                                         face_colors, sub_face_colors, texture_warning);
                if (!texture_warning.empty() && import_warning != nullptr)
                    *import_warning = texture_warning;
                if (!sampled)
                    face_colors = obj_info.face_colors;   // the materials' own colours, as before
                std::vector<unsigned char> face_filament_ids;
                objFn(face_colors, obj_info.is_single_mtl && !sampled, face_filament_ids, first_extruder_id);
                if (!face_filament_ids.empty()) {
                    result = sampled && Model::import_multi_volume_face_color_deal(face_filament_ids, face_colors,
                                                                                   sub_face_colors, depth,
                                                                                   first_extruder_id, &model);
                    if (!result)
                        result = obj_import_face_color_deal(face_filament_ids, first_extruder_id, &model);
                }
            }
        }
    }
    else if (boost::algorithm::iends_with(input_file, ".svg"))
        result = load_svg(input_file.c_str(), &model, message);
    //BBS: remove the old .amf.xml files
    //else if (boost::algorithm::iends_with(input_file, ".amf") || boost::algorithm::iends_with(input_file, ".amf.xml"))
    else if (boost::algorithm::iends_with(input_file, ".amf"))
        //BBS: is_xxx is used for is_inches when load amf
        result = load_amf(input_file.c_str(), config, config_substitutions, &model, is_xxx);
    else if (boost::algorithm::iends_with(input_file, ".3mf"))
        //BBS: add part plate related logic
        // BBS: backup & restore
        //FIXME options & LoadStrategy::CheckVersion ?
        //BBS: is_xxx is used for is_bbs_3mf when load 3mf
        result = load_bbs_3mf(input_file.c_str(), config, config_substitutions, &model, plate_data, project_presets, is_xxx, file_version, proFn, options, project, plate_id);
#ifdef __APPLE__
    else if (boost::algorithm::iends_with(input_file, ".usd") || boost::algorithm::iends_with(input_file, ".usda") ||
             boost::algorithm::iends_with(input_file, ".usdc") || boost::algorithm::iends_with(input_file, ".usdz") ||
             boost::algorithm::iends_with(input_file, ".abc") || boost::algorithm::iends_with(input_file, ".ply")) {
        std::string temp_stl = make_temp_stl_with_modelio(input_file);
        if (temp_stl.empty()) {
            throw Slic3r::RuntimeError("Failed to convert asset to STL via ModelIO.");
        }
        result = load_stl(temp_stl.c_str(), &model);
        delete_temp_file(temp_stl);
    }
#endif
    else if (boost::algorithm::iends_with(input_file, ".drc"))
        result = load_drc(input_file.c_str(), &model);
    else if (boost::algorithm::iends_with(input_file, ".glb") || boost::algorithm::iends_with(input_file, ".gltf")) {
        GltfInfo gltf_info;
        result = load_gltf(input_file.c_str(), &model, gltf_info, message, nullptr, stlFn);
        is_cb_cancel = gltf_info.cancelled; // quiet abort, the way a cancelled STEP import returns
        if (result) {
            // On success load_gltf uses `message` for a warning, not an error. Hand it to the
            // caller and clear it, so from here on `message` only ever holds a real failure.
            if (!message.empty()) {
                if (import_warning != nullptr)
                    *import_warning = message;
                message.clear();
            }
            if (objFn) {
                unsigned char first_extruder_id = 1;
                if (!gltf_info.vertex_colors.empty()) {
                    // COLOR_0: one colour per vertex across every volume, so this becomes ordinary
                    // MMU painting, exactly like the OBJ vertex-colour path.
                    std::vector<unsigned char> vertex_filament_ids;
                    objFn(gltf_info.vertex_colors, false, vertex_filament_ids, first_extruder_id);
                    if (!vertex_filament_ids.empty())
                        result = Model::import_multi_volume_vertex_color_deal(vertex_filament_ids, first_extruder_id, &model);
                } else if (!gltf_info.face_colors.empty()) {
                    // A sampled baseColorTexture: one colour per triangle across every volume, so
                    // this becomes MMU painting, like the OBJ mtl face-colour path.
                    std::vector<unsigned char> face_filament_ids;
                    objFn(gltf_info.face_colors, false, face_filament_ids, first_extruder_id);
                    if (!face_filament_ids.empty()) {
                        // Image Fill (Phase 2): prefer the sub-facet pass - same filaments, but
                        // the texture decides at 1/16 of a triangle instead of once per triangle.
                        // It declines (returns false without touching the model) whenever the
                        // arrays do not line up or there is only one filament to choose, and the
                        // per-facet path below is then exactly what shipped before.
                        result = Model::import_multi_volume_face_color_deal(face_filament_ids,
                                                                            gltf_info.face_colors,
                                                                            gltf_info.sub_face_colors,
                                                                            gltf_info.sub_face_depth,
                                                                            first_extruder_id, &model);
                        if (!result)
                            result = Model::import_multi_volume_face_color_deal(face_filament_ids, first_extruder_id, &model);
                    }
                } else if (gltf_info.material_colors.size() > 1 && !gltf_info.had_textures) {
                    // A glTF material is per primitive and a primitive is a volume, so whole parts
                    // go to whole filaments - no painting. One material means nothing to choose, so
                    // no dialog at all: stricter than OBJ, which always asks.
                    std::vector<unsigned char> material_filament_ids;
                    objFn(gltf_info.material_colors, gltf_info.is_single_material, material_filament_ids, first_extruder_id);
                    if (material_filament_ids.size() == gltf_info.material_colors.size()) {
                        std::vector<unsigned char> volume_ids;
                        volume_ids.reserve(gltf_info.parts.size());
                        for (const GltfPart &p : gltf_info.parts)
                            volume_ids.push_back(p.material_index < 0 ? 1 : material_filament_ids[p.material_index]);
                        result = Model::import_volume_color_deal(volume_ids, first_extruder_id, &model);
                    }
                }
            }
            // The geometry loaded; only the colour step can have failed here. Say so, rather than
            // letting the tail below throw the generic "Loading of a model file failed."
            if (!result && message.empty())
                message = _L("The colours in this glTF file could not be applied to the model.");
        }
    }
#ifdef SLIC3R_TEXTURE_IMPORT
    else if (boost::algorithm::iends_with(input_file, ".fbx")) {
        // FBX goes through Assimp into TextureImportDialog. glTF/GLB stay on the cgltf +
        // ObjColorDialog / ImageFill path above — do not route them through Assimp in v1.
        auto tex_mesh = std::make_shared<TexturedMesh>();
        result = load_assimp_textured_model(input_file, *tex_mesh, &message);
        if (result) {
            model.texture_mesh = tex_mesh;
            add_textured_mesh_to_model(model, *tex_mesh, input_file);
        } else if (!message.empty()) {
            BOOST_LOG_TRIVIAL(error) << "Assimp: failed to load model: " << message
                                     << ", path=" << input_file;
        }
    }
    else
        throw Slic3r::RuntimeError(_L("Unknown file format. Input file must have .stl, .obj, .amf(.xml), .glb, .gltf or .fbx extension."));
#else
    else
        throw Slic3r::RuntimeError(_L("Unknown file format. Input file must have .stl, .obj, .amf(.xml), .glb or .gltf extension."));
#endif

    if (is_cb_cancel) {
        Model empty_model;
        return empty_model;
    }

    if (!result) {
        if (message.empty())
            throw Slic3r::RuntimeError(_L("Loading of a model file failed."));
        else
            throw Slic3r::RuntimeError(message);
    }

    if (model.objects.empty())
        throw Slic3r::RuntimeError(_L("The supplied file couldn't be read because it's empty"));

    for (ModelObject *o : model.objects)
        o->input_file = input_file;

    if (options & LoadStrategy::AddDefaultInstances)
        model.add_default_instances();

    //BBS
    //CustomGCode::update_custom_gcode_per_print_z_from_config(model.custom_gcode_per_print_z, config);
    //BBS
    for (auto& plate_gcodes : model.plates_custom_gcodes)
        CustomGCode::check_mode_for_custom_gcode_per_print_z(plate_gcodes.second);

    sort_remove_duplicates(config_substitutions->substitutions);
    return model;
}

//BBS: add part plate related logic
// BBS: backup & restore
// Loading model from a file (3MF or AMF), not from a simple geometry file (STL or OBJ).
Model Model::read_from_archive(const std::string& input_file, DynamicPrintConfig* config, ConfigSubstitutionContext* config_substitutions, En3mfType& out_file_type, LoadStrategy options,
        PlateDataPtrs* plate_data, std::vector<Preset*>* project_presets, Semver* file_version, Import3mfProgressFn proFn, BBLProject *project, bool *is_bambu_studio)
{
    assert(config != nullptr);
    assert(config_substitutions != nullptr);

    Model model;

    bool result = false;
    bool is_bbl_3mf;
    if (boost::algorithm::iends_with(input_file, ".3mf")) {
        PrusaFileParser prusa_file_parser;
        if (prusa_file_parser.check_3mf_from_prusa(input_file)) {
            // for Prusa 3mf
            result = load_3mf(input_file.c_str(), *config, *config_substitutions, &model, true);
            out_file_type = En3mfType::From_Prusa;
        } else {
            // BBS: add part plate related logic
            // BBS: backup & restore
            result = load_bbs_3mf(input_file.c_str(), config, config_substitutions, &model, plate_data, project_presets, &is_bbl_3mf, file_version, proFn, options, project, 0, is_bambu_studio);
        }
    }
    else if (boost::algorithm::iends_with(input_file, ".zip.amf"))
        result = load_amf(input_file.c_str(), config, config_substitutions, &model, &is_bbl_3mf);
    else
        throw Slic3r::RuntimeError(_L("Unknown file format. Input file must have .3mf or .zip.amf extension."));

    if (out_file_type != En3mfType::From_Prusa) {
        out_file_type = is_bbl_3mf ? En3mfType::From_BBS : En3mfType::From_Other;
    }

    if (!result)
        throw Slic3r::RuntimeError(_L("Loading of a model file failed."));

    for (ModelObject *o : model.objects) {
//        if (boost::algorithm::iends_with(input_file, ".zip.amf"))
//        {
//            // we remove the .zip part of the extension to avoid it be added to filenames when exporting
//            o->input_file = boost::ireplace_last_copy(input_file, ".zip.", ".");
//        }
//        else
            o->input_file = input_file;
    }

    bool cb_cancel;
    if (options & LoadStrategy::AddDefaultInstances) {
        model.add_default_instances();
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" <<__LINE__ << boost::format("import 3mf IMPORT_STAGE_ADD_INSTANCE\n");
        if (proFn) {
            proFn(IMPORT_STAGE_ADD_INSTANCE, 0, 1, cb_cancel);
            if (cb_cancel)
                throw Slic3r::RuntimeError(_L("Canceled"));
        }
    }

    //BBS
    //CustomGCode::update_custom_gcode_per_print_z_from_config(model.custom_gcode_per_print_z, config);

    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" << __LINE__ << boost::format("import 3mf IMPORT_STAGE_UPDATE_GCODE\n");
    if (proFn) {
        proFn(IMPORT_STAGE_UPDATE_GCODE, 0, 1, cb_cancel);
        if (cb_cancel)
            throw Slic3r::RuntimeError(_L("Canceled"));
    }

    //BBS
    for (auto& plate_gcodes : model.plates_custom_gcodes)
        CustomGCode::check_mode_for_custom_gcode_per_print_z(plate_gcodes.second);

    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ":" << __LINE__ << boost::format("import 3mf IMPORT_STAGE_CHECK_MODE_GCODE\n");
    if (proFn) {
        proFn(IMPORT_STAGE_CHECK_MODE_GCODE, 0, 1, cb_cancel);
        if (cb_cancel)
            throw Slic3r::RuntimeError(_L("Canceled"));
    }

    handle_legacy_sla(*config);

    return model;
}

ModelObject* Model::add_object()
{
    this->objects.emplace_back(new ModelObject(this));
    return this->objects.back();
}

ModelObject* Model::add_object(const char *name, const char *path, const TriangleMesh &mesh)
{
    ModelObject* new_object = new ModelObject(this);
    this->objects.push_back(new_object);
    new_object->name = name;
    new_object->input_file = path;
    ModelVolume *new_volume = new_object->add_volume(mesh);
    new_volume->name = name;
    new_volume->source.input_file = path;
    new_volume->source.object_idx = (int)this->objects.size() - 1;
    new_volume->source.volume_idx = (int)new_object->volumes.size() - 1;
    // BBS: set extruder id to 1
    if (!new_object->config.has("extruder") || new_object->config.extruder() == 0)
        new_object->config.set_key_value("extruder", new ConfigOptionInt(0));
    new_object->invalidate_bounding_box();
    return new_object;
}

ModelObject* Model::add_object(const char *name, const char *path, TriangleMesh &&mesh)
{
    ModelObject* new_object = new ModelObject(this);
    this->objects.push_back(new_object);
    new_object->name = name;
    new_object->input_file = path;
    ModelVolume *new_volume = new_object->add_volume(std::move(mesh));
    new_volume->name = name;
    new_volume->source.input_file = path;
    new_volume->source.object_idx = (int)this->objects.size() - 1;
    new_volume->source.volume_idx = (int)new_object->volumes.size() - 1;
    // BBS: set default extruder id to 1
    if (!new_object->config.has("extruder") || new_object->config.extruder() == 0)
        new_object->config.set_key_value("extruder", new ConfigOptionInt(0));
    new_object->invalidate_bounding_box();
    return new_object;
}

ModelObject* Model::add_object(const ModelObject &other)
{
    ModelObject* new_object = ModelObject::new_clone(other);
    new_object->set_model(this);
    // BBS: set default extruder id to 1
    if (!new_object->config.has("extruder") || new_object->config.extruder() == 0)
        new_object->config.set_key_value("extruder", new ConfigOptionInt(0));
    this->objects.push_back(new_object);
    // BBS: backup
    if (need_backup) {
        if (auto model = other.get_model()) {
            auto iter = object_backup_id_map.find(other.id().id);
            if (iter != object_backup_id_map.end()) {
                object_backup_id_map.emplace(new_object->id().id, iter->second);
                object_backup_id_map.erase(iter);
                return new_object;
            }
        }
        Slic3r::save_object_mesh(*new_object);
    }
    return new_object;
}

void Model::InitializeAssemblyPositions(const ModelObjectPtrs& modelObjects)
{
    constexpr double ASSEMBLY_OBJECT_GAP = 10.0;

    if (modelObjects.empty())
    {
        return;
    }

    ModelObjectPtrs validatedObjects;
    validatedObjects.reserve(modelObjects.size());
    for (ModelObject* modelObject : modelObjects)
    {
        if (modelObject == nullptr || modelObject->instances.empty() ||
            std::find(objects.begin(), objects.end(), modelObject) == objects.end() ||
            std::find(validatedObjects.begin(), validatedObjects.end(), modelObject) != validatedObjects.end())
        {
            continue;
        }

        const BoundingBoxf3& rawBox = modelObject->raw_mesh_bounding_box();
        if (!rawBox.defined)
        {
            continue;
        }

        validatedObjects.push_back(modelObject);
    }

    BoundingBoxf3 sceneBox = CalculateAssemblyBoundingBox(validatedObjects);
    for (ModelObject* modelObject : validatedObjects)
    {
        const BoundingBoxf3& rawBox = modelObject->raw_mesh_bounding_box();
        std::vector<BoundingBoxf3> instanceBoxes(modelObject->instances.size());

        double objectWidth = 0.0;
        bool hasValidInstance = false;
        for (size_t instanceIndex = 0; instanceIndex < modelObject->instances.size(); ++instanceIndex)
        {
            ModelInstance* instance = modelObject->instances[instanceIndex];
            if (instance == nullptr)
            {
                continue;
            }

            if (!instance->is_assemble_initialized())
            {
                instance->set_assemble_transformation(instance->get_transformation());
            }

            BoundingBoxf3& instanceBox = instanceBoxes[instanceIndex];
            instanceBox = rawBox.transformed(instance->get_assemble_transformation().get_matrix_no_offset());
            if (!instanceBox.defined)
            {
                continue;
            }

            objectWidth = std::max(objectWidth, instanceBox.size().x());
            hasValidInstance = true;
        }

        if (!hasValidInstance)
        {
            continue;
        }

        const double objectCenterX = sceneBox.defined ? sceneBox.max.x() + ASSEMBLY_OBJECT_GAP + objectWidth * 0.5 : 0.0;
        const double firstInstanceCenterY = sceneBox.defined ? sceneBox.center().y() : 0.0;
        double previousInstanceMaxY = 0.0;
        bool firstValidInstance = true;

        for (size_t instanceIndex = 0; instanceIndex < modelObject->instances.size(); ++instanceIndex)
        {
            ModelInstance* instance = modelObject->instances[instanceIndex];
            if (instance == nullptr)
            {
                continue;
            }

            const BoundingBoxf3& instanceBox = instanceBoxes[instanceIndex];
            if (!instanceBox.defined)
            {
                continue;
            }

            const double instanceCenterY = firstValidInstance ? firstInstanceCenterY :
                                           previousInstanceMaxY + ASSEMBLY_OBJECT_GAP + instanceBox.size().y() * 0.5;
            const Vec3d assemblyOffset(objectCenterX - instanceBox.center().x(),
                                       instanceCenterY - instanceBox.center().y(), -instanceBox.min.z());
            instance->set_assemble_offset(assemblyOffset);
            previousInstanceMaxY = instanceCenterY + instanceBox.size().y() * 0.5;
            firstValidInstance = false;
        }

        sceneBox.merge(modelObject->CalculateAssemblyBoundingBox());
    }
}

void Model::delete_object(size_t idx)
{
    ModelObjectPtrs::iterator i = this->objects.begin() + idx;
    // BBS: backup
    Slic3r::delete_object_mesh(**i);
    delete *i;
    this->objects.erase(i);
}

bool Model::delete_object(ModelObject* object)
{
    if (object != nullptr) {
        size_t idx = 0;
        for (ModelObject *model_object : objects) {
            if (model_object == object) {
                // BBS: backup
                Slic3r::delete_object_mesh(*model_object);
                delete model_object;
                objects.erase(objects.begin() + idx);
                return true;
            }
            ++ idx;
        }
    }
    return false;
}

bool Model::delete_object(ObjectID id)
{
    if (id.id != 0) {
        size_t idx = 0;
        for (ModelObject *model_object : objects) {
            if (model_object->id() == id) {
                // BBS: backup
                Slic3r::delete_object_mesh(*model_object);
                delete model_object;
                objects.erase(objects.begin() + idx);
                return true;
            }
            ++ idx;
        }
    }
    return false;
}

void Model::clear_objects()
{
    for (ModelObject* o : this->objects) {
        // BBS: backup
        Slic3r::delete_object_mesh(*o);
        delete o;
    }
    this->objects.clear();
    object_backup_id_map.clear();
    next_object_backup_id = 1;
    texture_mesh.reset();
}

// BBS: backup, reuse objects
void Model::collect_reusable_objects(std::vector<ObjectBase*>& objects)
{
    for (ModelObject* model_object : this->objects) {
        objects.push_back(model_object);
        for (ModelVolume* model_volume : model_object->volumes)
            objects.push_back(model_volume);
        std::transform(model_object->volumes.begin(),
                       model_object->volumes.end(),
                       std::back_inserter(model_object->volume_ids),
                       std::mem_fn(&ObjectBase::id));
        model_object->volumes.clear();
    }
    // we never own these objects
    this->objects.clear();
}

void Model::set_object_backup_id(ModelObject const& object, int uuid)
{
    object_backup_id_map[object.id().id] = uuid;
    if (uuid >= next_object_backup_id) next_object_backup_id = uuid + 1;
}

int Model::get_object_backup_id(ModelObject const& object)
{
    auto i = object_backup_id_map.find(object.id().id);
    if (i == object_backup_id_map.end()) {
        i = object_backup_id_map.insert(std::make_pair(object.id().id, next_object_backup_id++)).first;
    }
    return i->second;
}

int Model::get_object_backup_id(ModelObject const& object) const
{
    return object_backup_id_map.find(object.id().id)->second;
}

void Model::delete_material(t_model_material_id material_id)
{
    ModelMaterialMap::iterator i = this->materials.find(material_id);
    if (i != this->materials.end()) {
        delete i->second;
        this->materials.erase(i);
    }
}

void Model::clear_materials()
{
    for (auto &m : this->materials)
        delete m.second;
    this->materials.clear();
}

ModelMaterial* Model::add_material(t_model_material_id material_id)
{
    assert(! material_id.empty());
    ModelMaterial* material = this->get_material(material_id);
    if (material == nullptr)
        material = this->materials[material_id] = new ModelMaterial(this);
    return material;
}

ModelMaterial* Model::add_material(t_model_material_id material_id, const ModelMaterial &other)
{
    assert(! material_id.empty());
    // delete existing material if any
    ModelMaterial* material = this->get_material(material_id);
    delete material;
    // set new material
	material = new ModelMaterial(other);
	material->set_model(this);
    this->materials[material_id] = material;
    return material;
}

// makes sure all objects have at least one instance
bool Model::add_default_instances()
{
    // apply a default position to all objects not having one
    for (ModelObject *o : this->objects)
        if (o->instances.empty())
            o->add_instance();
    return true;
}

// this returns the bounding box of the *transformed* instances
BoundingBoxf3 Model::bounding_box_approx() const
{
    BoundingBoxf3 bb;
    for (ModelObject *o : this->objects)
        bb.merge(o->bounding_box_approx());
    return bb;
}

BoundingBoxf3 Model::bounding_box_exact() const
{
    BoundingBoxf3 bb;
    for (ModelObject *o : this->objects)
        bb.merge(o->bounding_box_exact());
    return bb;
}

BoundingBoxf3 Model::CalculateAssemblyBoundingBox(const ModelObjectPtrs& excludedObjects) const
{
    BoundingBoxf3 assemblyBox;
    for (const ModelObject* modelObject : objects)
    {
        if (modelObject == nullptr ||
            std::find(excludedObjects.begin(), excludedObjects.end(), modelObject) != excludedObjects.end())
        {
            continue;
        }

        assemblyBox.merge(modelObject->CalculateAssemblyBoundingBox());
    }

    return assemblyBox;
}

double Model::max_z() const
{
    double z = 0;
    for (ModelObject *o : this->objects)
        z = std::max(z, o->max_z());
    return z;
}

unsigned int Model::update_print_volume_state(const BuildVolume &build_volume)
{
    unsigned int num_printable = 0;
    for (ModelObject* model_object : this->objects)
        num_printable += model_object->update_instances_print_volume_state(build_volume);
    //BBS: add logs for build_volume
    const BoundingBoxf3& print_volume = build_volume.bounding_volume();
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(", print_volume {%1%, %2%, %3%} to {%4%, %5%, %6%}, got %7% printable istances")\
        %print_volume.min.x() %print_volume.min.y() %print_volume.min.z()%print_volume.max.x() %print_volume.max.y() %print_volume.max.z() %num_printable;
    return num_printable;
}

std::vector<const ModelInstance*> Model::printable_instances_outside(const std::vector<BuildVolume> &build_volumes) const
{
    std::vector<const ModelInstance*> out;
    for (const ModelObject *object : this->objects)
        for (const ModelInstance *instance : object->instances)
            if (object->printable && instance->printable &&
                std::all_of(build_volumes.begin(), build_volumes.end(), [instance](const BuildVolume &volume) {
                    return instance->calc_print_volume_state(volume) == ModelInstancePVS_Fully_Outside;
                }))
                out.push_back(instance);
    return out;
}

bool Model::center_instances_around_point(const Vec2d &point)
{
    BoundingBoxf3 bb;
    for (ModelObject *o : this->objects)
        for (size_t i = 0; i < o->instances.size(); ++ i)
            bb.merge(o->instance_bounding_box(i, false));

    Vec2d shift2 = point - to_2d(bb.center());
	if (std::abs(shift2(0)) < EPSILON && std::abs(shift2(1)) < EPSILON)
		// No significant shift, don't do anything.
		return false;

	Vec3d shift3 = Vec3d(shift2(0), shift2(1), 0.0);
	for (ModelObject *o : this->objects) {
		for (ModelInstance *i : o->instances)
			i->set_offset(i->get_offset() + shift3);
		o->invalidate_bounding_box();
	}
	return true;
}

// flattens everything to a single mesh
TriangleMesh Model::mesh() const
{
    TriangleMesh mesh;
    for (const ModelObject *o : this->objects)
        mesh.merge(o->mesh());
    return mesh;
}

void Model::duplicate_objects_grid(size_t x, size_t y, coordf_t dist)
{
    if (this->objects.size() > 1) throw "Grid duplication is not supported with multiple objects";
    if (this->objects.empty()) throw "No objects!";

    ModelObject* object = this->objects.front();
    object->clear_instances();

    Vec3d ext_size = object->bounding_box_exact().size() + dist * Vec3d::Ones();

    for (size_t x_copy = 1; x_copy <= x; ++x_copy) {
        for (size_t y_copy = 1; y_copy <= y; ++y_copy) {
            ModelInstance* instance = object->add_instance();
            instance->set_offset(Vec3d(ext_size(0) * (double)(x_copy - 1), ext_size(1) * (double)(y_copy - 1), 0.0));
        }
    }
}

void Model::rotate_and_center_objects(double angle_z)
{
    // The common center of the placed objects, taken before anything changes. Objects without instances lie in the
    // file's coordinates and turn around its origin.
    BoundingBoxf3 placed_bb;
    for (const ModelObject *object : this->objects)
        for (size_t i = 0; i < object->instances.size(); ++i)
            placed_bb.merge(object->instance_bounding_box(i));
    const Vec3d center = placed_bb.defined ? Vec3d(placed_bb.center().x(), placed_bb.center().y(), 0.) : Vec3d::Zero();

    if (angle_z != 0.) {
        const Transform3d turn          = Geometry::rotation_transform(angle_z * Vec3d::UnitZ());
        const Matrix3d    rotation      = turn.linear();
        const Transform3d around_center = Geometry::translation_transform(center) * turn * Geometry::translation_transform(-center);
        for (ModelObject *object : this->objects) {
            // The volumes are shared by all instances, so they can take the rotation only if it commutes with the
            // linear part (rotation, scale, mirror) of every instance; otherwise the instances take it.
            // The tolerance only absorbs rounding: the instances' path is exact, so doubtful cases go there.
            const auto commutes_with_turn = [&rotation](const ModelInstance *instance) {
                const Matrix3d linear   = instance->get_matrix_no_offset().linear();
                const double   residual = (linear * rotation - rotation * linear).cwiseAbs().maxCoeff();
                return residual <= 1e-9 * std::max(1., linear.cwiseAbs().maxCoeff());
            };
            const bool commutes = std::all_of(object->instances.begin(), object->instances.end(), commutes_with_turn);
            if (commutes) {
                // Each volume turns around the object's origin together with its offset, so a multi-part object keeps
                // its shape.
                for (ModelVolume *volume : object->volumes)
                    volume->set_transformation(turn * volume->get_matrix());
                for (ModelInstance *instance : object->instances)
                    instance->set_offset(center + rotation * (instance->get_offset() - center));
            } else {
                for (ModelInstance *instance : object->instances)
                    instance->set_transformation(Geometry::Transformation(around_center * instance->get_matrix()));
            }
            object->invalidate_bounding_box();
        }
    }

    for (ModelObject *object : this->objects) {
        const BoundingBoxf3 bb = object->full_raw_mesh_bounding_box();
        if (!bb.defined)
            continue;
        Vec3d shift = -bb.center();
        if (object->instances.empty()) {
            // Not placed yet: the shift is recorded for the parts merging and export, as center_around_origin() does.
            // Z stays for the multi-part check, and the object is centered in full when it is placed.
            shift.z() = 0.;
            object->translate(shift);
            object->origin_translation += shift;
        } else {
            object->translate(shift);
            // The instances take the opposite shift, so the object stays where it is. origin_translation records only
            // centering the instances do not compensate, so it does not change.
            for (ModelInstance *instance : object->instances)
                instance->set_offset(instance->get_offset() - instance->get_matrix_no_offset().linear() * shift);
        }
        object->invalidate_bounding_box();
    }
}


bool Model::looks_like_multipart_object() const
{
    if (this->objects.size() <= 1)
        return false;
    double zmin = std::numeric_limits<double>::max();
    for (const ModelObject *obj : this->objects) {
        if (obj->volumes.size() > 1 || obj->config.keys().size() > 1)
            return false;

        double zmin_this = obj->min_z();
        if (zmin == std::numeric_limits<double>::max())
            zmin = zmin_this;
        else if (std::abs(zmin - zmin_this) > EPSILON)
            // The Object don't share zmin.
            return true;
    }
    return false;
}

// Generate next extruder ID string, in the range of (1, max_extruders).
static inline int auto_extruder_id(unsigned int max_extruders, unsigned int &cntr)
{
    int out = ++ cntr;
    if (cntr == max_extruders)
    	cntr = 0;
    return out;
}

void Model::convert_multipart_object(unsigned int max_extruders)
{
    assert(this->objects.size() >= 2);
    if (this->objects.size() < 2)
        return;

    ModelObject* object = new ModelObject(this);
    object->input_file = this->objects.front()->input_file;
    object->name = boost::filesystem::path(this->objects.front()->input_file).stem().string();
    //FIXME copy the config etc?
    // Auto-Drop (D13): off only when every object put together has it off.
    object->auto_drop = merged_auto_drop(std::vector<const ModelObject*>(this->objects.begin(), this->objects.end()));

    unsigned int extruder_counter = 0;

	for (const ModelObject* o : this->objects)
    	for (const ModelVolume* v : o->volumes) {
            // If there are more than one object, put all volumes together
            // Each object may contain any number of volumes and instances
            // The volumes transformations are relative to the object containing them...
            Geometry::Transformation trafo_volume = v->get_transformation();
            // Revert the centering operation.
            trafo_volume.set_offset(trafo_volume.get_offset() - o->origin_translation);
            int counter = 1;
            auto copy_volume = [o, v, max_extruders, &counter, &extruder_counter](ModelVolume *new_v) {
                assert(new_v != nullptr);
                new_v->name = (counter > 1) ? o->name + "_" + std::to_string(counter++) : o->name;
                //BBS: Use extruder priority: volumn > object > default
                if (v->config.option("extruder"))
                    new_v->config.set("extruder", v->config.extruder());
                else if (o->config.option("extruder"))
                    new_v->config.set("extruder", o->config.extruder());

                return new_v;
            };
            if (o->instances.empty()) {
                copy_volume(object->add_volume(*v))->set_transformation(trafo_volume);
            } else {
                for (const ModelInstance* i : o->instances)
                    // ...so, transform everything to a common reference system (world)
                    copy_volume(object->add_volume(*v))->set_transformation(i->get_transformation() * trafo_volume);
            }
        }

    // commented-out to fix #2868
//    object->add_instance();
//    object->instances[0]->set_offset(object->raw_mesh_bounding_box().center());

    this->clear_objects();
    this->objects.push_back(object);
}

static constexpr const double volume_threshold_inches = 8.0; // 9 = 2*2*2;

bool Model::looks_like_imperial_units() const
{
    if (this->objects.size() == 0)
        return false;

    for (ModelObject* obj : this->objects)
        if (obj->get_object_stl_stats().volume < volume_threshold_inches) {
            if (!obj->is_cut())
                return true;
            bool all_cut_parts_look_like_imperial_units = true;
            for (ModelObject* obj_other : this->objects) {
                if (obj_other == obj)
                    continue;
                if (obj_other->cut_id.is_equal(obj->cut_id) && obj_other->get_object_stl_stats().volume >= volume_threshold_inches) {
                    all_cut_parts_look_like_imperial_units = false;
                    break;
                }
            }
            if (all_cut_parts_look_like_imperial_units)
                return true;
        }

    return false;
}

void Model::convert_from_imperial_units(bool only_small_volumes)
{
    static constexpr const float in_to_mm = 25.4f;
    for (ModelObject* obj : this->objects)
        if (! only_small_volumes || obj->get_object_stl_stats().volume < volume_threshold_inches) {
            obj->scale_mesh_after_creation(in_to_mm);
            for (ModelVolume* v : obj->volumes) {
                assert(! v->source.is_converted_from_meters);
                v->source.is_converted_from_inches = true;
            }
        }
}

static constexpr const double volume_threshold_meters = 0.008; // 0.008 = 0.2*0.2*0.2

bool Model::looks_like_saved_in_meters() const
{
    if (this->objects.size() == 0)
        return false;

    for (ModelObject* obj : this->objects)
        if (obj->get_object_stl_stats().volume < volume_threshold_meters)
            return true;

    return false;
}

void Model::convert_from_meters(bool only_small_volumes)
{
    static constexpr const double m_to_mm = 1000;
    for (ModelObject* obj : this->objects)
        if (! only_small_volumes || obj->get_object_stl_stats().volume < volume_threshold_meters) {
            obj->scale_mesh_after_creation(m_to_mm);
            for (ModelVolume* v : obj->volumes) {
                assert(! v->source.is_converted_from_inches);
                v->source.is_converted_from_meters = true;
            }
        }
}

static constexpr const double zero_volume = 0.0000000001;

int Model::removed_objects_with_zero_volume()
{
    if (objects.size() == 0)
        return 0;

    int removed = 0;
    for (int i = int(objects.size()) - 1; i >= 0; i--)
        if (objects[i]->get_object_stl_stats().volume < zero_volume) {
            delete_object(size_t(i));
            removed++;
        }
    return removed;
}

void Model::adjust_min_z()
{
    if (objects.empty())
        return;

    if (this->bounding_box_exact().min.z() < 0.0)
    {
        for (ModelObject* obj : objects)
        {
            if (obj != nullptr)
            {
                coordf_t obj_min_z = obj->min_z();
                if (obj_min_z < 0.0)
                    obj->translate_instances(Vec3d(0.0, 0.0, -obj_min_z));
            }
        }
    }
}

// Propose a filename including path derived from the ModelObject's input path.
// If object's name is filled in, use the object name, otherwise use the input name.
std::string Model::propose_export_file_name_and_path() const
{
    std::string input_file;
    for (const ModelObject *model_object : this->objects)
        for (ModelInstance *model_instance : model_object->instances)
            if (model_instance->is_printable()) {
                input_file = model_object->get_export_filename();

                if (!input_file.empty())
                    goto end;
                // Other instances will produce the same name, skip them.
                break;
            }
end:
    return input_file;
}

//BBS: add auxiliary files temp path
// BBS: backup all in one dir
std::string Model::get_auxiliary_file_temp_path()
{
    return get_backup_path("Auxiliaries");
}

// BBS: backup dir
// A fresh backup folder for a model under parent, named by date, pid and model id.
static std::string new_backup_path(const std::string &parent, size_t model_id)
{
    std::time_t t = std::time(0);
    std::tm* now_time = std::localtime(&t);
    std::stringstream buf;
    buf << "/snapmaker_orca_model/";
    buf << std::put_time(now_time, "%a_%b_%d/%H_%M_%S#");
    buf << get_current_pid() << "#";
    buf << model_id;
    return boost::filesystem::path(parent).string() + buf.str();
}

std::string Model::get_backup_path()
{
    bool generated = false;
    if (backup_path.empty())
    {
        backup_path = new_backup_path(temporary_dir(), this->id().id);
        generated = true;
        BOOST_LOG_TRIVIAL(info) << boost::format("model %1%, id %2%, backup_path empty, set to %3%")%this%this->id().id%backup_path;
    }
    auto create_backup_dirs = [this, generated]() -> bool {
        boost::filesystem::path temp_path(backup_path);
        try {
            if (generated && boost::filesystem::exists(temp_path))
            {
                BOOST_LOG_TRIVIAL(info) << boost::format("model %1%, id %2%, remove previous %3%")%this%this->id().id%backup_path;
                boost::filesystem::remove_all(temp_path);
            }
            if (!boost::filesystem::exists(temp_path))
            {
                BOOST_LOG_TRIVIAL(info) << "create /3D/Objects in " << temp_path;
                boost::filesystem::create_directories(backup_path + "/3D/Objects");
                BOOST_LOG_TRIVIAL(info) << "create /Metadata in " << temp_path;
                boost::filesystem::create_directories(backup_path + "/Metadata");
                BOOST_LOG_TRIVIAL(info) << "create /lock.txt in " << temp_path;
                save_string_file(backup_path + "/lock.txt",
                    boost::lexical_cast<std::string>(get_current_pid()));
            }
            return true;
        } catch (std::exception &ex) {
            BOOST_LOG_TRIVIAL(error) << "Failed to create backup path" << temp_path << ": " << ex.what();
            return false;
        }
    };
    if (!create_backup_dirs() && generated) {
        // temporary_dir() is unset or not writable (unset, the path is "/snapmaker_orca_model", read-only
        // on macOS). The 3MF importer extracts the project settings into this folder, so fall back to the
        // system temp folder rather than hand out one nothing can be written to.
        boost::system::error_code ec;
        const boost::filesystem::path system_temp = boost::filesystem::temp_directory_path(ec);
        if (!ec && !system_temp.empty()) {
#ifdef _WIN32
            // Wide path to UTF-8: path::string() is a narrow ACP conversion on Windows and mangles a
            // non-ASCII %TEMP% (an accented user name). wstring() can throw under a C locale on POSIX,
            // so this stays Windows only.
            const std::string system_temp_utf8 = boost::nowide::narrow(system_temp.wstring());
#else
            const std::string system_temp_utf8 = system_temp.string();
#endif
            backup_path = new_backup_path(system_temp_utf8, this->id().id);
            BOOST_LOG_TRIVIAL(warning) << boost::format("model %1%, id %2%, backup path falls back to %3%")%this%this->id().id%backup_path;
            create_backup_dirs();
        }
    }

    return backup_path;
}

void Model::remove_backup_path_if_exist()
{
    if (!backup_path.empty()) {
        boost::filesystem::path temp_path(backup_path);
        if (boost::filesystem::exists(temp_path))
        {
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format("model %1%, id %2% remove backup_path %3%")%this%this->id().id%backup_path;
            boost::filesystem::remove_all(temp_path);
        }
	backup_path.clear();
    }
}

std::string Model::get_backup_path(const std::string &sub_path)
{
    auto path = get_backup_path() + "/" + sub_path;
    try {
        if (!boost::filesystem::exists(path)) {
            BOOST_LOG_TRIVIAL(info) << "create missing sub_path" << path;
            boost::filesystem::create_directories(path);
        }
    } catch (std::exception &ex) {
        BOOST_LOG_TRIVIAL(error) << "Failed to create missing sub_path" << path << ": " << ex.what();
    }
    return path;
}

void Model::set_backup_path(std::string const& path)
{
    if (backup_path == path)
        return;
    if ("detach" == path) {
        backup_path.clear();
        return;
    }
    if (!backup_path.empty()) {
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__<<boost::format(", model %1%, id %2%, remove previous backup %3%")%this%this->id().id%backup_path;
        Slic3r::remove_backup(*this, true);
    }
    backup_path = path;
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__<<boost::format(", model %1%, id %2%, set backup to %3%")%this%this->id().id%backup_path;
}

void Model::load_from(Model& model)
{
    this->texture_mesh.reset();
    set_backup_path(model.get_backup_path());
    model.backup_path.clear();
    object_backup_id_map = model.object_backup_id_map;
    next_object_backup_id = model.next_object_backup_id;
    design_info = model.design_info;
    stl_design_id = model.stl_design_id;
    stl_design_country = model.stl_design_country;
    model_info  = model.model_info;
    profile_info  = model.profile_info;
    pricing = model.pricing;
    mk_name = model.mk_name;
    mk_version = model.mk_version;
    md_name = model.md_name;
    md_value = model.md_value;
    model.design_info.reset();
    model.model_info.reset();
    model.profile_info.reset();
    model.calib_pa_pattern.reset();
}

// BBS: backup
void Model::set_need_backup()
{
    need_backup = true;
}

std::string Model::propose_export_file_name_and_path(const std::string &new_extension) const
{
    return boost::filesystem::path(this->propose_export_file_name_and_path()).replace_extension(new_extension).string();
}

bool Model::is_fdm_support_painted() const
{
    return std::any_of(this->objects.cbegin(), this->objects.cend(), [](const ModelObject *mo) { return mo->is_fdm_support_painted(); });
}

bool Model::is_seam_painted() const
{
    return std::any_of(this->objects.cbegin(), this->objects.cend(), [](const ModelObject *mo) { return mo->is_seam_painted(); });
}

bool Model::is_mm_painted() const
{
    return std::any_of(this->objects.cbegin(), this->objects.cend(), [](const ModelObject *mo) { return mo->is_mm_painted(); });
}

bool Model::is_fuzzy_skin_painted() const
{
    return std::any_of(this->objects.cbegin(), this->objects.cend(), [](const ModelObject *mo) { return mo->is_fuzzy_skin_painted(); });
}

bool Model::is_inset_painted() const
{
    return std::any_of(this->objects.cbegin(), this->objects.cend(), [](const ModelObject *mo) { return mo->is_inset_painted(); });
}

bool Model::is_open_top_painted() const
{
    return std::any_of(this->objects.cbegin(), this->objects.cend(), [](const ModelObject *mo) { return mo->is_open_top_painted(); });
}


static void add_cut_volume(TriangleMesh& mesh, ModelObject* object, const ModelVolume* src_volume, const Transform3d& cut_matrix, const std::string& suffix = {}, ModelVolumeType type = ModelVolumeType::MODEL_PART)
{
    if (mesh.empty())
        return;

    mesh.transform(cut_matrix);
    ModelVolume* vol = object->add_volume(mesh);
    vol->set_type(type);

    vol->name = src_volume->name + suffix;
    // Don't copy the config's ID.
    vol->config.assign_config(src_volume->config);
    assert(vol->config.id().valid());
    assert(vol->config.id() != src_volume->config.id());
    if (const ModelMaterial *material = src_volume->material())
        vol->set_material(src_volume->material_id(), *material);
    vol->cut_info = src_volume->cut_info;
}

ModelObject::~ModelObject()
{
    this->clear_volumes();
    this->clear_instances();
}

// maintains the m_model pointer
ModelObject& ModelObject::assign_copy(const ModelObject &rhs)
{
	assert(this->id().invalid() || this->id() == rhs.id());
	assert(this->config.id().invalid() || this->config.id() == rhs.config.id());
	this->copy_id(rhs);

    this->name                        = rhs.name;
    //BBS: add module name
    this->module_name                 = rhs.module_name;
    this->input_file                  = rhs.input_file;
    this->layerling_design            = rhs.layerling_design;
    // Copies the config's ID
    this->config                      = rhs.config;
    assert(this->config.id() == rhs.config.id());
    this->sla_support_points          = rhs.sla_support_points;
    this->sla_points_status           = rhs.sla_points_status;
    this->sla_drain_holes             = rhs.sla_drain_holes;
    this->brim_points                 = rhs.brim_points;
    this->layer_config_ranges         = rhs.layer_config_ranges;
    this->height_colour_patterns      = rhs.height_colour_patterns;
    this->image_object_recipe         = rhs.image_object_recipe;
    this->layer_height_profile        = rhs.layer_height_profile;
    this->printable                   = rhs.printable;
    this->auto_drop                   = rhs.auto_drop;
    this->origin_translation          = rhs.origin_translation;
    this->cut_id.copy(rhs.cut_id);
    // RE-EDITABLE CUTS: the recipe describes the cut this object came out of, so a
    // copy of the object is a copy of that history too.
    this->cut_recipe                  = rhs.cut_recipe;
    this->copy_transformation_caches(rhs);

    this->clear_volumes();
    this->volumes.reserve(rhs.volumes.size());
    for (ModelVolume *model_volume : rhs.volumes) {
        this->volumes.emplace_back(new ModelVolume(*model_volume));
        this->volumes.back()->set_model_object(this);
    }
    this->clear_instances();
	this->instances.reserve(rhs.instances.size());
    for (const ModelInstance *model_instance : rhs.instances) {
        this->instances.emplace_back(new ModelInstance(*model_instance));
        this->instances.back()->set_model_object(this);
    }

    return *this;
}

// maintains the m_model pointer
ModelObject& ModelObject::assign_copy(ModelObject &&rhs)
{
	assert(this->id().invalid());
    this->copy_id(rhs);

    this->name                        = std::move(rhs.name);
    //BBS: add module name
    this->module_name                 = std::move(rhs.module_name);
    this->input_file                  = std::move(rhs.input_file);
    this->layerling_design            = std::move(rhs.layerling_design);
    // Moves the config's ID
    this->config                      = std::move(rhs.config);
    assert(this->config.id() == rhs.config.id());
    this->sla_support_points          = std::move(rhs.sla_support_points);
    this->sla_points_status           = std::move(rhs.sla_points_status);
    this->sla_drain_holes             = std::move(rhs.sla_drain_holes);
    this->brim_points                 = std::move(brim_points);
    this->layer_config_ranges         = std::move(rhs.layer_config_ranges);
    this->height_colour_patterns      = std::move(rhs.height_colour_patterns);
    this->image_object_recipe         = std::move(rhs.image_object_recipe);
    this->layer_height_profile        = std::move(rhs.layer_height_profile);
    this->printable                   = std::move(rhs.printable);
    this->auto_drop                   = rhs.auto_drop;
    this->origin_translation          = std::move(rhs.origin_translation);
    this->copy_transformation_caches(rhs);

    this->clear_volumes();
	this->volumes = std::move(rhs.volumes);
	rhs.volumes.clear();
    for (ModelVolume *model_volume : this->volumes)
        model_volume->set_model_object(this);
    this->clear_instances();
	this->instances = std::move(rhs.instances);
	rhs.instances.clear();
    for (ModelInstance *model_instance : this->instances)
        model_instance->set_model_object(this);

    return *this;
}

void ModelObject::assign_new_unique_ids_recursive()
{
    this->set_new_unique_id();
    for (ModelVolume *model_volume : this->volumes)
        model_volume->assign_new_unique_ids_recursive();
    for (ModelInstance *model_instance : this->instances)
        model_instance->assign_new_unique_ids_recursive();
    this->layer_height_profile.set_new_unique_id();
}

// Clone this ModelObject including its volumes and instances, keep the IDs of the copies equal to the original.
// Called by Print::apply() to clone the Model / ModelObject hierarchy to the back end for background processing.
//ModelObject* ModelObject::clone(Model *parent)
//{
//    return new ModelObject(parent, *this, true);
//}


// BBS: production extension
int ModelObject::get_backup_id() const { return m_model ? get_model()->get_object_backup_id(*this) : -1; }

// BBS: Boolean Operations impl. - MusangKing
bool ModelObject::make_boolean(ModelObject *cut_object, const std::string &boolean_opts)
{
    // merge meshes into single volume instead of multi-parts object
    if (this->volumes.size() != 1) {
        // we can't merge meshes if there's not just one volume
        return false;
    }
    std::vector<TriangleMesh> new_meshes;

    const TriangleMesh &cut_mesh = cut_object->mesh();
    MeshBoolean::mcut::make_boolean(this->mesh(), cut_mesh, new_meshes, boolean_opts);

    this->clear_volumes();
    int i = 1;
    for (TriangleMesh &mesh : new_meshes) {
        ModelVolume *vol = this->add_volume(mesh);
        vol->name        = this->name + "_" + std::to_string(i++);
    }
    return true;
}

ModelVolume *ModelObject::add_volume(const TriangleMesh &mesh, bool modify_to_center_geometry)
{
    ModelVolume* v = new ModelVolume(this, mesh);
    this->volumes.push_back(v);
    if (modify_to_center_geometry) {
        v->center_geometry_after_creation();
        this->invalidate_bounding_box();
    }
    // BBS: backup
    Slic3r::save_object_mesh(*this);
    return v;
}

ModelVolume *ModelObject::add_volume(TriangleMesh &&mesh, ModelVolumeType type /*= ModelVolumeType::MODEL_PART*/, bool modify_to_center_geometry)
{
    ModelVolume* v = new ModelVolume(this, std::move(mesh), type);
    this->volumes.push_back(v);
    if (modify_to_center_geometry) {
        v->center_geometry_after_creation();
        this->invalidate_bounding_box();
    }
    // BBS: backup
    Slic3r::save_object_mesh(*this);
    return v;
}

ModelVolume* ModelObject::add_volume(const ModelVolume &other, ModelVolumeType type /*= ModelVolumeType::INVALID*/)
{
    ModelVolume* v = new ModelVolume(this, other);
    if (type != ModelVolumeType::INVALID && v->type() != type)
        v->set_type(type);

    v->cut_info = other.cut_info;

    this->volumes.push_back(v);
	// The volume should already be centered at this point of time when copying shared pointers of the triangle mesh and convex hull.
//	v->center_geometry_after_creation();
//    this->invalidate_bounding_box();
    // BBS: backup
    Slic3r::save_object_mesh(*this);
    return v;
}

ModelVolume* ModelObject::add_volume(const ModelVolume &other, TriangleMesh &&mesh)
{
    ModelVolume* v = new ModelVolume(this, other, std::move(mesh));
    this->volumes.push_back(v);
    v->center_geometry_after_creation();
    this->invalidate_bounding_box();
    // BBS: backup
    Slic3r::save_object_mesh(*this);
    return v;
}

ModelVolume* ModelObject::add_volume_with_shared_mesh(const ModelVolume &other, ModelVolumeType type /*= ModelVolumeType::INVALID*/)
{
    ModelVolume* v = new ModelVolume(this, other.m_mesh);
    if (type != ModelVolumeType::INVALID && v->type() != type)
        v->set_type(type);
    this->volumes.push_back(v);
	// The volume should already be centered at this point of time when copying shared pointers of the triangle mesh and convex hull.
//	v->center_geometry_after_creation();
//    this->invalidate_bounding_box();
    // BBS: backup
    Slic3r::save_object_mesh(*this);
    return v;
}

ModelVolume* ModelObject::replace_volume_with_object_mesh(size_t src_idx, TriangleMesh &&mesh_in_object_coords, const std::string &name_suffix,
                                                          const std::vector<PaintTransfer::Source> *paint_sources)
{
    assert(src_idx < this->volumes.size());
    const ModelVolume *old_volume = this->volumes[src_idx];
    // add_volume() centres the mesh and sets the volume offset to the centre it removed, with
    // an identity rotation / scale: the source's rotation, scale and mirror are already baked
    // into the object-space mesh. That transformation is exactly right and must be kept.
    // (It used to be overwritten with the SOURCE volume's offset, which moved the result by
    // source offset - result centre: a different direction for every part pair.)
    ModelVolume       *new_volume = this->add_volume(std::move(mesh_in_object_coords), old_volume->type());
    new_volume->name = old_volume->name + " - " + name_suffix;
    new_volume->set_new_unique_id();
    new_volume->config.apply(old_volume->config);
    new_volume->set_type(old_volume->type());
    new_volume->set_material_id(old_volume->material_id());
    // Keep paint v2 (NeotkoCM keep-painting-sm240, re-ported from PR #605): the result is painted
    // from the inputs while they still exist - support, seam, colour and fuzzy skin, and the skin
    // of an input with another filament keeps that filament; a Difference's tool leaves its wall
    // plain. An airbrushed input keeps the colour as before: no colour layer is carried, and the
    // field is re-baked below.
    if (paint_sources != nullptr && new_volume->is_model_part())
        PaintTransfer::paint_boolean_result(*paint_sources, *new_volume);
    // Airbrush P3 (A4): the boolean drops the paint, but the colour field is position-keyed, so the
    // spray comes back on the result where it still has surface (over no other paint, as before).
    if (old_volume->airbrush_field && new_volume->is_model_part()) {
        const TriangleSelector::TriangleSplittingData none;
        Airbrush::airbrush_carry_field(*new_volume, *old_volume->airbrush_field, old_volume->mesh().its, old_volume->mmu_segmentation_facets.get_data(),
                                       new_volume->get_matrix().inverse() * old_volume->get_matrix(), &none);
    }

    // The new volume takes the source's slot; the source is deleted.
    std::swap(this->volumes[src_idx], this->volumes.back());
    this->delete_volume(this->volumes.size() - 1);
    return new_volume;
}

void ModelObject::delete_volume(size_t idx)
{
    ModelVolumePtrs::iterator i = this->volumes.begin() + idx;
    delete *i;
    this->volumes.erase(i);

    if (this->volumes.size() == 1)
    {
        // only one volume left
        // we need to collapse the volume transform into the instances transforms because now when selecting this volume
        // it will be seen as a single full instance ans so its volume transform may be ignored
        ModelVolume* v = this->volumes.front();
        Transform3d v_t = v->get_transformation().get_matrix();
        for (ModelInstance* inst : this->instances)
        {
            inst->set_transformation(Geometry::Transformation(inst->get_transformation().get_matrix() * v_t));
            // ORCA: Same for the pose in the assembly view, otherwise the object turns or moves there.
            if (inst->is_assemble_initialized())
                inst->set_assemble_from_transform(inst->get_assemble_transformation().get_matrix() * v_t);
        }
        Geometry::Transformation t;
        v->set_transformation(t);
        v->set_new_unique_id();
    }

    this->invalidate_bounding_box();
    // BBS: backup
    Slic3r::save_object_mesh(*this);
}

void ModelObject::clear_volumes()
{
    for (ModelVolume *v : this->volumes)
        delete v;
    this->volumes.clear();
    this->invalidate_bounding_box();
    // BBS: backup: do not save
    // Slic3r::save_object_mesh(*this);
}

bool ModelObject::is_fdm_support_painted() const
{
    return std::any_of(this->volumes.cbegin(), this->volumes.cend(), [](const ModelVolume *mv) { return mv->is_fdm_support_painted(); });
}

bool ModelObject::is_seam_painted() const
{
    return std::any_of(this->volumes.cbegin(), this->volumes.cend(), [](const ModelVolume *mv) { return mv->is_seam_painted(); });
}

bool ModelObject::is_mm_painted() const
{
    return std::any_of(this->volumes.cbegin(), this->volumes.cend(), [](const ModelVolume *mv) { return mv->is_mm_painted(); });
}

bool ModelObject::is_fuzzy_skin_painted() const
{
    return std::any_of(this->volumes.cbegin(), this->volumes.cend(), [](const ModelVolume *mv) { return mv->is_fuzzy_skin_painted(); });
}

bool ModelObject::is_inset_painted() const
{
    return std::any_of(this->volumes.cbegin(), this->volumes.cend(), [](const ModelVolume *mv) { return mv->is_model_part() && mv->is_inset_painted(); });
}

bool ModelObject::is_open_top_painted() const
{
    return std::any_of(this->volumes.cbegin(), this->volumes.cend(), [](const ModelVolume *mv) { return mv->is_model_part() && mv->is_open_top_painted(); });
}

void ModelObject::sort_volumes(bool full_sort)
{
    // sort volumes inside the object to order "Model Part, Negative Volume, Modifier, Support Blocker and Support Enforcer. "
    if (full_sort)
        std::stable_sort(volumes.begin(), volumes.end(), [](ModelVolume* vl, ModelVolume* vr) {
            // Special handling for Precise Seam modifiers: group-based sorting with user order preservation
            if (vl->is_precise_seam() && vr->is_precise_seam()) {
                // Strong (center/left/right) always before weak (enforced/blocked/neutral)
                bool vl_strong = vl->is_precise_seam_strong();
                bool vr_strong = vr->is_precise_seam_strong();
                if (vl_strong != vr_strong)
                    return vl_strong; // strong < weak → strong group appears first

                // Within same group (both strong or both weak): preserve current order
                // stable_sort will maintain relative positions when comparator returns false
                return false;
            }

            // For non-Precise-Seam or mixed types: use standard enum-based ordering
            return vl->type() < vr->type();
        });
    // sort have to controll "place" of the support blockers/enforcers. But one of the model parts have to be on the first place.
    else
        std::stable_sort(volumes.begin(), volumes.end(), [](ModelVolume* vl, ModelVolume* vr) {
            ModelVolumeType vl_type = vl->type() > ModelVolumeType::PARAMETER_MODIFIER ? vl->type() : ModelVolumeType::PARAMETER_MODIFIER;
            ModelVolumeType vr_type = vr->type() > ModelVolumeType::PARAMETER_MODIFIER ? vr->type() : ModelVolumeType::PARAMETER_MODIFIER;

            // Apply same Precise Seam grouping logic for partial sort
            if (vl->is_precise_seam() && vr->is_precise_seam()) {
                bool vl_strong = vl->is_precise_seam_strong();
                bool vr_strong = vr->is_precise_seam_strong();
                if (vl_strong != vr_strong)
                    return vl_strong;
                return false; // preserve order within same group
            }

            return vl_type < vr_type;
        });
}

ModelInstance* ModelObject::add_instance()
{
    ModelInstance* i = new ModelInstance(this);
    this->instances.push_back(i);
    this->invalidate_bounding_box();
    // BBS: backup: do not save
    if (this->instances.size() == 1)
        Slic3r::save_object_mesh(*this);
    return i;
}

ModelInstance* ModelObject::add_instance(const ModelInstance &other)
{
    ModelInstance* i = new ModelInstance(this, other);
    this->instances.push_back(i);
    this->invalidate_bounding_box();
    return i;
}

ModelInstance* ModelObject::add_instance(const Vec3d &offset, const Vec3d &scaling_factor, const Vec3d &rotation, const Vec3d &mirror)
{
    auto *instance = add_instance();
    instance->set_offset(offset);
    instance->set_scaling_factor(scaling_factor);
    instance->set_rotation(rotation);
    instance->set_mirror(mirror);
    return instance;
}

void ModelObject::delete_instance(size_t idx)
{
    ModelInstancePtrs::iterator i = this->instances.begin() + idx;
    delete *i;
    this->instances.erase(i);
    this->invalidate_bounding_box();
}

void ModelObject::delete_last_instance()
{
    this->delete_instance(this->instances.size() - 1);
}

void ModelObject::clear_instances()
{
    for (ModelInstance *i : this->instances)
        delete i;
    this->instances.clear();
    this->invalidate_bounding_box();
}

// Returns the bounding box of the transformed instances.
// This bounding box is approximate and not snug.
const BoundingBoxf3& ModelObject::bounding_box_approx() const
{
    if (! m_bounding_box_approx_valid) {
        m_bounding_box_approx_valid = true;
        BoundingBoxf3 raw_bbox = this->raw_mesh_bounding_box();
        m_bounding_box_approx.reset();
        for (const ModelInstance *i : this->instances)
            m_bounding_box_approx.merge(i->transform_bounding_box(raw_bbox));
    }
    return m_bounding_box_approx;
}

// Returns the bounding box of the transformed instances.
// This bounding box is approximate and not snug.
const BoundingBoxf3& ModelObject::bounding_box_exact() const
{
    if (! m_bounding_box_exact_valid) {
        m_bounding_box_exact_valid = true;
        m_min_max_z_valid = true;
        m_bounding_box_exact.reset();
        for (size_t i = 0; i < this->instances.size(); ++ i)
            m_bounding_box_exact.merge(this->instance_bounding_box(i));
    }
    return m_bounding_box_exact;
}

BoundingBoxf3 ModelObject::CalculateAssemblyBoundingBox() const
{
    BoundingBoxf3 assemblyBox;
    const BoundingBoxf3 rawBox = raw_mesh_bounding_box();
    if (!rawBox.defined)
    {
        return assemblyBox;
    }

    for (const ModelInstance* instance : instances)
    {
        if (instance != nullptr)
        {
            assemblyBox.merge(rawBox.transformed(instance->get_assemble_transformation().get_matrix()));
        }
    }

    return assemblyBox;
}

double ModelObject::min_z() const
{
    const_cast<ModelObject*>(this)->update_min_max_z();
    return m_bounding_box_exact.min.z();
}

double ModelObject::max_z() const
{
    const_cast<ModelObject*>(this)->update_min_max_z();
    return m_bounding_box_exact.max.z();
}

void ModelObject::update_min_max_z()
{
    assert(! this->instances.empty());
    if (! m_min_max_z_valid && ! this->instances.empty()) {
        m_min_max_z_valid = true;
        std::tie(m_bounding_box_exact.min.z(), m_bounding_box_exact.max.z()) = this->instance_min_max_z(*this->instances.front());
    }
}

std::pair<double, double> ModelObject::instance_min_max_z(const ModelInstance &instance) const
{
    const Transform3d mat_instance = instance.get_transformation().get_matrix();
    double global_min_z = std::numeric_limits<double>::max();
    double global_max_z = - std::numeric_limits<double>::max();
    for (const ModelVolume *v : this->volumes)
        if (v->is_model_part()) {
            const Transform3d m = mat_instance * v->get_matrix();
            const Vec3d  row_z   = m.linear().row(2).cast<double>();
            const double shift_z = m.translation().z();
            double this_min_z = std::numeric_limits<double>::max();
            double this_max_z = - std::numeric_limits<double>::max();
            for (const Vec3f &p : v->mesh().its.vertices) {
                double z = row_z.dot(p.cast<double>());
                this_min_z = std::min(this_min_z, z);
                this_max_z = std::max(this_max_z, z);
            }
            this_min_z += shift_z;
            this_max_z += shift_z;
            global_min_z = std::min(global_min_z, this_min_z);
            global_max_z = std::max(global_max_z, this_max_z);
        }
    return { global_min_z, global_max_z };
}

// A mesh containing all transformed instances of this object.
TriangleMesh ModelObject::mesh() const
{
    TriangleMesh mesh;
    TriangleMesh raw_mesh = this->raw_mesh();
    for (const ModelInstance *i : this->instances) {
        TriangleMesh m = raw_mesh;
        i->transform_mesh(&m);
        mesh.merge(m);
    }
    return mesh;
}

// Non-transformed (non-rotated, non-scaled, non-translated) sum of non-modifier object volumes.
// Currently used by ModelObject::mesh(), to calculate the 2D envelope for 2D plater
// and to display the object statistics at ModelObject::print_info().
TriangleMesh ModelObject::raw_mesh() const
{
    TriangleMesh mesh;
    for (const ModelVolume *v : this->volumes)
        if (v->is_model_part())
        {
            TriangleMesh vol_mesh(v->mesh());
            vol_mesh.transform(v->get_matrix());
            mesh.merge(vol_mesh);
        }
    return mesh;
}

// One single volume of this object in world coordinates: instance matrix * volume matrix.
// Unlike raw_mesh() this keeps modifiers, negative volumes and support blockers/enforcers -
// they are all meshes and the user may want any of them exported. Passing fix_left_handed
// to TriangleMesh::transform flips the triangle winding when the combined transform mirrors,
// exactly as the whole-object export path does, so normals still point outwards.
TriangleMesh ModelObject::volume_mesh_in_world(int instance_idx, int volume_idx) const
{
    if (volume_idx < 0 || volume_idx >= int(this->volumes.size()))
        return TriangleMesh();

    TriangleMesh mesh(this->volumes[volume_idx]->mesh());
    Transform3d  trafo = this->volumes[volume_idx]->get_matrix();
    if (instance_idx >= 0 && instance_idx < int(this->instances.size()))
        trafo = this->instances[instance_idx]->get_matrix() * trafo;
    mesh.transform(trafo, true);
    return mesh;
}

// Non-transformed (non-rotated, non-scaled, non-translated) sum of non-modifier object volumes.
// Currently used by ModelObject::mesh(), to calculate the 2D envelope for 2D plater
// and to display the object statistics at ModelObject::print_info().
indexed_triangle_set ModelObject::raw_indexed_triangle_set() const
{
    size_t num_vertices = 0;
    size_t num_faces    = 0;
    for (const ModelVolume *v : this->volumes)
        if (v->is_model_part()) {
            num_vertices += v->mesh().its.vertices.size();
            num_faces    += v->mesh().its.indices.size();
        }
    indexed_triangle_set out;
    out.vertices.reserve(num_vertices);
    out.indices.reserve(num_faces);
    for (const ModelVolume *v : this->volumes)
        if (v->is_model_part()) {
            size_t i = out.vertices.size();
            size_t j = out.indices.size();
            append(out.vertices, v->mesh().its.vertices);
            append(out.indices,  v->mesh().its.indices);
            // Orca: Point the volume's triangles at its own vertices, which follow those of the volumes before it.
            for (size_t k = j; k < out.indices.size(); ++ k)
                out.indices[k] += stl_triangle_vertex_indices::Constant(int(i));
            const Transform3d& m = v->get_matrix();
            for (; i < out.vertices.size(); ++ i)
                out.vertices[i] = (m * out.vertices[i].cast<double>()).cast<float>().eval();
            if (v->is_left_handed()) {
                for (; j < out.indices.size(); ++ j)
                    std::swap(out.indices[j][0], out.indices[j][1]);
            }
        }
    return out;
}


const BoundingBoxf3& ModelObject::raw_mesh_bounding_box() const
{
    if (! m_raw_mesh_bounding_box_valid) {
        m_raw_mesh_bounding_box_valid = true;
        m_raw_mesh_bounding_box.reset();
        for (const ModelVolume *v : this->volumes)
            if (v->is_model_part())
                m_raw_mesh_bounding_box.merge(v->mesh().transformed_bounding_box(v->get_matrix()));
    }
    return m_raw_mesh_bounding_box;
}

BoundingBoxf3 ModelObject::full_raw_mesh_bounding_box() const
{
	BoundingBoxf3 bb;
	for (const ModelVolume *v : this->volumes)
		bb.merge(v->mesh().transformed_bounding_box(v->get_matrix()));
	return bb;
}

// A transformed snug bounding box around the non-modifier object volumes, without the translation applied.
// This bounding box is only used for the actual slicing and for layer editing UI to calculate the layers.
const BoundingBoxf3& ModelObject::raw_bounding_box() const
{
    if (! m_raw_bounding_box_valid) {
        m_raw_bounding_box_valid = true;
        m_raw_bounding_box.reset();
        if (this->instances.empty())
            throw Slic3r::InvalidArgument("Can't call raw_bounding_box() with no instances");

        const Transform3d inst_matrix = this->instances.front()->get_transformation().get_matrix_no_offset();
        for (const ModelVolume *v : this->volumes)
            if (v->is_model_part())
                m_raw_bounding_box.merge(v->mesh().transformed_bounding_box(inst_matrix * v->get_matrix()));
    }
	return m_raw_bounding_box;
}

// This returns an accurate snug bounding box of the transformed object instance, without the translation applied.
BoundingBoxf3 ModelObject::instance_bounding_box(size_t instance_idx, bool dont_translate) const {
    return instance_bounding_box(*this->instances[instance_idx], dont_translate);
}

BoundingBoxf3 ModelObject::instance_bounding_box(const ModelInstance &instance, bool dont_translate) const
{
    BoundingBoxf3 bb;
    const Transform3d inst_matrix = dont_translate ?
        instance.get_transformation().get_matrix_no_offset() :
        instance.get_transformation().get_matrix();

    for (ModelVolume *v : this->volumes) {
        if (v->is_model_part())
            bb.merge(v->mesh().transformed_bounding_box(inst_matrix * v->get_matrix()));
    }
    return bb;
}


//BBS: add convex bounding box
BoundingBoxf3 ModelObject::instance_convex_hull_bounding_box(size_t instance_idx, bool dont_translate) const
{
    return instance_convex_hull_bounding_box(this->instances[instance_idx], dont_translate);
}

BoundingBoxf3 ModelObject::instance_convex_hull_bounding_box(const ModelInstance* instance, bool dont_translate) const
{
    BoundingBoxf3 bb;
    const Transform3d inst_matrix = dont_translate ? instance->get_transformation().get_matrix_no_offset() :
                                                     instance->get_transformation().get_matrix();
    for (ModelVolume* v : this->volumes) {
        if (v->is_model_part())
            bb.merge(v->get_convex_hull().transformed_bounding_box(inst_matrix * v->get_matrix()));
    }
    return bb;
}


// Calculate 2D convex hull of of a projection of the transformed printable volumes into the XY plane.
// This method is cheap in that it does not make any unnecessary copy of the volume meshes.
// This method is used by the auto arrange function.
Polygon ModelObject::convex_hull_2d(const Transform3d& trafo_instance) const
{
#if 0
    Points pts;

    for (const ModelVolume* v : volumes) {
        if (v->is_model_part())
            //BBS: use convex hull vertex instead of all
            append(pts, its_convex_hull_2d_above(v->get_convex_hull().its, (trafo_instance * v->get_matrix()).cast<float>(), 0.0f).points);
            //append(pts, its_convex_hull_2d_above(v->mesh().its, (trafo_instance * v->get_matrix()).cast<float>(), 0.0f).points);
    }
    return Geometry::convex_hull(std::move(pts));
#else
    Points pts;
    for (const ModelVolume *v : this->volumes)
        if (v->is_model_part()) {
            const Polygon& volume_hull = v->get_convex_hull_2d(trafo_instance);

            pts.insert(pts.end(), volume_hull.points.begin(), volume_hull.points.end());
        }

    //std::sort(pts.begin(), pts.end(), [](const Point& a, const Point& b) { return a(0) < b(0) || (a(0) == b(0) && a(1) < b(1)); });
    //pts.erase(std::unique(pts.begin(), pts.end(), [](const Point& a, const Point& b) { return a(0) == b(0) && a(1) == b(1); }), pts.end());
    /*std::vector<Points> points;
    //points.push_back(pts);
    Polygon hull = Geometry::convex_hull(std::move(pts));
    static int irun = 0;
    BoundingBox bbox_svg;

    bbox_svg.merge(get_extents(pts));
    bbox_svg.merge(get_extents(hull));
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": bbox_svg.min{%1%,%2%} max{%3%,%4%}, points count %5%")% bbox_svg.min.x()% bbox_svg.min.y()% bbox_svg.max.x()% bbox_svg.max.y()%points[0].size();
    {
        std::stringstream stri;
        stri << "convex_2d_hull_" << irun << ".svg";
        SVG svg(stri.str(), bbox_svg);

        std::vector<Polygon> hulls;
        hulls.push_back(hull);
        svg.draw(to_polylines(points), "blue");
        svg.draw(to_polylines(hulls), "red");
        svg.Close();
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": stri %1%, Polygon.size %2%, point[0] {%3%, %4%}, point[1] {%5%, %6%}")% stri.str()% hull.size()% hull[0].x()% hull[0].y()% hull[1].x()% hull[1].y();
    }
    ++ irun;
    return hull;*/
    return Geometry::convex_hull(std::move(pts));
#endif
}

void ModelObject::center_around_origin(bool include_modifiers)
{
    // calculate the displacements needed to
    // center this object around the origin
    const BoundingBoxf3 bb = include_modifiers ? full_raw_mesh_bounding_box() : raw_mesh_bounding_box();

    // Shift is the vector from the center of the bounding box to the origin
    const Vec3d shift = -bb.center();

    this->translate(shift);
    this->origin_translation += shift;
}

void ModelObject::ensure_on_bed(bool allow_negative_z, bool force)
{
    // Orca #15465: an object with Auto-Drop off keeps its Z, unless the caller asks for the drop (D10).
    if (!auto_drop && !force)
        return;

    double z_offset = 0.0;

    if (allow_negative_z) {
        if (parts_count() == 1) {
            const double min_z = this->min_z();
            const double max_z = this->max_z();
            if (min_z >= SINKING_Z_THRESHOLD || max_z < 0.0)
                z_offset = -min_z;
        }
        else {
            const double max_z = this->max_z();
            if (max_z < SINKING_MIN_Z_THRESHOLD)
                z_offset = SINKING_MIN_Z_THRESHOLD - max_z;
        }
    }
    else
        z_offset = -this->min_z();

    if (z_offset != 0.0)
        translate_instances(z_offset * Vec3d::UnitZ());
}

void ModelObject::ensure_on_bed_after_boolean(bool was_sinking)
{
    if (!was_sinking || this->min_z() >= SINKING_Z_THRESHOLD)
        this->ensure_on_bed();
}

void ModelObject::bake_instance_transformation_into_volumes(bool update_assembly)
{
    if (this->instances.empty())
        return;

    // ORCA: Rotation, scale and mirror of the first instance, without its offset.
    const Transform3d instance_matrix         = this->instances.front()->get_transformation().get_matrix_no_offset();
    const Transform3d instance_inverse_matrix = instance_matrix.inverse();

    // ORCA: Apply this transform to the volumes.
    for (ModelVolume *volume : this->volumes) {
        const Transform3d new_matrix = instance_matrix * volume->get_matrix();
        volume->set_transformation(new_matrix);
    }

    // ORCA: Remove it from every instance, so that none of them moves: the volumes are shared by all instances.
    for (ModelInstance *instance : this->instances) {
        // ORCA: Skip instances without an assembly pose: setting one here would mark them as initialized.
        if (update_assembly && instance->is_assemble_initialized()) {
            const Transform3d new_assemble_transform = instance->get_assemble_transformation().get_matrix() * instance_inverse_matrix;
            instance->set_assemble_from_transform(new_assemble_transform);
        }

        const Vec3d offset     = instance->get_offset();
        Transform3d new_matrix = instance->get_transformation().get_matrix_no_offset() * instance_inverse_matrix;
        // ORCA: Usual case, same rotation and scale as the first instance: exact identity instead of rounding noise.
        if (new_matrix.isApprox(Transform3d::Identity()))
            new_matrix.setIdentity();
        new_matrix.translation() = offset;
        instance->set_transformation(Geometry::Transformation(new_matrix));
    }

    // ORCA: The setters above do not invalidate the cached bounding boxes.
    this->invalidate_bounding_box();
    // Auto-Drop: returns at once for an object with the flag off, so it keeps its Z.
    this->ensure_on_bed();
}

void ModelObject::translate_instances(const Vec3d& vector)
{
    for (size_t i = 0; i < instances.size(); ++i) {
        translate_instance(i, vector);
    }
}

void ModelObject::translate_instance(size_t instance_idx, const Vec3d& vector)
{
    assert(instance_idx < instances.size());
    ModelInstance* i = instances[instance_idx];
    i->set_offset(i->get_offset() + vector);
    invalidate_bounding_box();
}

void ModelObject::translate(double x, double y, double z)
{
    for (ModelVolume *v : this->volumes) {
        v->translate(x, y, z);
    }

    if (m_bounding_box_approx_valid)
        m_bounding_box_approx.translate(x, y, z);
    if (m_bounding_box_exact_valid)
        m_bounding_box_exact.translate(x, y, z);
}

void ModelObject::scale(const Vec3d &versor)
{
    for (ModelVolume *v : this->volumes) {
        v->scale(versor);
    }
    this->invalidate_bounding_box();
}

void ModelObject::rotate(double angle, Axis axis)
{
    for (ModelVolume *v : this->volumes) {
        v->rotate(angle, axis);
    }
    center_around_origin();
    this->invalidate_bounding_box();
}

void ModelObject::rotate(double angle, const Vec3d& axis)
{
    for (ModelVolume *v : this->volumes) {
        v->rotate(angle, axis);
    }

    //BBS update assemble transformation when modify volume rotation
    for (int i = 0; i < instances.size(); i++) {
        instances[i]->rotate_assemble(-angle, axis);
    }

    center_around_origin();
    this->invalidate_bounding_box();
}

void ModelObject::mirror(Axis axis)
{
    for (ModelVolume *v : this->volumes) {
        v->mirror(axis);
    }
    this->invalidate_bounding_box();
}

// This method could only be called before the meshes of this ModelVolumes are not shared!
void ModelObject::scale_mesh_after_creation(const float scale)
{
    for (ModelVolume *v : this->volumes) {
        v->scale_geometry_after_creation(scale);
        v->set_offset(Vec3d(scale, scale, scale).cwiseProduct(v->get_offset()));
    }
    this->invalidate_bounding_box();
}

void ModelObject::convert_units(ModelObjectPtrs& new_objects, ConversionType conv_type, std::vector<int> volume_idxs)
{
    BOOST_LOG_TRIVIAL(trace) << "ModelObject::convert_units - start";

    ModelObject* new_object = new_clone(*this);

    float koef = conv_type == ConversionType::CONV_FROM_INCH   ? 25.4f  : conv_type == ConversionType::CONV_TO_INCH  ? 0.0393700787f  :
                 conv_type == ConversionType::CONV_FROM_METER  ? 1000.f : conv_type == ConversionType::CONV_TO_METER ? 0.001f         : 1.f;

    new_object->set_model(nullptr);
    new_object->sla_support_points.clear();
    new_object->sla_drain_holes.clear();
    new_object->sla_points_status = sla::PointsStatus::NoPoints;
    new_object->brim_points.clear();
    new_object->clear_volumes();
    new_object->input_file.clear();

    int vol_idx = 0;
    for (ModelVolume* volume : volumes) {
        if (!volume->mesh().empty()) {
            TriangleMesh mesh(volume->mesh());

            ModelVolume* vol = new_object->add_volume(mesh);
            vol->name = volume->name;
            vol->set_type(volume->type());
            // Don't copy the config's ID.
            vol->config.assign_config(volume->config);
            assert(vol->config.id().valid());
            assert(vol->config.id() != volume->config.id());
            if (const ModelMaterial *material = volume->material())
                vol->set_material(volume->material_id(), *material);
            vol->source.input_file = volume->source.input_file;
            vol->source.object_idx = (int)new_objects.size();
            vol->source.volume_idx = vol_idx;
            vol->source.is_converted_from_inches = volume->source.is_converted_from_inches;
            vol->source.is_converted_from_meters = volume->source.is_converted_from_meters;
            vol->source.is_from_builtin_objects = volume->source.is_from_builtin_objects;

            vol->supported_facets.assign(volume->supported_facets);
            vol->seam_facets.assign(volume->seam_facets);
            vol->mmu_segmentation_facets.assign(volume->mmu_segmentation_facets);
            vol->fuzzy_skin_facets.assign(volume->fuzzy_skin_facets);
            vol->inset_facets.assign(volume->inset_facets);
            vol->open_top_facets.assign(volume->open_top_facets);
            // Airbrush P3 (A4): same triangles, same field; a unit conversion below re-bakes it.
            vol->airbrush_field = volume->airbrush_field;

            // Perform conversion only if the target "imperial" state is different from the current one.
            // This check supports conversion of "mixed" set of volumes, each with different "imperial" state.
            if (//vol->source.is_converted_from_inches != from_imperial &&
                (volume_idxs.empty() ||
                 std::find(volume_idxs.begin(), volume_idxs.end(), vol_idx) != volume_idxs.end())) {
                vol->scale_geometry_after_creation(koef);
                vol->set_offset(Vec3d(koef, koef, koef).cwiseProduct(volume->get_offset()));
                if (conv_type == ConversionType::CONV_FROM_INCH || conv_type == ConversionType::CONV_TO_INCH)
                    vol->source.is_converted_from_inches = conv_type == ConversionType::CONV_FROM_INCH;
                if (conv_type == ConversionType::CONV_FROM_METER || conv_type == ConversionType::CONV_TO_METER)
                    vol->source.is_converted_from_meters = conv_type == ConversionType::CONV_FROM_METER;
                assert(! vol->source.is_converted_from_inches || ! vol->source.is_converted_from_meters);
            }
            else
                vol->set_offset(volume->get_offset());
        }
        vol_idx ++;
    }
    new_object->invalidate_bounding_box();

    new_objects.push_back(new_object);

    BOOST_LOG_TRIVIAL(trace) << "ModelObject::convert_units - end";
}

size_t ModelObject::materials_count() const
{
    std::set<t_model_material_id> material_ids;
    for (const ModelVolume *v : this->volumes)
        material_ids.insert(v->material_id());
    return material_ids.size();
}

size_t ModelObject::facets_count() const
{
    size_t num = 0;
    for (const ModelVolume *v : this->volumes)
        if (v->is_model_part())
            num += v->mesh().facets_count();
    return num;
}

size_t ModelObject::parts_count() const
{
    size_t num = 0;
    for (const ModelVolume* v : this->volumes)
        if (v->is_model_part())
            ++num;
    return num;
}

bool ModelObject::has_connectors() const
{
    assert(is_cut());
    for (const ModelVolume *v : this->volumes)
        if (v->cut_info.is_connector) return true;

    return false;
}

void ModelObject::invalidate_cut()
{
    this->cut_id.invalidate();
    // "Invalidate cut info" means this object is no longer half of a cut, so the
    // recipe goes with it - leaving it would offer "Edit cut" on an object whose
    // other half the model no longer relates to.
    this->cut_recipe.reset();
    for (ModelVolume *volume : this->volumes)
        volume->invalidate_cut_info();
}

void ModelObject::delete_connectors()
{
    for (int id = int(this->volumes.size()) - 1; id >= 0; id--) {
        if (volumes[id]->is_cut_connector())
            this->delete_volume(size_t(id));
    }
}

void ModelObject::clone_for_cut(ModelObject **obj)
{
    (*obj) = ModelObject::new_clone(*this);
    (*obj)->set_model(this->get_model());
    (*obj)->sla_support_points.clear();
    (*obj)->sla_drain_holes.clear();
    (*obj)->sla_points_status = sla::PointsStatus::NoPoints;
    (*obj)->clear_volumes();
    (*obj)->input_file.clear();
}

bool ModelVolume::is_the_only_one_part() const 
{
    if (m_type != ModelVolumeType::MODEL_PART)
        return false;
    if (object == nullptr)
        return false;
    for (const ModelVolume *v : object->volumes) {
        if (v == nullptr)
            continue;
        // is this volume?
        if (v->id() == this->id())
            continue;
        // exist another model part in object?
        if (v->type() == ModelVolumeType::MODEL_PART)
            return false;
    }
    return true;
}

void ModelVolume::reset_extra_facets()
{
    this->supported_facets.reset();
    this->seam_facets.reset();
    this->mmu_segmentation_facets.reset();
    this->fuzzy_skin_facets.reset();
    this->inset_facets.reset();
    this->open_top_facets.reset();
    // Airbrush P3 (A4): the colour field goes with the paint it was baked into. A caller that keeps
    // the paint (restore_painting(), Cut::finalize()) carries the field over again.
    this->airbrush_field.reset();
    // Texture-displacement paint data has no remap-across-topology-change support yet (see
    // build_texture_displacement()'s documented limitation), so it must be dropped here rather
    // than left referring to a mesh that no longer matches it.
    for (int i = 0; i < int(TEXTURE_DISPLACEMENT_MAX_LAYERS); ++i)
        this->texture_displacement_facet(i).reset();
    // Same reasoning for the model's own UV channel: it is indexed by triangle, so against a mesh
    // this no longer matches it would map the texture by another mesh's triangle numbering. A caller
    // that can carry it across - see transfer_uv_channel() - puts it back after this.
    this->reset_texture_uv();
}

// OrcaSlicer #13472 (Keep painting after cut), merge 1c0d0b89cc: save the painting of a model
// part before its mesh is replaced, then remap it onto the new mesh by spatial lookup.
std::optional<TriangleSelector::SavedPainting> ModelVolume::save_painting() const
{
    if (is_any_painted() && is_model_part() && !mesh().empty()) {
        TriangleSelector::SavedPainting sp;
        sp.mesh      = mesh();
        sp.supported = supported_facets.get_data();
        sp.seam      = seam_facets.get_data();
        sp.mmu       = mmu_segmentation_facets.get_data();
        sp.fuzzy     = fuzzy_skin_facets.get_data();
        sp.inset     = inset_facets.get_data();
        sp.open_top     = open_top_facets.get_data();
        sp.airbrush_field = airbrush_field;
        return sp;
    }

    return {};
}

void ModelVolume::restore_painting(const std::optional<TriangleSelector::SavedPainting>& saved, const bool keep_existing_paint)
{
    if (!keep_existing_paint) {
        reset_extra_facets();
    }

    if (!saved) {
        return;
    }

    auto remap_one = [&](const TriangleSelector::TriangleSplittingData& src_data,
                         FacetsAnnotation& target_facets) {
        if (src_data.bitstream.empty())
            return;
        auto result =
            TriangleSelector::remap_painting(saved->mesh.its, src_data, mesh().its, Geometry::translation_transform(mesh().get_init_shift()),
                                             keep_existing_paint ?
                                                 std::optional<std::reference_wrapper<const TriangleSelector::TriangleSplittingData>>{std::ref(target_facets.get_data())} :
                                                 std::optional<std::reference_wrapper<const TriangleSelector::TriangleSplittingData>>{},
                                             saved->inside_out);
        if (!result.bitstream.empty())
            target_facets.set_data(std::move(result));
    };
    remap_one(saved->supported, supported_facets);
    remap_one(saved->seam,      seam_facets);
    // Airbrush P3 (A4): with a colour field, carry only the paint UNDER the airbrush; the specks are
    // baked again from the field on the new mesh (here, or by Cut::finalize() once every saved part
    // has been remapped).
    if (saved->airbrush_field)
        remap_one(Airbrush::airbrush_paint_under(*saved->airbrush_field, saved->mesh.its.indices.size(), saved->mmu), mmu_segmentation_facets);
    else
        remap_one(saved->mmu, mmu_segmentation_facets);
    remap_one(saved->fuzzy,     fuzzy_skin_facets);
    remap_one(saved->inset,     inset_facets);
    remap_one(saved->open_top,     open_top_facets);
    if (saved->airbrush_field && !keep_existing_paint && is_model_part()) {
        const TriangleSelector::TriangleSplittingData base = mmu_segmentation_facets.get_data();
        Airbrush::airbrush_carry_field(*this, *saved->airbrush_field, saved->mesh.its, saved->mmu,
                                       airbrush_saved_to_mesh(*saved), &base);
    }
}

Transform3d ModelVolume::airbrush_saved_to_mesh(const TriangleSelector::SavedPainting &saved) const
{
    // restore_painting() maps this mesh into the saved frame by its init shift.
    return Geometry::translation_transform(-mesh().get_init_shift()) * saved.field_to_saved;
}

static void invalidate_translations(ModelObject* object, const ModelInstance* src_instance)
{
    if (!object->origin_translation.isApprox(Vec3d::Zero()) && src_instance->get_offset().isApprox(Vec3d::Zero())) {
        object->center_around_origin();
        object->translate_instances(-object->origin_translation);
        object->origin_translation = Vec3d::Zero();
    }
    else {
        object->invalidate_bounding_box();
        object->center_around_origin();
    }
}

// The volume of the intersection of two bounding boxes, 0 if they don't overlap.
static double bbox_overlap_volume(const BoundingBoxf3 &a, const BoundingBoxf3 &b)
{
    const Vec3d size = a.max.cwiseMin(b.max) - a.min.cwiseMax(b.min);
    return size.minCoeff() > 0. ? size.prod() : 0.;
}

void ModelObject::split(ModelObjectPtrs* new_objects)
{
    std::vector<TriangleMesh> all_meshes;
    std::vector<Transform3d> all_transfos;
    std::vector<std::pair<int, int>> volume_mesh_counts;
    all_meshes.reserve(this->volumes.size() * 5);
    // Orca #17679: negative parts, modifiers, support blockers and enforcers don't make objects of their own.
    const bool is_multi_volume_object = std::count_if(this->volumes.begin(), this->volumes.end(),
        [](const ModelVolume *volume) { return volume->is_model_part(); }) > 1;
    struct Piece
    {
        ModelObject  *object;
        // The offset of the part, which the instances of the new object took over.
        Vec3d         offset;
        BoundingBoxf3 bbox;
    };
    std::vector<Piece> pieces;

    for (int volume_idx = 0; volume_idx < this->volumes.size(); volume_idx++) {
        ModelVolume* volume = this->volumes[volume_idx];
        if (volume->type() != ModelVolumeType::MODEL_PART)
            continue;

        // splited volume should not be text object. Its emboss shape goes too, or the part reads as an SVG
        // (is_svg(): an emboss shape and no text configuration).
        if (volume->text_configuration.has_value()) {
            volume->text_configuration.reset();
            volume->emboss_shape.reset();
        }

        if (!is_multi_volume_object) {
            //BBS: not multi volume object, then split mesh.
            std::vector<TriangleMesh> volume_meshes = volume->mesh().split();
            // An SVG part cut into pieces: no piece is the shape any more.
            if (volume_meshes.size() > 1)
                volume->emboss_shape.reset();
            int mesh_count = 0;
            for (TriangleMesh& mesh : volume_meshes) {
                if (mesh.facets_count() < 3)
                    continue;

                all_meshes.emplace_back(std::move(mesh));
                all_transfos.emplace_back(volume->get_matrix());
                mesh_count++;
            }
            volume_mesh_counts.push_back({ volume_idx, mesh_count });
        } else {
            //BBS: multi volume object, then only split to volume
            if (volume->mesh().facets_count() >= 3) {
                all_meshes.emplace_back(std::move(volume->mesh()));
                all_transfos.emplace_back(volume->get_matrix());
                volume_mesh_counts.push_back({ volume_idx, 1 });
            }
        }
    }

    FaceDetector face_detector(all_meshes, all_transfos, 1.0);
    face_detector.detect_exterior_face();

    int volume_mesh_begin = 0;
    for (int i = 0; i < volume_mesh_counts.size(); i++) {
        std::pair<int, int> mesh_info = volume_mesh_counts[i];
        ModelVolume* volume = this->volumes[mesh_info.first];

        std::vector<TriangleMesh> meshes;
        for (int mesh_idx = volume_mesh_begin; mesh_idx < volume_mesh_begin + mesh_info.second; mesh_idx++) {
            meshes.emplace_back(std::move(all_meshes[mesh_idx]));
        }
        volume_mesh_begin += mesh_info.second;

        size_t counter = 1;
        // Keep paint v2: each piece of a painted part gets its share, facet by facet (an airbrushed
        // part's colour stays with its field, as before).
        const bool painted = !is_multi_volume_object && PaintTransfer::has_painting(*volume);
        std::unique_ptr<PaintTransfer::SplitPainter> painter;
        if (painted)
            painter = std::make_unique<PaintTransfer::SplitPainter>(*volume, volume->get_matrix(),
                                                                    volume->airbrush_field ? PaintTransfer::ALL_LAYERS & ~unsigned(PaintTransfer::LAYER_COLOUR) :
                                                                                             unsigned(PaintTransfer::ALL_LAYERS));
        for (TriangleMesh& mesh : meshes) {
            // FIXME: crashes if not satisfied
            if (mesh.facets_count() < 3)
                continue;

            const BoundingBoxf3 piece_bbox = mesh.bounding_box().transformed(volume->get_matrix());
            // XXX: this seems to be the only real usage of m_model, maybe refactor this so that it's not needed?
            ModelObject* new_object = m_model->add_object();
            //BBS: refine the config logic
            //use object as basic, and add volume's config
            if (meshes.size() == 1) {
                new_object->name = volume->name;
                // Don't copy the config's ID.
                //new_object->config.assign_config(this->config.size() > 0 ? this->config : volume->config);
            }
            else {
                new_object->name = this->name + (meshes.size() > 1 ? "_" + std::to_string(counter++) : "");
                // Don't copy the config's ID.
                //new_object->config.assign_config(this->config);
            }
            new_object->config.assign_config(this->config);
            new_object->config.apply(volume->config, true);
            // Auto-Drop (D12): the pieces inherit the parent's flag. Plater asks once before keeping a floating
            // piece of a parent that has it on (split_needs_auto_drop_question).
            new_object->auto_drop = this->auto_drop;

            assert(new_object->config.id().valid());
            assert(new_object->config.id() != this->config.id());
            new_object->instances.reserve(this->instances.size());
            for (const ModelInstance* model_instance : this->instances)
                new_object->add_instance(*model_instance);
            // Matched while the piece still has split()'s coordinates (add_volume() centres it).
            const std::vector<int> piece_map = painted ? painter->match(mesh.its) : std::vector<int>{};
            ModelVolume* new_vol = new_object->add_volume(*volume, std::move(mesh));
            if (painted)
                painter->paint(*new_vol, piece_map, new_vol->get_matrix());

            if (is_multi_volume_object) {
                // BBS: volume geometry not changed, so we can keep the color paint facets
                if (new_vol->mmu_segmentation_facets.timestamp() == volume->mmu_segmentation_facets.timestamp())
                    new_vol->mmu_segmentation_facets.reset(); // BBS: let next assign take effect
                new_vol->mmu_segmentation_facets.assign(volume->mmu_segmentation_facets);
                // Keep paint v2: support, seam, fuzzy skin, inset and open tops stay the same way (same mesh); only the
                // colour was kept before.
                for (FacetsAnnotation ModelVolume::*layer : { &ModelVolume::supported_facets, &ModelVolume::seam_facets,
                                                             &ModelVolume::fuzzy_skin_facets, &ModelVolume::inset_facets, &ModelVolume::open_top_facets }) {
                    if ((new_vol->*layer).timestamp() == (volume->*layer).timestamp())
                        (new_vol->*layer).reset();
                    (new_vol->*layer).assign(volume->*layer);
                }
            }

            // BBS: clear volume's config, as we already set them into object
            new_vol->config.reset();

            const Vec3d volume_offset = new_vol->get_offset();
            for (ModelInstance* model_instance : new_object->instances)
            {
                const Vec3d shift = model_instance->get_transformation().get_matrix_no_offset() * volume_offset;
                model_instance->set_offset(model_instance->get_offset() + shift);

                // Absorb the part's local offset before clearing it below.
                const Transform3d &assembly = model_instance->get_assemble_transformation().get_matrix();
                model_instance->set_assemble_from_transform(assembly * Geometry::translation_transform(volume_offset));
                model_instance->set_offset_to_assembly(volume_offset);
            }

            pieces.push_back({ new_object, new_vol->get_offset(), piece_bbox });
            new_vol->set_offset(Vec3d::Zero());
            // reset the source to disable reload from disk
            new_vol->source = ModelVolume::Source();
            new_objects->emplace_back(new_object);
        }
    }

    // Give every other volume to the piece it overlaps most, or to the first piece, where it stands.
    if (! pieces.empty())
        for (const ModelVolume *volume : this->volumes) {
            if (volume->is_model_part() || volume->mesh().empty())
                continue;
            const BoundingBoxf3 bbox   = volume->mesh().bounding_box().transformed(volume->get_matrix());
            const Piece        *target = &pieces.front();
            double              max_overlap = 0.;
            for (const Piece &piece : pieces)
                if (const double overlap = bbox_overlap_volume(bbox, piece.bbox); overlap > max_overlap) {
                    target      = &piece;
                    max_overlap = overlap;
                }
            target->object->add_volume(*volume)->set_transformation(Geometry::translation_transform(-target->offset) * volume->get_matrix());
        }
}


void ModelObject::merge()
{
    if (this->volumes.size() == 1) {
        // We can't merge meshes if there's just one volume
        return;
    }

    TriangleMesh mesh;

    for (ModelVolume* volume : volumes)
        if (!volume->mesh().empty())
            mesh.merge(volume->mesh());

    this->clear_volumes();
    ModelVolume* vol = this->add_volume(mesh);

    if (!vol)
        return;
}

ModelObjectPtrs ModelObject::merge_volumes(std::vector<int>& vol_indeces)
{
    ModelObjectPtrs res;
    if (this->volumes.size() == 1 || vol_indeces.empty()) {
        // We can't merge meshes if there's just one volume
        return res;
    }

    ModelObject* upper = ModelObject::new_clone(*this);
    upper->set_model(nullptr);
    upper->sla_support_points.clear();
    upper->sla_drain_holes.clear();
    upper->sla_points_status = sla::PointsStatus::NoPoints;
    upper->brim_points.clear();
    upper->clear_volumes();
    upper->input_file.clear();

    TriangleMesh mesh;
    // BBS: preserve painting across the merge. its_merge() appends faces in
    // order (only vertex indices are offset), so face f of the merged mesh maps
    // exactly to the captured per-part triangles below. Capture before
    // reset_mesh() empties the source volumes.
    std::vector<std::string> merged_supported, merged_seam, merged_mmu, merged_fuzzy, merged_inset, merged_open_top;
    for (int i : vol_indeces) {
        auto volume = volumes[i];
        if (!volume->mesh().empty()) {
            const size_t nf = volume->mesh().its.indices.size();
            for (size_t f = 0; f < nf; ++f) {
                merged_supported.emplace_back(volume->supported_facets.get_triangle_as_string((int)f));
                merged_seam.emplace_back(volume->seam_facets.get_triangle_as_string((int)f));
                merged_mmu.emplace_back(volume->mmu_segmentation_facets.get_triangle_as_string((int)f));
                merged_fuzzy.emplace_back(volume->fuzzy_skin_facets.get_triangle_as_string((int)f));
                merged_inset.emplace_back(volume->inset_facets.get_triangle_as_string((int)f));
                merged_open_top.emplace_back(volume->open_top_facets.get_triangle_as_string((int)f));
            }
            const auto volume_matrix = volume->get_matrix();
            TriangleMesh mesh_(volume->mesh());
            mesh_.transform(volume_matrix, true);
            volume->reset_mesh();

            mesh.merge(mesh_);
        }
    }

    // Keep the part type: the default add_volume() overload would make the result
    // a normal part, which would turn a merged negative part or modifier into
    // printed geometry.
    const ModelVolumeType merged_type = volumes[vol_indeces.front()]->type();
    const size_t merged_face_count = mesh.its.indices.size();

    ModelVolume* vol = upper->add_volume(std::move(mesh), merged_type);
    // BBS: re-apply the painting captured above onto the merged volume.
    for (size_t f = 0; f < merged_mmu.size() && f < merged_face_count; ++f) {
        if (!merged_supported[f].empty()) vol->supported_facets.set_triangle_from_string((int)f, merged_supported[f]);
        if (!merged_seam[f].empty())      vol->seam_facets.set_triangle_from_string((int)f, merged_seam[f]);
        if (!merged_mmu[f].empty())       vol->mmu_segmentation_facets.set_triangle_from_string((int)f, merged_mmu[f]);
        if (!merged_fuzzy[f].empty())     vol->fuzzy_skin_facets.set_triangle_from_string((int)f, merged_fuzzy[f]);
        if (!merged_inset[f].empty())     vol->inset_facets.set_triangle_from_string((int)f, merged_inset[f]);
        if (!merged_open_top[f].empty())     vol->open_top_facets.set_triangle_from_string((int)f, merged_open_top[f]);
    }
    for (int i = 0; i < volumes.size();i++) {
        if (std::find(vol_indeces.begin(), vol_indeces.end(), i) != vol_indeces.end()) {
            vol->name = "Merged Parts";
            vol->config.assign_config(volumes[i]->config);
        }
        else
            upper->add_volume(*volumes[i]);
    }
    upper->invalidate_bounding_box();
    res.push_back(upper);
    return res;
}

// Support for non-uniform scaling of instances. If an instance is rotated by angles, which are not multiples of ninety degrees,
// then the scaling in world coordinate system is not representable by the Geometry::Transformation structure.
// This situation is solved by baking in the instance transformation into the mesh vertices.
// Rotation and mirroring is being baked in. In case the instance scaling was non-uniform, it is baked in as well.
void ModelObject::bake_xy_rotation_into_meshes(size_t instance_idx)
{
    assert(instance_idx < this->instances.size());

	const Geometry::Transformation reference_trafo = this->instances[instance_idx]->get_transformation();
    if (Geometry::is_rotation_ninety_degrees(reference_trafo.get_rotation()))
        // nothing to do, scaling in the world coordinate space is possible in the representation of Geometry::Transformation.
        return;

    bool   left_handed        = reference_trafo.is_left_handed();
    bool   has_mirrorring     = ! reference_trafo.get_mirror().isApprox(Vec3d(1., 1., 1.));
    bool   uniform_scaling    = std::abs(reference_trafo.get_scaling_factor().x() - reference_trafo.get_scaling_factor().y()) < EPSILON &&
                                std::abs(reference_trafo.get_scaling_factor().x() - reference_trafo.get_scaling_factor().z()) < EPSILON;
    double new_scaling_factor = uniform_scaling ? reference_trafo.get_scaling_factor().x() : 1.;

    // Adjust the instances.
    for (size_t i = 0; i < this->instances.size(); ++ i) {
        ModelInstance &model_instance = *this->instances[i];
        model_instance.set_rotation(Vec3d(0., 0., Geometry::rotation_diff_z(reference_trafo.get_rotation(), model_instance.get_rotation())));
        model_instance.set_scaling_factor(Vec3d(new_scaling_factor, new_scaling_factor, new_scaling_factor));
        model_instance.set_mirror(Vec3d(1., 1., 1.));
    }

    // Adjust the meshes.
    // Transformation to be applied to the meshes.
    Geometry::Transformation reference_trafo_mod = reference_trafo;
    reference_trafo_mod.reset_offset();
    if (uniform_scaling)
        reference_trafo_mod.reset_scaling_factor();
    if (!has_mirrorring)
        reference_trafo_mod.reset_mirror();
    Eigen::Matrix3d mesh_trafo_3x3 = reference_trafo_mod.get_matrix().matrix().block<3, 3>(0, 0);
    Transform3d     volume_offset_correction = this->instances[instance_idx]->get_transformation().get_matrix().inverse() * reference_trafo.get_matrix();
    for (ModelVolume *model_volume : this->volumes) {
        const Geometry::Transformation volume_trafo = model_volume->get_transformation();
        bool   volume_left_handed        = volume_trafo.is_left_handed();
        bool   volume_has_mirrorring     = ! volume_trafo.get_mirror().isApprox(Vec3d(1., 1., 1.));
        bool   volume_uniform_scaling    = std::abs(volume_trafo.get_scaling_factor().x() - volume_trafo.get_scaling_factor().y()) < EPSILON &&
                                           std::abs(volume_trafo.get_scaling_factor().x() - volume_trafo.get_scaling_factor().z()) < EPSILON;
        double volume_new_scaling_factor = volume_uniform_scaling ? volume_trafo.get_scaling_factor().x() : 1.;
        // Transform the mesh.
        Geometry::Transformation volume_trafo_mod = volume_trafo;
        volume_trafo_mod.reset_offset();
        if (volume_uniform_scaling)
            volume_trafo_mod.reset_scaling_factor();
        if (!volume_has_mirrorring)
            volume_trafo_mod.reset_mirror();
        Eigen::Matrix3d volume_trafo_3x3 = volume_trafo_mod.get_matrix().matrix().block<3, 3>(0, 0);
        // Following method creates a new shared_ptr<TriangleMesh>
        model_volume->transform_this_mesh(mesh_trafo_3x3 * volume_trafo_3x3, left_handed != volume_left_handed);
        // Reset the rotation, scaling and mirroring.
        model_volume->set_rotation(Vec3d(0., 0., 0.));
        model_volume->set_scaling_factor(Vec3d(volume_new_scaling_factor, volume_new_scaling_factor, volume_new_scaling_factor));
        model_volume->set_mirror(Vec3d(1., 1., 1.));
        // Move the reference point of the volume to compensate for the change of the instance trafo.
        model_volume->set_offset(volume_offset_correction * volume_trafo.get_offset());
        // reset the source to disable reload from disk
        model_volume->source = ModelVolume::Source();
    }

    this->invalidate_bounding_box();
}

namespace {

// Takes the rotation and / or the scale out of `trafo` and returns the matrix A that was taken, so that
//     old linear part == new linear part * A
// A goes to whatever the transformation is applied to. A mirror stays in `trafo`, so A never flips the handedness.
// Returns false (and leaves `trafo` alone) for a degenerate transformation.
bool take_applied_part(Geometry::Transformation &trafo, bool rotation, bool scale, Matrix3d &applied)
{
    applied = Matrix3d::Identity();
    if (!rotation && !scale)
        return true;

    const Matrix3d linear = trafo.get_matrix().linear();
    if (std::abs(linear.determinant()) < 1e-12)
        return false;

    Geometry::Transformation kept = trafo;
    if (rotation && scale) {
        Transform3d m = Transform3d::Identity();
        if (linear.determinant() < 0.)
            m.linear()(0, 0) = -1.;
        m.translation() = trafo.get_offset();
        kept.set_matrix(m);
    } else if (rotation)
        kept.reset_rotation();
    else
        kept.reset_scaling_factor();

    const Matrix3d kept_linear = kept.get_matrix().linear();
    if (std::abs(kept_linear.determinant()) < 1e-12)
        return false;
    applied = kept_linear.inverse() * linear;
    trafo   = kept;
    return true;
}

} // namespace

bool ModelObject::can_apply_volume_transformation(const ModelVolume &volume)
{
    // A text or an SVG is generated again from its recipe, a connector from the cut, and the texture projection is
    // given in the coordinates of the mesh.
    return !volume.is_text() && !volume.emboss_shape.has_value() && !volume.is_cut_connector() &&
           volume.texture_displacement_layers.empty() && !volume.mesh().empty();
}

bool ModelObject::apply_instance_transformation(size_t instance_idx, bool rotation, bool scale)
{
    if (instance_idx >= this->instances.size() || !this->cut_connectors.empty())
        return false;

    Geometry::Transformation kept = this->instances[instance_idx]->get_transformation();
    Matrix3d                 applied;
    if (!take_applied_part(kept, rotation, scale, applied) || applied.isApprox(Matrix3d::Identity(), 1e-9))
        return false;
    const Matrix3d applied_inv = applied.inverse();

    // The volumes that bake the change into the mesh need an invertible transformation of their own.
    for (const ModelVolume *volume : this->volumes)
        if (can_apply_volume_transformation(*volume) && std::abs(volume->get_matrix().linear().determinant()) < 1e-12)
            return false;

    // The instances: the reference one loses what is applied, the others are compensated.
    auto compensated = [&applied_inv](const Geometry::Transformation &trafo) {
        Transform3d m = trafo.get_matrix();
        m.linear()    = m.linear() * applied_inv;
        return m;
    };
    for (size_t i = 0; i < this->instances.size(); ++i) {
        ModelInstance &instance = *this->instances[i];
        if (i == instance_idx)
            instance.set_transformation(kept);
        else
            instance.set_transformation(Geometry::Transformation(compensated(instance.get_transformation())));
        if (instance.is_assemble_initialized())
            instance.set_assemble_from_transform(compensated(instance.get_assemble_transformation()));
    }

    // The volumes: the object's coordinates changed by `applied`.
    for (ModelVolume *volume : this->volumes) {
        const Transform3d volume_matrix = volume->get_matrix();
        const Matrix3d    volume_linear = volume_matrix.linear();
        Transform3d       new_matrix    = volume_matrix;
        new_matrix.translation()        = applied * volume_matrix.translation();
        if (can_apply_volume_transformation(*volume)) {
            // The volume keeps its own rotation and scale, the mesh takes the change as seen from inside the volume.
            const Matrix3d mesh_trafo = volume_linear.inverse() * applied * volume_linear;
            if (!mesh_trafo.isApprox(Matrix3d::Identity(), 1e-9)) {
                volume->transform_this_mesh(mesh_trafo, false);
                // The mesh is no longer the one in the file.
                volume->source = ModelVolume::Source();
            }
        } else
            new_matrix.linear() = applied * volume_linear;
        volume->set_transformation(Geometry::Transformation(new_matrix));
    }

    // Points kept in the object's coordinates.
    const Matrix3f applied_f = applied.cast<float>();
    for (BrimPoint &point : this->brim_points)
        point.pos = applied_f * point.pos;

    this->invalidate_bounding_box();
    return true;
}

bool ModelObject::apply_volume_transformation(size_t volume_idx, bool position, bool rotation, bool scale)
{
    if (volume_idx >= this->volumes.size())
        return false;
    ModelVolume &volume = *this->volumes[volume_idx];
    if (!can_apply_volume_transformation(volume))
        return false;

    Geometry::Transformation kept = volume.get_transformation();
    Matrix3d                 applied;
    if (!take_applied_part(kept, rotation, scale, applied))
        return false;

    Transform3d mesh_trafo = Transform3d::Identity();
    mesh_trafo.linear()    = applied;
    if (position) {
        const Matrix3d kept_linear = kept.get_matrix().linear();
        if (std::abs(kept_linear.determinant()) < 1e-12)
            return false;
        // offset + K * A * p == K * (A * p + K^-1 * offset)
        mesh_trafo.translation() = kept_linear.inverse() * kept.get_offset();
        kept.set_offset(Vec3d::Zero());
    }
    if (mesh_trafo.isApprox(Transform3d::Identity(), 1e-9))
        return false;

    volume.transform_this_mesh(mesh_trafo, false);
    volume.set_transformation(kept);
    volume.source = ModelVolume::Source();
    this->invalidate_bounding_box();
    return true;
}

double ModelObject::get_instance_min_z(size_t instance_idx) const
{
    double min_z = DBL_MAX;

    const ModelInstance* inst = instances[instance_idx];
    const Transform3d mi = inst->get_matrix_no_offset();

    for (const ModelVolume* v : volumes) {
        if (!v->is_model_part())
            continue;

        const Transform3d mv = mi * v->get_matrix();
        const TriangleMesh& hull = v->get_convex_hull();
        //BBS: in some case the convex hull is empty due to the qhull algo
        //use the original mesh instead
        //TODO: when the vertex's x/y/z are all the same, the run_qhull can not get correct result
        //we need to find another algo then
        if (hull.its.indices.size() == 0) {
            const TriangleMesh& mesh = v->mesh();
            for (const stl_triangle_vertex_indices& facet : mesh.its.indices)
                for (int i = 0; i < 3; ++i)
                    min_z = std::min(min_z, (mv * mesh.its.vertices[facet[i]].cast<double>()).z());
        }
        else {
            for (const stl_triangle_vertex_indices& facet : hull.its.indices)
                for (int i = 0; i < 3; ++i)
                    min_z = std::min(min_z, (mv * hull.its.vertices[facet[i]].cast<double>()).z());
        }
    }

    //BBS: add some logic to avoid wrong compute for min_z
    if (min_z == DBL_MAX)
        min_z = 0;
    return min_z + inst->get_offset(Z);
}

double ModelObject::get_instance_max_z(size_t instance_idx) const
{
    double max_z = -DBL_MAX;

    const ModelInstance* inst = instances[instance_idx];
    const Transform3d mi = inst->get_matrix_no_offset();

    for (const ModelVolume* v : volumes) {
        if (!v->is_model_part())
            continue;

        const Transform3d mv = mi * v->get_matrix();
        const TriangleMesh& hull = v->get_convex_hull();
        for (const stl_triangle_vertex_indices& facet : hull.its.indices)
            for (int i = 0; i < 3; ++i)
                max_z = std::max(max_z, (mv * hull.its.vertices[facet[i]].cast<double>()).z());
    }

    return max_z + inst->get_offset(Z);
}

unsigned int ModelObject::update_instances_print_volume_state(const BuildVolume &build_volume)
{
    unsigned int num_printable = 0;
    //BBS: add logs for build_volume
    //const BoundingBoxf3& print_volume = build_volume.bounding_volume();
    //BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(", print_volume {%1%, %2%, %3%} to {%4%, %5%, %6%}")\
    //    %print_volume.min.x() %print_volume.min.y() %print_volume.min.z()%print_volume.max.x() %print_volume.max.y() %print_volume.max.z();
    for (ModelInstance* model_instance : this->instances) {
        if (model_instance->update_print_volume_state(build_volume) == ModelInstancePVS_Inside) {
            //BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(", object %1%'s instance inside print volum")%this->name;
            ++num_printable;
        }
    }
    //BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(", found %1% printable instances")%num_printable;
    return num_printable;
}

void ModelObject::print_info() const
{
    using namespace std;
    cout << fixed;
    boost::nowide::cout << "[" << boost::filesystem::path(this->input_file).filename().string() << "]" << endl;

    TriangleMesh mesh = this->raw_mesh();
    BoundingBoxf3 bb = mesh.bounding_box();
    Vec3d size = bb.size();
    cout << "size_x = " << size(0) << endl;
    cout << "size_y = " << size(1) << endl;
    cout << "size_z = " << size(2) << endl;
    cout << "min_x = " << bb.min(0) << endl;
    cout << "min_y = " << bb.min(1) << endl;
    cout << "min_z = " << bb.min(2) << endl;
    cout << "max_x = " << bb.max(0) << endl;
    cout << "max_y = " << bb.max(1) << endl;
    cout << "max_z = " << bb.max(2) << endl;
    cout << "number_of_facets = " << mesh.facets_count() << endl;

    cout << "manifold = "   << (mesh.stats().manifold() ? "yes" : "no") << endl;
    if (! mesh.stats().manifold())
        cout << "open_edges = " << mesh.stats().open_edges << endl;

    if (mesh.stats().repaired()) {
        const RepairedMeshErrors& stats = mesh.stats().repaired_errors;
        if (stats.degenerate_facets > 0)
            cout << "degenerate_facets = "  << stats.degenerate_facets << endl;
        if (stats.edges_fixed > 0)
            cout << "edges_fixed = "        << stats.edges_fixed       << endl;
        if (stats.facets_removed > 0)
            cout << "facets_removed = "     << stats.facets_removed    << endl;
        if (stats.facets_reversed > 0)
            cout << "facets_reversed = "    << stats.facets_reversed   << endl;
        if (stats.backwards_edges > 0)
            cout << "backwards_edges = "    << stats.backwards_edges   << endl;
    }
    cout << "number_of_parts =  " << mesh.stats().number_of_parts << endl;
    cout << "volume = "           << mesh.volume()                << endl;
}

std::string ModelObject::get_export_filename() const
{
    std::string ret = input_file;

    if (!name.empty())
    {
        if (ret.empty())
            // input_file was empty, just use name
            ret = name;
        else
        {
            // Replace file name in input_file with name, but keep the path and file extension.
            ret = (boost::filesystem::path(name).parent_path().empty()) ?
                (boost::filesystem::path(ret).parent_path() / name).make_preferred().string() : name;
        }
    }

    return ret;
}

TriangleMeshStats ModelObject::get_object_stl_stats() const
{
    TriangleMeshStats full_stats;
    full_stats.volume = 0.f;

    // fill full_stats from all objet's meshes
    for (ModelVolume* volume : this->volumes)
    {
        const TriangleMeshStats& stats = volume->mesh().stats();

        // initialize full_stats (for repaired errors)
        full_stats.open_edges           += stats.open_edges;
        full_stats.repaired_errors.merge(stats.repaired_errors);

        // another used satistics value
        if (volume->is_model_part()) {
            Transform3d trans = instances.empty() ? volume->get_matrix() : (volume->get_matrix() * instances[0]->get_matrix());
            full_stats.volume           += stats.volume * std::fabs(trans.matrix().block(0, 0, 3, 3).determinant());
            full_stats.number_of_parts  += stats.number_of_parts;
        }
    }

    return full_stats;
}

int ModelObject::get_repaired_errors_count(const int vol_idx /*= -1*/) const
{
    if (vol_idx >= 0)
        return this->volumes[vol_idx]->get_repaired_errors_count();

    const RepairedMeshErrors& stats = get_object_stl_stats().repaired_errors;

    return  stats.degenerate_facets + stats.edges_fixed     + stats.facets_removed +
            stats.facets_reversed + stats.backwards_edges;
}

bool ModelObject::has_solid_mesh() const
{
    for (const ModelVolume* volume : volumes)
        if (volume->is_model_part())
            return true;
    return false;
}

void ModelVolume::set_material_id(t_model_material_id material_id)
{
    m_material_id = material_id;
    // ensure m_material_id references an existing material
    if (! material_id.empty())
        this->object->get_model()->add_material(material_id);
}

ModelMaterial* ModelVolume::material() const
{
    return this->object->get_model()->get_material(m_material_id);
}

void ModelVolume::set_material(t_model_material_id material_id, const ModelMaterial &material)
{
    m_material_id = material_id;
    if (! material_id.empty())
        this->object->get_model()->add_material(material_id, material);
}

// Extract the current extruder ID based on this ModelVolume's config and the parent ModelObject's config.
int ModelVolume::extruder_id() const
{
    int extruder_id = -1;
    //if (this->is_model_part())
    {
        const ConfigOption *opt = this->config.option("extruder");
        if ((opt == nullptr) || (opt->getInt() == 0))
            opt = this->object->config.option("extruder");
        extruder_id = (opt == nullptr) ? 0 : opt->getInt();
    }
    return extruder_id;
}

// Guards the lazily filled caches of the ModelVolumes (is_splittable(), get_extruders()). The PrintObjects made from one
// ModelObject, one per distinct instance transformation, share its ModelVolumes and run their slicing steps at the same
// time, so they may ask the same volume at once.
static std::mutex model_volume_cache_mutex;

bool ModelVolume::is_splittable() const
{
    // The call its_is_splittable() is expensive, so cache the value to calculate it only once. The PrintObjects made from
    // one ModelObject ask at the same time while they prepare their infill, so the cache is read and written under a
    // lock; the call itself runs outside it, and only callers that find the cache empty at the same time make it twice.
    {
        std::scoped_lock<std::mutex> lock(model_volume_cache_mutex);
        if (m_is_splittable != -1)
            return m_is_splittable == 1;
    }
    const int splittable = its_is_splittable(this->mesh().its) ? 1 : 0;
    std::scoped_lock<std::mutex> lock(model_volume_cache_mutex);
    m_is_splittable = splittable;
    return splittable == 1;
}

// BBS
std::vector<int> ModelVolume::get_extruders() const
{
    if (m_type == ModelVolumeType::INVALID
        || m_type == ModelVolumeType::NEGATIVE_VOLUME
        || m_type == ModelVolumeType::SUPPORT_BLOCKER
        || m_type == ModelVolumeType::SUPPORT_ENFORCER
        || this->is_precise_seam()) // Precise Seam is non-printing helper geometry
        return std::vector<int>();

    // The painted filaments are cached by the timestamp of the paint. Several PrintObjects of one ModelObject ask while they
    // slice at the same time, so the cache is read and written under a lock, as in is_splittable(); the facets are
    // collected outside it.
    std::vector<int> volume_extruders;
    const Timestamp  paint_ts = mmu_segmentation_facets.timestamp();
    bool             cached   = false;
    {
        std::scoped_lock<std::mutex> lock(model_volume_cache_mutex);
        if (paint_ts == mmuseg_ts) {
            volume_extruders = mmuseg_extruders;
            cached           = true;
        }
    }
    if (! cached) {
        std::vector<indexed_triangle_set> its_per_type;
        mmu_segmentation_facets.get_facets(*this, its_per_type);
        for (int idx = 1; idx < its_per_type.size(); idx++) {
            indexed_triangle_set& its = its_per_type[idx];
            if (its.indices.empty())
                continue;

            volume_extruders.push_back(idx);
        }
        std::scoped_lock<std::mutex> lock(model_volume_cache_mutex);
        mmuseg_extruders = volume_extruders;
        mmuseg_ts        = paint_ts;
    }

    int volume_extruder_id = this->extruder_id();
    if (volume_extruder_id > 0)
        volume_extruders.push_back(volume_extruder_id);
    else if (volume_extruder_id == 0)
        volume_extruders.push_back(volume_extruder_id + 1);

    return volume_extruders;
}

void ModelVolume::update_extruder_count(size_t extruder_count)
{
    std::vector<int> used_extruders = get_extruders();
    for (int extruder_id : used_extruders) {
        if (extruder_id > extruder_count) {
            std::string used_extruders_str;
            for (size_t i = 0; i < used_extruders.size(); ++i) {
                if (i > 0)
                    used_extruders_str += ",";
                used_extruders_str += std::to_string(used_extruders[i]);
            }
            BOOST_LOG_TRIVIAL(warning) << "ModelVolume::update_extruder_count clipping painted extruders to limit"
                                       << " volume_name=" << this->name
                                       << " volume_id=" << this->id().id
                                       << " requested_limit=" << extruder_count
                                       << " used_extruders=[" << used_extruders_str << "]";
            mmu_segmentation_facets.set_enforcer_block_type_limit(*this, (EnforcerBlockerType)extruder_count);
            break;
        }
    }
    // Orca #14103 (from BambuStudio STUDIO-15763): drop a per-part filament assignment that no longer
    // exists after the filament count shrank (a switch to a printer with fewer filaments), so the part
    // follows its object again and nothing downstream indexes per-filament vectors past their end.
    // The caller (Plater::on_filaments_change) passes the total including mixed filaments, so a part
    // on a mixed filament that still exists keeps it.
    if (const ConfigOption *opt = this->config.option("extruder"); opt != nullptr && opt->getInt() > int(extruder_count))
        this->config.erase("extruder");
}

void ModelVolume::update_extruder_count_when_delete_filament(size_t extruder_count, size_t filament_id, int replace_filament_id)
{
    std::vector<int> used_extruders = get_extruders();
    for (int extruder_id : used_extruders) {
        if (extruder_id >= filament_id) {
            // Calculate max_ebt to accommodate both physical and mixed filament IDs
            // If replace_filament_id is a mixed filament virtual ID, it may be larger than extruder_count
            size_t max_ebt_value = extruder_count;
            if (replace_filament_id > 0 && (size_t)replace_filament_id > extruder_count) {
                max_ebt_value = replace_filament_id;
            }
            
            mmu_segmentation_facets.set_enforcer_block_type_limit(*this, (EnforcerBlockerType) (max_ebt_value),
                                                                  (EnforcerBlockerType) (filament_id),
                                                                  (EnforcerBlockerType) (replace_filament_id));
            break;
        }
    }
}

void ModelVolume::remap_extruder_ids(size_t extruder_count, const EnforcerBlockerStateMap &state_map)
{
    std::vector<int> used_extruders = get_extruders();
    for (int extruder_id : used_extruders) {
        if (extruder_id <= 0)
            continue;
        if (extruder_id >= int(state_map.size()) || extruder_id > int(extruder_count) ||
            state_map[size_t(extruder_id)] != EnforcerBlockerType(extruder_id)) {
            mmu_segmentation_facets.remap_enforcer_block_types(*this, EnforcerBlockerType(extruder_count), state_map);
            break;
        }
    }
}

void ModelVolume::center_geometry_after_creation(bool update_source_offset)
{
    Vec3d shift = this->mesh().bounding_box().center();
    if (!shift.isApprox(Vec3d::Zero()))
    {
        if (m_mesh) {
            const_cast<TriangleMesh*>(m_mesh.get())->translate(-(float)shift(0), -(float)shift(1), -(float)shift(2));
            const_cast<TriangleMesh*>(m_mesh.get())->set_init_shift(shift);
        }
        if (m_convex_hull)
			const_cast<TriangleMesh*>(m_convex_hull.get())->translate(-(float)shift(0), -(float)shift(1), -(float)shift(2));
        translate(shift);
    }

    if (update_source_offset)
        source.mesh_offset = shift;
}

void ModelVolume::calculate_convex_hull()
{
    m_convex_hull = std::make_shared<TriangleMesh>(this->mesh().convex_hull_3d());
    assert(m_convex_hull.get());
}

//BBS: convex_hull_2d using convex_hull_3d
void  ModelVolume::calculate_convex_hull_2d(const Geometry::Transformation &transformation) const
{
    const indexed_triangle_set &its = m_convex_hull->its;
	if (its.vertices.empty())
        return;

    Points pts;
    Transform3d new_matrix = transformation.get_matrix_no_offset();

    pts.reserve(its.vertices.size());
    // Using the shared vertices should be a bit quicker than using the STL faces.
    for (size_t i = 0; i < its.vertices.size(); ++ i) {
        Vec3d p = new_matrix * its.vertices[i].cast<double>();
        pts.emplace_back(coord_t(scale_(p.x())), coord_t(scale_(p.y())));
    }
    //TODO, do we need to remove the duplicate points before convex_hull?
    m_cached_2d_polygon = Slic3r::Geometry::convex_hull(pts);

    m_convex_hull_2d = m_cached_2d_polygon;
    m_convex_hull_2d.translate(scale_(transformation.get_offset(X)), scale_(transformation.get_offset(Y)));
    //int size = m_cached_2d_polygon.size();
    //BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": size %1%, offset {%2%, %3%}")% size% transformation.get_offset(X)% transformation.get_offset(Y);
    //for (int i = 0; i < size; i++)
    //    BOOST_LOG_TRIVIAL(info) << boost::format(": point %1%, position {%2%, %3%}")% i% m_cached_2d_polygon[i].x()% m_cached_2d_polygon[i].y();
	//m_convex_hull_2d.rotate(transformation.get_rotation(Z));
    //m_convex_hull_2d.scale(transformation.get_scaling_factor(X), transformation.get_scaling_factor(Y));
}

const Polygon& ModelVolume::get_convex_hull_2d(const Transform3d &trafo_instance) const
{
    Transform3d  new_matrix;

    new_matrix = trafo_instance * m_transformation.get_matrix();

    auto need_recompute = [](Geometry::Transformation& old_transform, Geometry::Transformation& new_transform)->bool {
            //double old_rot_x = old_transform.get_rotation(X);
            //double old_rot_y = old_transform.get_rotation(Y);
            //double new_rot_x = new_transform.get_rotation(X);
            //double new_rot_y = new_transform.get_rotation(Y);
            const Vec3d &old_rotation = old_transform.get_rotation();
            const Vec3d &new_rotation = new_transform.get_rotation();
            const Vec3d &old_mirror = old_transform.get_mirror();
            const Vec3d &new_mirror = new_transform.get_mirror();
            const Vec3d &old_scaling = old_transform.get_scaling_factor();
            const Vec3d &new_scaling = new_transform.get_scaling_factor();

            if ((old_scaling != new_scaling) || (old_rotation != new_rotation) || (old_mirror != new_mirror))
                return true;
            else
                return false;
        };

    if ((new_matrix.matrix() != m_cached_trans_matrix.matrix()) || !m_convex_hull_2d.is_valid())
    {
        Geometry::Transformation new_trans(new_matrix), old_trans(m_cached_trans_matrix);

        if (need_recompute(old_trans, new_trans) || !m_convex_hull_2d.is_valid())
        {
            //need to update
            calculate_convex_hull_2d(new_trans);
        }
        else
        {
            m_convex_hull_2d = m_cached_2d_polygon;
            m_convex_hull_2d.translate(scale_(new_trans.get_offset(X)), scale_(new_trans.get_offset(Y)));
            //m_convex_hull_2d.rotate(new_trans.get_rotation(Z));
            //m_convex_hull_2d.scale(new_trans.get_scaling_factor(X), new_trans.get_scaling_factor(Y));
            //int size = m_cached_2d_polygon.size();
            //BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": use previous cached, size %1%, offset {%2%, %3%}")% size% new_trans.get_offset(X)% new_trans.get_offset(Y);
            //for (int i = 0; i < size; i++)
            //    BOOST_LOG_TRIVIAL(info) << boost::format(": point %1%, position {%2%, %3%}")% i% m_cached_2d_polygon[i].x()% m_cached_2d_polygon[i].y();
        }
        m_cached_trans_matrix = new_matrix;
    }

    return m_convex_hull_2d;
}

int ModelVolume::get_repaired_errors_count() const
{
    const RepairedMeshErrors &stats = this->mesh().stats().repaired_errors;

    return  stats.degenerate_facets + stats.edges_fixed     + stats.facets_removed +
            stats.facets_reversed + stats.backwards_edges;
}

const TriangleMesh& ModelVolume::get_convex_hull() const
{
    return *m_convex_hull.get();
}

//BBS: refine the model part names
ModelVolumeType ModelVolume::type_from_string(const std::string &s)
{
    // New type (supporting the support enforcers & blockers)
    if (s == "normal_part")
		return ModelVolumeType::MODEL_PART;
    if (s == "negative_part")
        return ModelVolumeType::NEGATIVE_VOLUME;
    if (s == "modifier_part")
		return ModelVolumeType::PARAMETER_MODIFIER;
    if (s == "support_enforcer")
		return ModelVolumeType::SUPPORT_ENFORCER;
    if (s == "support_blocker")
		return ModelVolumeType::SUPPORT_BLOCKER;
    // Precise Seam types
    if (s == "precise_seam_center")
		return ModelVolumeType::PRECISE_SEAM_CENTER;
    if (s == "precise_seam_left")
		return ModelVolumeType::PRECISE_SEAM_LEFT;
    if (s == "precise_seam_right")
		return ModelVolumeType::PRECISE_SEAM_RIGHT;
    if (s == "precise_seam_enforced")
		return ModelVolumeType::PRECISE_SEAM_ENFORCED;
    if (s == "precise_seam_blocked")
		return ModelVolumeType::PRECISE_SEAM_BLOCKED;
    if (s == "precise_seam_neutral")
		return ModelVolumeType::PRECISE_SEAM_NEUTRAL;
    //assert(s == "0");
    // Default value if invalud type string received.
	return ModelVolumeType::MODEL_PART;
}

//BBS: refine the model part names
std::string ModelVolume::type_to_string(const ModelVolumeType t)
{
    switch (t) {
	case ModelVolumeType::MODEL_PART:         return "normal_part";
    case ModelVolumeType::NEGATIVE_VOLUME:    return "negative_part";
	case ModelVolumeType::PARAMETER_MODIFIER: return "modifier_part";
	case ModelVolumeType::SUPPORT_ENFORCER:   return "support_enforcer";
	case ModelVolumeType::SUPPORT_BLOCKER:    return "support_blocker";
	case ModelVolumeType::PRECISE_SEAM_CENTER:   return "precise_seam_center";
	case ModelVolumeType::PRECISE_SEAM_LEFT:     return "precise_seam_left";
	case ModelVolumeType::PRECISE_SEAM_RIGHT:    return "precise_seam_right";
	case ModelVolumeType::PRECISE_SEAM_ENFORCED: return "precise_seam_enforced";
	case ModelVolumeType::PRECISE_SEAM_BLOCKED:  return "precise_seam_blocked";
	case ModelVolumeType::PRECISE_SEAM_NEUTRAL:  return "precise_seam_neutral";
    default:
        assert(false);
        return "normal_part";
    }
}

// Split this volume, append the result to the object owning this volume.
// Return the number of volumes created from this one.
// This is useful to assign different materials to different volumes of an object.
size_t ModelVolume::split(unsigned int max_extruders)
{
    std::vector<TriangleMesh> meshes = this->mesh().split();
    if (meshes.size() <= 1)
        return 1;

    // splited volume should not be text object, nor an SVG one: no piece is the shape any more. With only the text
    // configuration gone, a text part's emboss shape stayed on every piece, and the pieces read as SVG parts.
    if (text_configuration.has_value())
        text_configuration.reset();
    if (emboss_shape.has_value())
        emboss_shape.reset();

    size_t idx = 0;
    size_t ivolume = std::find(this->object->volumes.begin(), this->object->volumes.end(), this) - this->object->volumes.begin();
    const std::string name = this->name;

    unsigned int extruder_counter = 0;
    const Vec3d offset = this->get_offset();

    // ImageMap phase 5c: each piece is re-centred below, so an image fill on this volume would be
    // re-stretched over each piece's own box. Carry the picture's box and frame instead.
    ImageFillParams      image_params;
    const bool           has_image = image_fill_params_of(*this, image_params);
    indexed_triangle_set image_old_its;
    if (has_image)
        image_old_its = this->mesh().its;

    // Keep paint v2: each piece of a painted part gets its share, facet by facet (an airbrushed part's
    // colour stays with its field, as before). The painting is read from a copy of the part as it is
    // now: the first piece below takes this volume's place and drops its painting.
    std::unique_ptr<ModelVolume>                 painted_original;
    std::unique_ptr<PaintTransfer::SplitPainter> painter;
    std::vector<std::vector<int>>                piece_maps;
    if (PaintTransfer::has_painting(*this)) {
        painted_original.reset(new ModelVolume(this->object, *this));
        painter = std::make_unique<PaintTransfer::SplitPainter>(*painted_original, this->get_matrix(),
                                                                this->airbrush_field ? PaintTransfer::ALL_LAYERS & ~unsigned(PaintTransfer::LAYER_COLOUR) :
                                                                                       unsigned(PaintTransfer::ALL_LAYERS));
        piece_maps.reserve(meshes.size());
        for (const TriangleMesh &piece : meshes)
            piece_maps.emplace_back(painter->match(piece.its));
    }

    for (size_t mesh_idx = 0; mesh_idx < meshes.size(); ++mesh_idx) {
        TriangleMesh &mesh = meshes[mesh_idx];
        if (mesh.empty())
            // Repair may have removed unconnected triangles, thus emptying the mesh.
            continue;
        // What center_geometry_after_creation() below will move this piece's mesh by.
        const Vec3d piece_shift = mesh.bounding_box().center();

        if (idx == 0) {
            this->set_mesh(std::move(mesh));
            this->calculate_convex_hull();
            this->invalidate_convex_hull_2d();
            // Assign a new unique ID, so that a new GLVolume will be generated.
            this->set_new_unique_id();
            // reset the source to disable reload from disk
            this->source = ModelVolume::Source();

            // BBS: reset facet annotations
            this->mmu_segmentation_facets.reset();
            this->exterior_facets.reset();
            this->supported_facets.reset();
            this->seam_facets.reset();
            this->fuzzy_skin_facets.reset();
            this->inset_facets.reset();
            this->open_top_facets.reset();
        }
        else
            this->object->volumes.insert(this->object->volumes.begin() + (++ivolume), new ModelVolume(object, *this, std::move(mesh)));

        ModelVolume *piece = this->object->volumes[ivolume];
        piece->set_offset(Vec3d::Zero());
        piece->center_geometry_after_creation();
        // center_geometry_after_creation() moved the piece's mesh by -shift in the part's own frame and the part by
        // +shift in the object's, which only puts it back where it was with no rotation, scale or mirror of the
        // part's own. Move it by the shift as the part's own transformation turns and sizes it.
        piece->set_offset(offset + piece->get_matrix_no_offset() * piece->get_offset());
        if (painter)
            painter->paint(*piece, piece_maps[mesh_idx], piece->get_matrix());
        this->object->volumes[ivolume]->name = name + "_" + std::to_string(idx + 1);
        //BBS: always set the extruder id the same as original
        this->object->volumes[ivolume]->config.set("extruder", this->extruder_id());
        //this->object->volumes[ivolume]->config.set("extruder", auto_extruder_id(max_extruders, extruder_counter));
        this->object->volumes[ivolume]->m_is_splittable = 0;
        if (has_image) {
            ImageFillParams p = image_params;
            image_fill_rebase(p, image_old_its, Geometry::translation_transform(-piece_shift));
            this->object->volumes[ivolume]->config.set_key_value("image_fill_params", new ConfigOptionString(p.to_string()));
        }
        ++ idx;
    }

    // Discard the pieces just made for which the convex hull was not generated or is degenerate. Only the pieces:
    // the object's other parts are not this split's to delete (a flat part has an empty hull, and was deleted with
    // the old loop over all volumes). The pieces are volumes [first_piece, ivolume]; go backwards so the indices
    // stay valid, and keep the object, as this volume may be one of those deleted.
    ModelObject *const owner       = this->object;
    const size_t       first_piece = ivolume + 1 - idx;
    for (size_t i = ivolume + 1; i-- > first_piece;) {
        const std::shared_ptr<const TriangleMesh> &hull = owner->volumes[i]->get_convex_hull_shared_ptr();
        if (hull == nullptr || hull->its.vertices.empty() || hull->its.indices.empty()) {
            owner->delete_volume(i);
            --idx;
        }
    }

    return idx;
}

void ModelVolume::translate(const Vec3d& displacement)
{
    set_offset(get_offset() + displacement);
}

void ModelVolume::scale(const Vec3d& scaling_factors)
{
    set_scaling_factor(get_scaling_factor().cwiseProduct(scaling_factors));
}

void ModelObject::scale_to_fit(const Vec3d &size)
{
    Vec3d orig_size = this->bounding_box_exact().size();
    double factor = std::min(
        size.x() / orig_size.x(),
        std::min(
            size.y() / orig_size.y(),
            size.z() / orig_size.z()
        )
    );
    this->scale(factor);
}

void ModelVolume::assign_new_unique_ids_recursive()
{
    ObjectBase::set_new_unique_id();
    config.set_new_unique_id();
    supported_facets.set_new_unique_id();
    seam_facets.set_new_unique_id();
    mmu_segmentation_facets.set_new_unique_id();
    fuzzy_skin_facets.set_new_unique_id();
    inset_facets.set_new_unique_secondary_id();
    open_top_facets.set_new_unique_secondary_id();
    // As set_new_unique_id() already does: the undo/redo stack stores FacetsAnnotation contents keyed
    // by ObjectID, so a clone left sharing these ids with its source can be handed the source's mask
    // on an undo - after which a paint mask and the mesh it was recorded against no longer match.
    for (int i = 0; i < int(TEXTURE_DISPLACEMENT_MAX_LAYERS); ++i)
        texture_displacement_facet(i).set_new_unique_secondary_id(); // EdgeSlicer: see ObjectBase::SecondaryId
}

void ModelVolume::rotate(double angle, Axis axis)
{
    switch (axis)
    {
    case X: { rotate(angle, Vec3d::UnitX()); break; }
    case Y: { rotate(angle, Vec3d::UnitY()); break; }
    case Z: { rotate(angle, Vec3d::UnitZ()); break; }
    default: break;
    }
}

void ModelVolume::rotate(double angle, const Vec3d& axis)
{
    set_rotation(get_rotation() + Geometry::extract_euler_angles(Eigen::Quaterniond(Eigen::AngleAxisd(angle, axis)).toRotationMatrix()));
}

void ModelVolume::mirror(Axis axis)
{
    Vec3d mirror = get_mirror();
    switch (axis)
    {
    case X: { mirror(0) *= -1.0; break; }
    case Y: { mirror(1) *= -1.0; break; }
    case Z: { mirror(2) *= -1.0; break; }
    default: break;
    }
    set_mirror(mirror);
}

// This method could only be called before the meshes of this ModelVolumes are not shared!
void ModelVolume::scale_geometry_after_creation(const Vec3f& versor)
{
    const auto field = this->airbrush_field;
    TriangleSelector::TriangleSplittingData under, paint;
    if (field) {
        under = Airbrush::airbrush_paint_under(*field, mesh().its.indices.size(), mmu_segmentation_facets.get_data());
        paint = mmu_segmentation_facets.get_data();   // touch-ups made with other tools come along
    }
	const_cast<TriangleMesh*>(m_mesh.get())->scale(versor);
    if (m_convex_hull->empty())
        //BBS: recompute the convex hull if it is null for previous too small
        this->calculate_convex_hull();
    else
        const_cast<TriangleMesh*>(m_convex_hull.get())->scale(versor);
    // Airbrush P3 (A4): the field scales with the mesh and is baked again at the printed grain.
    if (field) {
        Transform3d t = Transform3d::Identity();
        t.scale(versor.cast<double>());
        Airbrush::airbrush_carry_field(*this, *field, mesh().its, paint, t, &under);
    }
}

void ModelVolume::transform_this_mesh(const Transform3d &mesh_trafo, bool fix_left_handed)
{
    const auto field = this->airbrush_field;
    TriangleSelector::TriangleSplittingData under, paint;
    if (field) {
        under = Airbrush::airbrush_paint_under(*field, this->mesh().its.indices.size(), mmu_segmentation_facets.get_data());
        paint = mmu_segmentation_facets.get_data();   // touch-ups made with other tools come along
    }
	TriangleMesh mesh = this->mesh();
	mesh.transform(mesh_trafo, fix_left_handed);
	this->set_mesh(std::move(mesh));
    TriangleMesh convex_hull = this->get_convex_hull();
    convex_hull.transform(mesh_trafo, fix_left_handed);
    m_convex_hull = std::make_shared<TriangleMesh>(std::move(convex_hull));
    // Let the rest of the application know that the geometry changed, so the meshes have to be reloaded.
    this->set_new_unique_id();
    // Airbrush P3 (A4): the field follows the mesh and is baked again.
    if (field)
        Airbrush::airbrush_carry_field(*this, *field, this->mesh().its, paint, mesh_trafo, &under);
}

void ModelVolume::transform_this_mesh(const Matrix3d &matrix, bool fix_left_handed)
{
    const auto field = this->airbrush_field;
    TriangleSelector::TriangleSplittingData under, paint;
    if (field) {
        under = Airbrush::airbrush_paint_under(*field, this->mesh().its.indices.size(), mmu_segmentation_facets.get_data());
        paint = mmu_segmentation_facets.get_data();   // touch-ups made with other tools come along
    }
	TriangleMesh mesh = this->mesh();
	mesh.transform(matrix, fix_left_handed);
	this->set_mesh(std::move(mesh));
    TriangleMesh convex_hull = this->get_convex_hull();
    convex_hull.transform(matrix, fix_left_handed);
    m_convex_hull = std::make_shared<TriangleMesh>(std::move(convex_hull));
    // Let the rest of the application know that the geometry changed, so the meshes have to be reloaded.
    this->set_new_unique_id();
    if (field) {
        Transform3d t = Transform3d::Identity();
        t.linear()    = matrix;
        Airbrush::airbrush_carry_field(*this, *field, this->mesh().its, paint, t, &under);
    }
}

void ModelVolume::convert_from_imperial_units()
{
    assert(! this->source.is_converted_from_meters);
    this->scale_geometry_after_creation(25.4f);
    this->set_offset(Vec3d(0, 0, 0));
    this->source.is_converted_from_inches = true;
}

void ModelVolume::convert_from_meters()
{
    assert(! this->source.is_converted_from_inches);
    this->scale_geometry_after_creation(1000.f);
    this->set_offset(Vec3d(0, 0, 0));
    this->source.is_converted_from_meters = true;
}

bool ModelVolume::is_mm_painted_everywhere() const
{
    const TriangleSelector::TriangleSplittingData &data = this->mmu_segmentation_facets.get_data();
    // Unpainted facets are not stored, and the unpainted parts of a split facet are stored as NONE.
    return data.triangles_to_split.size() == this->mesh().its.indices.size() &&
           !data.used_states[static_cast<size_t>(EnforcerBlockerType::NONE)];
}

// Orca: Implement prusa's filament shrink compensation approach
// Returns 0-based indices of extruders painted by multi-material painting gizmo.
std::vector<size_t> ModelVolume::get_extruders_from_multi_material_painting() const {
     if (!this->is_mm_painted())
         return {};

     const TriangleSelector::TriangleSplittingData &data = this->mmu_segmentation_facets.get_data();

     std::vector<size_t> extruders;
     for (size_t state_idx = static_cast<size_t>(EnforcerBlockerType::Extruder1); state_idx < data.used_states.size(); ++state_idx) {
         if (data.used_states[state_idx])
             extruders.emplace_back(state_idx - 1);
     }

     return extruders;
 }

void ModelInstance::transform_mesh(TriangleMesh* mesh, bool dont_translate) const
{
    mesh->transform(dont_translate ? get_matrix_no_offset() : get_matrix());
}

BoundingBoxf3 ModelInstance::transform_bounding_box(const BoundingBoxf3 &bbox, bool dont_translate) const
{
    return bbox.transformed(dont_translate ? get_matrix_no_offset() : get_matrix());
}

Vec3d ModelInstance::transform_vector(const Vec3d& v, bool dont_translate) const
{
    return dont_translate ? get_matrix_no_offset() * v : get_matrix() * v;
}

void ModelInstance::transform_polygon(Polygon* polygon) const
{
    // CHECK_ME -> Is the following correct or it should take in account all three rotations ?
    polygon->rotate(get_rotation(Z)); // rotate around polygon origin
    // CHECK_ME -> Is the following correct ?
    polygon->scale(get_scaling_factor(X), get_scaling_factor(Y)); // scale around polygon origin
}

//BBS
// BBS set print speed table and find maximum speed
void Model::setPrintSpeedTable(const DynamicPrintConfig& config, const PrintConfig& print_config) {
    //Slic3r::DynamicPrintConfig config = wxGetApp().preset_bundle->full_config();
    printSpeedMap.maxSpeed = 0;
    if (config.has("inner_wall_speed")) {
        printSpeedMap.perimeterSpeed = config.opt_float("inner_wall_speed", 0);
        if (printSpeedMap.perimeterSpeed > printSpeedMap.maxSpeed)
            printSpeedMap.maxSpeed = printSpeedMap.perimeterSpeed;
    }
    if (config.has("outer_wall_speed")) {
        printSpeedMap.externalPerimeterSpeed = config.opt_float("outer_wall_speed", 0);
        printSpeedMap.maxSpeed = std::max(printSpeedMap.maxSpeed, printSpeedMap.externalPerimeterSpeed);
    }
    if (config.has("sparse_infill_speed")) {
        printSpeedMap.infillSpeed = config.opt_float("sparse_infill_speed", 0);
        if (printSpeedMap.infillSpeed > printSpeedMap.maxSpeed)
            printSpeedMap.maxSpeed = printSpeedMap.infillSpeed;
    }
    if (config.has("internal_solid_infill_speed")) {
        printSpeedMap.solidInfillSpeed = config.opt_float("internal_solid_infill_speed", 0);
        if (printSpeedMap.solidInfillSpeed > printSpeedMap.maxSpeed)
            printSpeedMap.maxSpeed = printSpeedMap.solidInfillSpeed;
    }
    if (config.has("top_surface_speed")) {
        printSpeedMap.topSolidInfillSpeed = config.opt_float("top_surface_speed", 0);
        if (printSpeedMap.topSolidInfillSpeed > printSpeedMap.maxSpeed)
            printSpeedMap.maxSpeed = printSpeedMap.topSolidInfillSpeed;
    }
    if (config.has("support_speed")) {
        printSpeedMap.supportSpeed = config.opt_float("support_speed", 0);

        if (printSpeedMap.supportSpeed > printSpeedMap.maxSpeed)
            printSpeedMap.maxSpeed = printSpeedMap.supportSpeed;
    }


    //auto& print = wxGetApp().plater()->get_partplate_list().get_current_fff_print();
    //auto print_config = print.config();
    //printSpeedMap.bed_poly.points = get_bed_shape(*(wxGetApp().plater()->config()));
    printSpeedMap.bed_poly.points = get_bed_shape(config);
    // Same reading of bed_exclude_area as validation and arrange (rectangles or one polygon).
    const Polygons bed_left = diff({ printSpeedMap.bed_poly }, get_bed_excluded_area(print_config));
    if (!bed_left.empty())
        printSpeedMap.bed_poly = bed_left.front();
}

// find temperature of heatend and bed and matierial of an given extruder
void Model::setExtruderParams(const DynamicPrintConfig& config, int extruders_count) {
    extruderParamsMap.clear();
    //Slic3r::DynamicPrintConfig config = wxGetApp().preset_bundle->full_config();
    // BBS
    //int numExtruders = wxGetApp().preset_bundle->filament_presets.size();
    for (unsigned int i = 0; i != extruders_count; ++i) {
        std::string matName = "";
        // BBS
        int bedTemp = 35;
        double endTemp = 0.f;
        if (config.has("filament_type")) {
            matName = config.opt_string("filament_type", i);
        }
        if (const auto *nozzle_temp = config.option<ConfigOptionInts>("nozzle_temperature")) {
            endTemp = get_value_at(config, *nozzle_temp, ConfigFlowDomain::Filament, i);
        }

        // FIXME: curr_bed_type is now a plate config rather than a global config.
        // Currently bed temp is not used for brim generation, so just comment it for now.
#if 0
        if (config.has("curr_bed_type")) {
            BedType curr_bed_type = config.opt_enum<BedType>("curr_bed_type");
            bedTemp = config.opt_int(get_bed_temp_key(curr_bed_type), i);
        }
#endif
        if (i == 0) extruderParamsMap.insert({ i,{matName, bedTemp, endTemp} });
        extruderParamsMap.insert({ i + 1,{matName, bedTemp, endTemp} });
    }
}

static void get_real_filament_id(const unsigned char &id, std::string &result) {
    if (id < CONST_FILAMENTS.size()) {
        result = CONST_FILAMENTS[id];
    } else {
        result = "";//error
    }
};

// Paint one ModelVolume from a per-vertex filament id array; `vertex_filament_ids` addresses
// this volume's vertices and must have exactly `vertex_count` entries. Lifted unchanged out of
// Model::obj_import_vertex_color_deal so the OBJ path and the glTF multi-volume path share one
// implementation - including the split-triangle encoding for a face whose three corners land on
// three different filaments, which is the interesting part.
static bool paint_volume_from_vertex_colors(ModelVolume *volume, const unsigned char *vertex_filament_ids,
                                            size_t vertex_count, unsigned char first_extruder_id)
{
    enum VertexColorCase {
        _3_SAME_COLOR,
        _3_DIFF_COLOR,
        _2_SAME_1_DIFF_COLOR,
    };
    auto calc_vertex_color_case = [](const unsigned char &c0, const unsigned char &c1, const unsigned char &c2, VertexColorCase &vertex_color_case,
                                     unsigned char &iso_index) {
        if (c0 == c1 && c1 == c2) {
            vertex_color_case = VertexColorCase::_3_SAME_COLOR;
        } else if (c0 != c1 && c1 != c2 && c0 != c2) {
            vertex_color_case = VertexColorCase::_3_DIFF_COLOR;
        } else if (c0 == c1) {
            vertex_color_case = _2_SAME_1_DIFF_COLOR;
            iso_index         = 2;
        } else if (c1 == c2) {
            vertex_color_case = _2_SAME_1_DIFF_COLOR;
            iso_index         = 0;
        } else if (c0 == c2) {
            vertex_color_case = _2_SAME_1_DIFF_COLOR;
            iso_index         = 1;
        } else {
            std::cout << "error";
        }
    };
    // `volume` is now a parameter.
    // the caller sets the volume's extruder before painting.
    auto face_count = volume->mesh().its.indices.size();
    volume->mmu_segmentation_facets.reset();
    volume->mmu_segmentation_facets.reserve(face_count);
    if (volume->mesh().its.vertices.size() != vertex_count) {
        return false;
    }
    for (size_t i = 0; i < volume->mesh().its.indices.size(); i++) {
        auto face   = volume->mesh().its.indices[i];
        auto filament_id0 = vertex_filament_ids[face[0]];
        auto filament_id1 = vertex_filament_ids[face[1]];
        auto filament_id2 = vertex_filament_ids[face[2]];
        if (filament_id0 == first_extruder_id && filament_id1 == first_extruder_id && filament_id2 == first_extruder_id) {
            continue;
        }
        if (i == 0) {
            std::cout << "";
        }
        VertexColorCase vertex_color_case;
        unsigned char iso_index;
        calc_vertex_color_case(filament_id0, filament_id1, filament_id2, vertex_color_case, iso_index);
        switch (vertex_color_case) {
        case _3_SAME_COLOR: {
            std::string result;
            get_real_filament_id(filament_id0, result);
            volume->mmu_segmentation_facets.set_triangle_from_string(i, result);
            break;
        }
        case _3_DIFF_COLOR: {
            std::string result0, result1, result2;
            get_real_filament_id(filament_id0, result0);
            get_real_filament_id(filament_id1, result1);
            get_real_filament_id(filament_id2, result2);

            auto v0 = volume->mesh().its.vertices[face[0]];
            auto v1 = volume->mesh().its.vertices[face[1]];
            auto v2 = volume->mesh().its.vertices[face[2]];
            auto                 dir_0_1  = (v1 - v0).normalized().eval();
            auto                 dir_0_2  = (v2 - v0).normalized().eval();
            float                sita0    = acos(dir_0_1.dot(dir_0_2));
            auto                 dir_1_0  = (-dir_0_1).eval();
            auto                 dir_1_2  = (v2 - v1).normalized().eval();
            float                sita1    = acos(dir_1_0.dot(dir_1_2));
            float                sita2    = PI - sita0 - sita1;
            std::array<float, 3> sitas    = {sita0, sita1, sita2};
            float                max_sita = sitas[0];
            int                  max_sita_vertex_index = 0;
            for (size_t j = 1; j < sitas.size(); j++) {
                if (sitas[j] > max_sita) {
                    max_sita_vertex_index = j;
                    max_sita = sitas[j];
                }
            }
            if (max_sita_vertex_index == 0) {
                volume->mmu_segmentation_facets.set_triangle_from_string(i, result0 + result1 + result2 + (result1 + result2 + "5" )+ "3"); //"1C0C2C0C1C13"
            } else if (max_sita_vertex_index == 1) {
                volume->mmu_segmentation_facets.set_triangle_from_string(i, result0 + result1 + result2 + (result0 + result2 + "9") + "3");
            } else{// if (max_sita_vertex_index == 2)
                volume->mmu_segmentation_facets.set_triangle_from_string(i, result0 + result1 + result2 + (result1 + result0 + "1") + "3");
            }
            break;
        }
        case _2_SAME_1_DIFF_COLOR: {
            std::string result0, result1, result2;
            get_real_filament_id(filament_id0, result0);
            get_real_filament_id(filament_id1, result1);
            get_real_filament_id(filament_id2, result2);
            if (iso_index == 0) {
                volume->mmu_segmentation_facets.set_triangle_from_string(i, result0 + result1 + result1 + "2");
            } else if (iso_index == 1) {
                volume->mmu_segmentation_facets.set_triangle_from_string(i, result1 + result0 + result0 + "6");
            } else if (iso_index == 2) {
                volume->mmu_segmentation_facets.set_triangle_from_string(i, result2 + result0 + result0 + "A");
            }
            break;
        }
        default: break;
        }
    }
    return true;
}

bool Model::obj_import_vertex_color_deal(const std::vector<unsigned char> &vertex_filament_ids, const unsigned char &first_extruder_id, Model *model)
{
    if (vertex_filament_ids.size() == 0) {
        return false;
    }
    // 2.generate mmu_segmentation_facets
    if (model->objects.size() == 1 ) {
        auto obj = model->objects[0];
        obj->config.set("extruder", first_extruder_id);
        if (obj->volumes.size() == 1) {
            auto volume = obj->volumes[0];
            volume->config.set("extruder", first_extruder_id);
            return paint_volume_from_vertex_colors(volume, vertex_filament_ids.data(), vertex_filament_ids.size(),
                                                   first_extruder_id);
        }
    }
    return false;
}

// Ultra (glTF): one filament id per ModelVolume of the single imported object. No painting - a
// glTF material is per primitive and a primitive is a volume, so the natural result is a per-part
// "extruder" config. Parts stay editable and nothing lands in mmu_segmentation_facets.
bool Model::import_volume_color_deal(const std::vector<unsigned char> &volume_filament_ids, const unsigned char &first_extruder_id, Model *model)
{
    if (volume_filament_ids.empty())
        return false;
    if (model->objects.size() != 1)
        return false;
    auto obj = model->objects[0];
    if (volume_filament_ids.size() != obj->volumes.size())
        return false;
    obj->config.set("extruder", first_extruder_id);
    for (size_t i = 0; i < obj->volumes.size(); i++) {
        const unsigned char id = volume_filament_ids[i];
        // Phase 5e: every part gets the filament the dialog chose for it - filament 1 included, which
        // the old "id <= 1" skip left on the object's filament whatever that was.
        if (id == 0)
            continue;
        obj->volumes[i]->config.set("extruder", (int) id);
    }
    return true;
}

// Ultra (glTF): per-vertex colours across ALL volumes of the single imported object, concatenated
// in volume order. Same encoding as obj_import_vertex_color_deal, walked with a running offset.
// The total length is checked before anything is painted, so a mismatch leaves the model clean.
bool Model::import_multi_volume_vertex_color_deal(const std::vector<unsigned char> &vertex_filament_ids, const unsigned char &first_extruder_id, Model *model)
{
    if (vertex_filament_ids.empty())
        return false;
    if (model->objects.size() != 1)
        return false;
    auto   obj   = model->objects[0];
    size_t total = 0;
    for (const ModelVolume *v : obj->volumes)
        total += v->mesh().its.vertices.size();
    if (total != vertex_filament_ids.size())
        return false;
    obj->config.set("extruder", first_extruder_id);
    size_t offset = 0;
    for (ModelVolume *volume : obj->volumes) {
        const size_t count = volume->mesh().its.vertices.size();
        volume->config.set("extruder", first_extruder_id);
        if (!paint_volume_from_vertex_colors(volume, vertex_filament_ids.data() + offset, count, first_extruder_id))
            return false;
        offset += count;
    }
    return true;
}

// Paint one ModelVolume from a per-face filament id array; `face_filament_ids` addresses this
// volume's triangles and must have exactly `face_count_in` entries. Lifted unchanged out of
// Model::obj_import_face_color_deal so the OBJ path and the glTF texture path share one
// implementation - the same treatment the vertex path got.
static bool paint_volume_from_face_colors(ModelVolume *volume, const unsigned char *face_filament_ids,
                                          size_t face_count_in, unsigned char first_extruder_id)
{
    const size_t face_count = volume->mesh().its.indices.size();
    if (face_count != face_count_in) { return false; }
    // Image Fill (Phase 2): the states are the ids as given, and the bitstream is written by the
    // shared encoder (ImageFill.cpp's image_fill_encode) instead of by CONST_FILAMENTS' hex table
    // through set_triangle_from_string. Same result, one writer - and the encoder is the one the
    // Image fill dialog uses, so a painted import and a painted image cannot drift apart.
    //
    // Phase 5e: a face is left unpainted when its filament is the PART's own one - the
    // `first_extruder_id` the caller sets as the volume's extruder - because it prints with that
    // anyway. Every other filament is painted, filament 1 included. The old rule skipped id 1
    // whatever the part's filament was, so with the colour dialog's first cluster on, say,
    // filament 3, every face meant for filament 1 printed in filament 3.
    std::vector<int> states(face_count, 0);
    for (size_t i = 0; i < face_count; ++i) {
        const int id = int(face_filament_ids[i]);
        states[i]    = (id <= 0 || id == int(first_extruder_id)) ? 0 : id;
    }
    TriangleSelector sel(volume->mesh());
    sel.deserialize(image_fill_encode(face_count, 0, states), /*needs_reset=*/true);
    volume->mmu_segmentation_facets.set(sel);
    return true;
}

// Image Fill (Phase 2): paint one volume from SUB-facet colours. `sub_colors` holds 4^depth
// entries for each of this volume's triangles; `palette` / `palette_ids` are the filaments the
// colour dialog decided on, with the colour each stands for.
static bool paint_volume_from_sub_face_colors(ModelVolume *volume, const std::vector<std::array<float, 3>> &sub_colors,
                                              const std::vector<std::array<float, 3>> &palette,
                                              const std::vector<int> &palette_ids, int depth,
                                              unsigned char first_extruder_id)
{
    // Phase 5e: the part's own filament is the background - a leaf it wins stays unpainted.
    const ImageFillResult res = image_fill_from_face_colors(volume->mesh().its, sub_colors, palette,
                                                            palette_ids, /*background=*/int(first_extruder_id), depth);
    if (!res.ok)
        return false;
    TriangleSelector sel(volume->mesh());
    sel.deserialize(res.painting, /*needs_reset=*/true);
    volume->mmu_segmentation_facets.set(sel);
    return true;
}

bool Model::obj_import_face_color_deal(const std::vector<unsigned char> &face_filament_ids, const unsigned char &first_extruder_id, Model *model)
{
    if (face_filament_ids.size() == 0) { return false; }
    // 2.generate mmu_segmentation_facets
    if (model->objects.size() == 1) {
        auto obj = model->objects[0];
        obj->config.set("extruder", first_extruder_id);
        if (obj->volumes.size() == 1) {
            auto volume        = obj->volumes[0];
            volume->config.set("extruder", first_extruder_id);
            return paint_volume_from_face_colors(volume, face_filament_ids.data(), face_filament_ids.size(), first_extruder_id);
        }
    }
    return false;
}

// Ultra (glTF textures): per-face colours across ALL volumes of the single imported object,
// concatenated in volume order. Same encoding as obj_import_face_color_deal, walked with a
// running offset, and the total length is checked before anything is painted.
bool Model::import_multi_volume_face_color_deal(const std::vector<unsigned char> &face_filament_ids, const unsigned char &first_extruder_id, Model *model)
{
    if (face_filament_ids.empty())
        return false;
    if (model->objects.size() != 1)
        return false;
    auto   obj   = model->objects[0];
    size_t total = 0;
    for (const ModelVolume *v : obj->volumes)
        total += v->mesh().its.indices.size();
    if (total != face_filament_ids.size())
        return false;
    obj->config.set("extruder", first_extruder_id);
    size_t offset = 0;
    for (ModelVolume *volume : obj->volumes) {
        const size_t count = volume->mesh().its.indices.size();
        volume->config.set("extruder", first_extruder_id);
        if (!paint_volume_from_face_colors(volume, face_filament_ids.data() + offset, count, first_extruder_id))
            return false;
        offset += count;
    }
    return true;
}

// Image Fill (Phase 2): the sub-facet variant. See Model.hpp for why it exists.
bool Model::import_multi_volume_face_color_deal(const std::vector<unsigned char> &face_filament_ids,
                                                const std::vector<RGBA>          &face_colors,
                                                const std::vector<RGBA>          &sub_face_colors,
                                                int                               depth,
                                                const unsigned char              &first_extruder_id,
                                                Model                            *model)
{
    size_t per = 1;
    for (int i = 0; i < depth; ++i) per *= 4;
    // Any mismatch and this is not a case the sub-facet path can serve; the caller falls back.
    if (depth <= 0 || face_filament_ids.empty() || face_colors.size() != face_filament_ids.size() ||
        sub_face_colors.size() != face_colors.size() * per)
        return false;
    if (model == nullptr || model->objects.size() != 1)
        return false;
    ModelObject *obj = model->objects[0];
    size_t       total = 0;
    for (const ModelVolume *v : obj->volumes)
        total += v->mesh().its.indices.size();
    if (total != face_filament_ids.size())
        return false;

    // The palette: one entry per DISTINCT id the dialog handed back, and the colour it stands
    // for is the mean of the imported colours that were mapped to it. That is exactly the
    // decision the user (or the headless matcher) made - the sub-facet pass only decides which
    // of those the finer samples belong to, so a filament nobody chose can never appear.
    std::vector<int>                  ids;
    std::vector<std::array<double, 3>> sums;
    std::vector<size_t>               counts;
    for (size_t i = 0; i < face_filament_ids.size(); ++i) {
        const int id = int(face_filament_ids[i]);
        // Phase 5e: every filament the dialog chose is a palette entry, the part's own one and
        // filament 1 included. Leaving id 1 out (the old rule) meant a leaf whose colour was
        // filament 1's could only be painted with the nearest OTHER filament. Which leaves stay
        // unpainted is decided by the background, i.e. the part's own filament.
        if (id <= 0)
            continue;
        auto it = std::find(ids.begin(), ids.end(), id);
        size_t k;
        if (it == ids.end()) {
            k = ids.size();
            ids.push_back(id);
            sums.push_back({0., 0., 0.});
            counts.push_back(0);
        } else {
            k = size_t(it - ids.begin());
        }
        for (int c = 0; c < 3; ++c) sums[k][c] += double(face_colors[i][c]);
        ++counts[k];
    }
    if (ids.size() < 2)
        return false;   // nothing to choose between; the per-facet path is exactly as good

    std::vector<std::array<float, 3>> palette;
    palette.reserve(ids.size());
    for (size_t k = 0; k < ids.size(); ++k)
        palette.push_back({float(sums[k][0] / double(counts[k])), float(sums[k][1] / double(counts[k])),
                           float(sums[k][2] / double(counts[k]))});

    obj->config.set("extruder", first_extruder_id);
    size_t offset = 0;
    for (ModelVolume *volume : obj->volumes) {
        const size_t count = volume->mesh().its.indices.size();
        volume->config.set("extruder", first_extruder_id);
        std::vector<std::array<float, 3>> slice;
        slice.reserve(count * per);
        for (size_t i = 0; i < count * per; ++i) {
            const RGBA &c = sub_face_colors[offset * per + i];
            slice.push_back({c[0], c[1], c[2]});
        }
        if (!paint_volume_from_sub_face_colors(volume, slice, palette, ids, depth, first_extruder_id))
            return false;
        offset += count;
    }
    return true;
}

// update the maxSpeed of an object if it is different from the global configuration
double Model::findMaxSpeed(const ModelObject* object) {
    auto objectKeys = object->config.keys();
    double objMaxSpeed = -1.;
    if (objectKeys.empty())
        return Model::printSpeedMap.maxSpeed;
    double perimeterSpeedObj = Model::printSpeedMap.perimeterSpeed;
    double externalPerimeterSpeedObj = Model::printSpeedMap.externalPerimeterSpeed;
    double infillSpeedObj = Model::printSpeedMap.infillSpeed;
    double solidInfillSpeedObj = Model::printSpeedMap.solidInfillSpeed;
    double topSolidInfillSpeedObj = Model::printSpeedMap.topSolidInfillSpeed;
    double supportSpeedObj = Model::printSpeedMap.supportSpeed;
    double smallPerimeterSpeedObj = Model::printSpeedMap.smallPerimeterSpeed;
    double smallSupportPerimeterSpeedObj = Model::printSpeedMap.smallSupportPerimeterSpeed;
    std::optional<FloatOrPercent> smallSupportPerimeterSpeedOpt;
    for (std::string objectKey : objectKeys) {
        if (objectKey == "inner_wall_speed"){
            perimeterSpeedObj = object->config.get().opt_float(objectKey, 0);
            externalPerimeterSpeedObj = Model::printSpeedMap.externalPerimeterSpeed / Model::printSpeedMap.perimeterSpeed * perimeterSpeedObj;
        }
        if (objectKey == "sparse_infill_speed")
            infillSpeedObj = object->config.get().opt_float(objectKey, 0);
        if (objectKey == "internal_solid_infill_speed")
            solidInfillSpeedObj = object->config.get().opt_float(objectKey, 0);
        if (objectKey == "top_surface_speed")
            topSolidInfillSpeedObj = object->config.get().opt_float(objectKey, 0);
        if (objectKey == "support_speed")
            supportSpeedObj = object->config.get().opt_float(objectKey, 0);
        if (objectKey == "outer_wall_speed")
            externalPerimeterSpeedObj = object->config.get().opt_float(objectKey, 0);
        if (objectKey == "small_perimeter_speed") {
            if (const auto *opt = object->config.get().option<ConfigOptionFloatsOrPercents>(objectKey)) {
                const FloatOrPercent v = opt->get_at(0);
                smallPerimeterSpeedObj = v.percent ? v.value / 100.0 * perimeterSpeedObj : v.value;
            }
        }
        // OrcaSlicer #13459 / #15232: a FloatOrPercent; a percentage is of the support speed, which is
        // resolved after the loop (the keys come sorted, "small_support..." before "support_speed").
        if (objectKey == "small_support_perimeter_speed") {
            if (const auto *opt = object->config.get().option<ConfigOptionFloatsOrPercents>(objectKey))
                smallSupportPerimeterSpeedOpt = opt->get_at(0);
        }
    }
    if (smallSupportPerimeterSpeedOpt)
        smallSupportPerimeterSpeedObj = smallSupportPerimeterSpeedOpt->percent ?
                                            smallSupportPerimeterSpeedOpt->value / 100.0 * supportSpeedObj :
                                            smallSupportPerimeterSpeedOpt->value;
    objMaxSpeed = std::max(perimeterSpeedObj, std::max(externalPerimeterSpeedObj, std::max(infillSpeedObj, std::max(solidInfillSpeedObj, std::max(topSolidInfillSpeedObj, std::max(supportSpeedObj, std::max(smallPerimeterSpeedObj, std::max(smallSupportPerimeterSpeedObj, objMaxSpeed))))))));
    if (objMaxSpeed <= 0) objMaxSpeed = 250.;
    return objMaxSpeed;
}

// BBS: thermal length is calculated according to the material of a volume
double Model::getThermalLength(const ModelVolume* modelVolumePtr) {
    double thermalLength = 200.;
    auto aa = modelVolumePtr->extruder_id();
    if (Model::extruderParamsMap.find(aa) != Model::extruderParamsMap.end()) {
        if (Model::extruderParamsMap.at(aa).materialName == "ABS" ||
            Model::extruderParamsMap.at(aa).materialName == "PA-CF" ||
            Model::extruderParamsMap.at(aa).materialName == "PET-CF") {
            thermalLength = 100;
        }
        if (Model::extruderParamsMap.at(aa).materialName == "PC") {
            thermalLength = 40;
        }
        if (Model::extruderParamsMap.at(aa).materialName == "TPU") {
            thermalLength = 1000;
        }

    }
    return thermalLength;
}

// BBS: thermal length calculation for a group of volumes
double Model::getThermalLength(const std::vector<ModelVolume*> modelVolumePtrs)
{
    double thermalLength = 1250.;

    for (const auto& modelVolumePtr : modelVolumePtrs) {
        if (modelVolumePtr != nullptr) {
            // the thermal length of a group is decided by the volume with shortest thermal length
            thermalLength = std::min(thermalLength, getThermalLength(modelVolumePtr));
        }
    }
    return thermalLength;
}
// max printing speed, difference in bed temperature and envirument temperature and bed adhesion coefficients are considered
double ModelInstance::get_auto_brim_width(double deltaT, double adhesion) const
{
    BoundingBoxf3 raw_bbox = object->raw_mesh_bounding_box();
    double maxSpeed = Model::findMaxSpeed(object);

    auto bbox_size = transform_bounding_box(raw_bbox).size();
    double height_to_area = std::max(bbox_size(2) / (bbox_size(0) * bbox_size(0) * bbox_size(1)),
        bbox_size(2) / (bbox_size(1) * bbox_size(1) * bbox_size(0)));
    double thermalLength = sqrt(bbox_size(0)* bbox_size(0) + bbox_size(1)* bbox_size(1));
    double thermalLengthRef = Model::getThermalLength(object->volumes);

    double brim_width = adhesion * std::min(std::min(std::max(height_to_area * 200 * maxSpeed/200, thermalLength * 8. / thermalLengthRef * std::min(bbox_size(2), 30.) / 30.), 20.), 1.5 * thermalLength);
    // small brims are omitted
    if (brim_width < 5 && brim_width < 1.5 * thermalLength)
        brim_width = 0;
    return brim_width;
}

//BBS: instance's convex_hull_2d
Polygon ModelInstance::convex_hull_2d()
{
    //BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": name %1%, is_valid %2%")% this->object->name.c_str()% convex_hull.is_valid();
    //if (!convex_hull.is_valid())
    { // this logic is not working right now, as moving instance doesn't update convex_hull
        const Transform3d& trafo_instance = get_matrix();
        convex_hull = get_object()->convex_hull_2d(trafo_instance);
    }
    //int size = convex_hull.size();
    //BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": convex_hull, point size %1%")% size;
    //for (int i = 0; i < size; i++)
    //    BOOST_LOG_TRIVIAL(info) << boost::format(": point %1%, position {%2%, %3%}")% i% convex_hull[i].x()% convex_hull[i].y();

    return convex_hull;
}

//BBS: invalidate instance's convex_hull_2d
void ModelInstance::invalidate_convex_hull_2d()
{
    convex_hull.clear();
}

//BBS adhesion coefficients from model object class
double getadhesionCoeff(const ModelVolumePtrs objectVolumes)
{
    double adhesionCoeff = 1;
    for (const ModelVolume* modelVolume : objectVolumes) {
        if (modelVolume->is_precise_seam())
            continue; // non-printing helper geometry
        if (Model::extruderParamsMap.find(modelVolume->extruder_id()) != Model::extruderParamsMap.end()) {
            if (Model::extruderParamsMap.at(modelVolume->extruder_id()).materialName == "PETG" ||
                Model::extruderParamsMap.at(modelVolume->extruder_id()).materialName == "PCTG") {
                adhesionCoeff = 2;
            }
            else if (Model::extruderParamsMap.at(modelVolume->extruder_id()).materialName == "TPU") {
                adhesionCoeff = 0.5;
            }
        }
    }
    return adhesionCoeff;
}

//BBS maximum temperature difference from model object class
double getTemperatureFromExtruder(const ModelVolumePtrs objectVolumes) {
    // BBS: FIXME
#if 1
    std::vector<size_t> extruders;
    for (const ModelVolume* modelVolume : objectVolumes) {
        if (modelVolume->is_precise_seam())
            continue; // non-printing helper geometry
        if (modelVolume->extruder_id() >= 0)
            extruders.push_back(modelVolume->extruder_id());
    }

    double maxDeltaTemp = 0;
    for (auto extruderID : extruders) {
        if (Model::extruderParamsMap.find(extruderID) != Model::extruderParamsMap.end())
            if (Model::extruderParamsMap.at(extruderID).bedTemp != 0){
                maxDeltaTemp = std::max(maxDeltaTemp, (double)Model::extruderParamsMap.at(extruderID).bedTemp);
                break;
            }
    }
    return maxDeltaTemp;
#else
    return 0.f;
#endif
}

double ModelInstance::get_auto_brim_width() const
{
    return 0.;
    double adhcoeff = getadhesionCoeff(object->volumes);
    double DeltaT = getTemperatureFromExtruder(object->volumes);
    // get auto brim width (Note even if the global brim_type=btOuterBrim, we can still go into this branch)
    return get_auto_brim_width(DeltaT, adhcoeff);
}

void ModelInstance::get_arrange_polygon(void *ap, const Slic3r::DynamicPrintConfig &config_global) const
{
//    static const double SIMPLIFY_TOLERANCE_MM = 0.1;

    Vec3d rotation = get_rotation();
    rotation.z()   = 0.;
    Geometry::Transformation t(m_transformation);
    t.set_offset(get_offset().z() * Vec3d::UnitZ());
    t.set_rotation(rotation);
    Polygon p = get_object()->convex_hull_2d(t.get_matrix());

//    if (!p.points.empty()) {
//        Polygons pp{p};
//        pp = p.simplify(scaled<double>(SIMPLIFY_TOLERANCE_MM));
//        if (!pp.empty()) p = pp.front();
//    }

    arrangement::ArrangePolygon& ret = *(arrangement::ArrangePolygon*)ap;
    ret.poly.contour = std::move(p);
    ret.translation  = Vec2crd{scaled(get_offset(X)), scaled(get_offset(Y))};
    ret.rotation     = get_rotation(Z);

    //BBS: add materials related information
    ModelVolume *volume = NULL;
    for (size_t i = 0; i < object->volumes.size(); ++i) {
        if (object->volumes[i]->is_model_part()) {
            volume = object->volumes[i];
            if (!volume) {
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << "invalid object, should not happen";
                return;
            }
            auto ve = object->volumes[i]->get_extruders();
            ret.extrude_ids.insert(ret.extrude_ids.end(), ve.begin(), ve.end());
        }
    }

    // get per-object support extruders
    auto op = object->get_config_value<ConfigOptionBool>(config_global, "enable_support");
    bool is_support_enabled = op && op->getBool();
    if (is_support_enabled) {
        auto op1 = object->get_config_value<ConfigOptionInt>(config_global, "support_filament");
        auto op2 = object->get_config_value<ConfigOptionInt>(config_global, "support_interface_filament");
        int extruder_id;
        // id==0 means follow previous material, so need not be recorded
        if (op1 && (extruder_id = op1->getInt()) > 0) ret.extrude_ids.push_back(extruder_id);
        if (op2 && (extruder_id = op2->getInt()) > 0) ret.extrude_ids.push_back(extruder_id);
    } else if (auto addon_on = [this, &config_global](const char *key) {
                   const ConfigOption *opt = object->config.has(key) ? object->config.option(key) : config_global.option(key);
                   // Base option + virtual getInt(): a typed ConfigOptionEnum downcast of a generic enum is UB. Both
                   // switches are enums whose 0 is Off.
                   return opt && opt->type() == coEnum && opt->getInt() != 0;
               };
               addon_on("stabilizer_supports") || addon_on("support_fins")) {
        // Side stabilizers and support fins print with the support filament even with supports off.
        auto op1 = object->get_config_value<ConfigOptionInt>(config_global, "support_filament");
        int extruder_id;
        if (op1 && (extruder_id = op1->getInt()) > 0) ret.extrude_ids.push_back(extruder_id);
    }

    // Orca #17655: a chosen brim filament prints the object's brim. Base option + getInt() for the enum, as above.
    {
        const ConfigOption *brim_type = object->config.has("brim_type") ? object->config.option("brim_type") : config_global.option("brim_type");
        auto                brim_opt  = object->get_config_value<ConfigOptionInt>(config_global, "brim_filament_id");
        int                 brim_id;
        if (brim_type != nullptr && brim_type->getInt() != int(btNoBrim) && brim_opt && (brim_id = brim_opt->getInt()) > 0)
            ret.extrude_ids.push_back(brim_id);
    }

    if (ret.extrude_ids.empty()) //the default extruder
        ret.extrude_ids.push_back(1);
}

ModelInstanceEPrintVolumeState ModelInstance::calc_print_volume_state(const BuildVolume& build_volume) const
{
    enum {
        INSIDE = 1,
        OUTSIDE = 2
    };

    unsigned int inside_outside = 0;
    for (const ModelVolume* vol : this->object->volumes) {
        if (vol->is_model_part()) {
            //BBS: add bounding box empty check logic, for some volume is empty before split(it will be removed after split to object)
            BoundingBoxf3 bb = vol->get_convex_hull().bounding_box();
            Vec3d size = bb.size();
            if ((size.x() == 0.f) || (size.y() == 0.f) || (size.z() == 0.f)) {
                BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(", object %1%'s vol %2% is empty, skip it, box: {%3%, %4%, %5%} to {%6%, %7%, %8%}")%this->object->name %vol->name\
                    %bb.min.x() %bb.min.y() %bb.min.z()%bb.max.x() %bb.max.y() %bb.max.z();
                continue;
            }

            const Transform3d matrix = this->get_matrix() * vol->get_matrix();

            const auto bboxt = bb.transformed(matrix);
            const BoundingBoxf bbox2d{to_2d(bboxt.min), to_2d(bboxt.max)};
            BuildVolume::ObjectState state;
            if (!build_volume.bounding_volume2d().inflated(BuildVolume::SceneEpsilon).overlap(bbox2d))
                state = BuildVolume::ObjectState::Outside;
            else
                state = build_volume.object_state(vol->mesh().its, matrix.cast<float>(), true /* may be below print bed */);
            if (state == BuildVolume::ObjectState::Inside)
                // Volume is completely inside.
                inside_outside |= INSIDE;
            else if (state == BuildVolume::ObjectState::Outside)
                // Volume is completely outside.
                inside_outside |= OUTSIDE;
            else if (state == BuildVolume::ObjectState::Below) {
                // Volume below the print bed, thus it is completely outside, however this does not prevent the object to be printable
                // if some of its volumes are still inside the build volume.
            } else
                // Volume colliding with the build volume.
                inside_outside |= INSIDE | OUTSIDE;
        }
    }

    return inside_outside == (INSIDE | OUTSIDE) ? ModelInstancePVS_Partly_Outside :
           inside_outside == INSIDE ? ModelInstancePVS_Inside : ModelInstancePVS_Fully_Outside;
}

indexed_triangle_set FacetsAnnotation::get_facets(const ModelVolume& mv, EnforcerBlockerType type) const
{
    TriangleSelector selector(mv.mesh());
    // Reset of TriangleSelector is done inside TriangleSelector's constructor, so we don't need it to perform it again in deserialize().
    selector.deserialize(m_data, false);
    return selector.get_facets(type);
}

// BBS
void FacetsAnnotation::get_facets(const ModelVolume& mv, std::vector<indexed_triangle_set>& facets_per_type) const
{
    TriangleSelector selector(mv.mesh());
    selector.deserialize(m_data, false);
    selector.get_facets(facets_per_type);
}

void FacetsAnnotation::set_enforcer_block_type_limit(const ModelVolume&  mv,
                                                     EnforcerBlockerType max_type,
                                                     EnforcerBlockerType to_delete_filament,
                                                     EnforcerBlockerType replace_filament)
{
    TriangleSelector selector(mv.mesh());
    selector.deserialize(m_data, false, max_type, to_delete_filament, replace_filament);
    this->set(selector);
}

void FacetsAnnotation::remap_enforcer_block_types(const ModelVolume& mv,
                                                  EnforcerBlockerType max_type,
                                                  const EnforcerBlockerStateMap &state_map)
{
    TriangleSelector selector(mv.mesh());
    selector.deserialize(m_data, false, max_type, EnforcerBlockerType::NONE, EnforcerBlockerType::NONE, &state_map);
    this->set(selector);
}

indexed_triangle_set FacetsAnnotation::get_facets_strict(const ModelVolume& mv, EnforcerBlockerType type) const
{
    TriangleSelector selector(mv.mesh());
    // Reset of TriangleSelector is done inside TriangleSelector's constructor, so we don't need it to perform it again in deserialize().
    selector.deserialize(m_data, false);
    return selector.get_facets_strict(type);
}

bool FacetsAnnotation::has_facets(const ModelVolume& mv, EnforcerBlockerType type) const
{
    return TriangleSelector::has_facets(m_data, type);
}

bool FacetsAnnotation::set(const TriangleSelector& selector)
{
    TriangleSelector::TriangleSplittingData sel_map = selector.serialize();
    if (sel_map != m_data) {
        m_data = std::move(sel_map);
        this->touch();
        return true;
    }
    return false;
}

void FacetsAnnotation::reset()
{
    m_data.triangles_to_split.clear();
    m_data.bitstream.clear();
    this->touch();
}

// Following function takes data from a triangle and encodes it as string
// of hexadecimal numbers (one digit per triangle). Used for 3MF export,
// changing it may break backwards compatibility !!!!!
std::string FacetsAnnotation::get_triangle_as_string(int triangle_idx) const
{
    std::string out;

    auto triangle_it = std::lower_bound(m_data.triangles_to_split.begin(), m_data.triangles_to_split.end(), triangle_idx, [](const TriangleSelector::TriangleBitStreamMapping &l, const int r) { return l.triangle_idx < r; });
    if (triangle_it != m_data.triangles_to_split.end() && triangle_it->triangle_idx == triangle_idx) {
        int offset = triangle_it->bitstream_start_idx;
        int end    = ++ triangle_it == m_data.triangles_to_split.end() ? int(m_data.bitstream.size()) : triangle_it->bitstream_start_idx;
        while (offset < end) {
            int next_code = 0;
            for (int i=3; i>=0; --i) {
                next_code = next_code << 1;
                next_code |= int(m_data.bitstream[offset + i]);
            }
            offset += 4;

            assert(next_code >=0 && next_code <= 15);
            char digit = next_code < 10 ? next_code + '0' : (next_code-10)+'A';
            out.insert(out.begin(), digit);
        }
    }
    return out;
}

// Recover triangle splitting & state from string of hexadecimal values previously
// generated by get_triangle_as_string. Used to load from 3MF.
void FacetsAnnotation::set_triangle_from_string(int triangle_id, const std::string& str)
{
    assert(! str.empty());
    assert(m_data.triangles_to_split.empty() || m_data.triangles_to_split.back().triangle_idx < triangle_id);

    auto hex_nibble = [](char ch, int &dec) -> bool {
        if (ch >= '0' && ch <= '9') {
            dec = int(ch - '0');
            return true;
        }
        if (ch >= 'A' && ch <= 'F') {
            dec = 10 + int(ch - 'A');
            return true;
        }
        if (ch >= 'a' && ch <= 'f') {
            dec = 10 + int(ch - 'a');
            return true;
        }
        return false;
    };

    for (char ch : str) {
        int dec = 0;
        if (!hex_nibble(ch, dec)) {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": dropping paint data of triangle " << triangle_id
                                      << " with non-hex character";
            return;
        }
    }

    m_data.triangles_to_split.emplace_back(triangle_id, int(m_data.bitstream.size()));

    const size_t bitstream_start_idx = m_data.bitstream.size();
    for (auto it = str.crbegin(); it != str.crend(); ++it) {
        int dec = 0;
        const bool decoded = hex_nibble(*it, dec);
        assert(decoded);
        (void) decoded;

        // Convert to binary and append into code.
        for (int i = 0; i < 4; ++i)
            m_data.bitstream.insert(m_data.bitstream.end(), bool(dec & (1 << i)));
    }

    if (!m_data.update_used_states(bitstream_start_idx)) {
        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": dropping malformed paint data of triangle " << triangle_id;
        m_data.bitstream.resize(bitstream_start_idx);
        m_data.triangles_to_split.pop_back();
    }
}

bool FacetsAnnotation::equals(const FacetsAnnotation &other) const
{
    const auto& data = other.get_data();
    return (m_data == data);
}

// Test whether the two models contain the same number of ModelObjects with the same set of IDs
// ordered in the same order. In that case it is not necessary to kill the background processing.
bool model_object_list_equal(const Model &model_old, const Model &model_new)
{
    if (model_old.objects.size() != model_new.objects.size())
        return false;
    for (size_t i = 0; i < model_old.objects.size(); ++ i)
        if (model_old.objects[i]->id() != model_new.objects[i]->id())
            return false;
    return true;
}

// Test whether the new model is just an extension of the old model (new objects were added
// to the end of the original list. In that case it is not necessary to kill the background processing.
bool model_object_list_extended(const Model &model_old, const Model &model_new)
{
    if (model_old.objects.size() >= model_new.objects.size())
        return false;
    for (size_t i = 0; i < model_old.objects.size(); ++ i)
        if (model_old.objects[i]->id() != model_new.objects[i]->id())
            return false;
    return true;
}

template<typename TypeFilterFn>
bool model_volume_list_changed(const ModelObject &model_object_old, const ModelObject &model_object_new, TypeFilterFn type_filter)
{
    size_t i_old, i_new;
    for (i_old = 0, i_new = 0; i_old < model_object_old.volumes.size() && i_new < model_object_new.volumes.size();) {
        const ModelVolume &mv_old = *model_object_old.volumes[i_old];
        const ModelVolume &mv_new = *model_object_new.volumes[i_new];
        if (! type_filter(mv_old.type())) {
            ++ i_old;
            continue;
        }
        if (! type_filter(mv_new.type())) {
            ++ i_new;
            continue;
        }
        if (mv_old.type() != mv_new.type() || mv_old.id() != mv_new.id())
            return true;
        //FIXME test for the content of the mesh!
        if (! mv_old.get_matrix().isApprox(mv_new.get_matrix()))
            return true;
        ++ i_old;
        ++ i_new;
    }
    for (; i_old < model_object_old.volumes.size(); ++ i_old) {
        const ModelVolume &mv_old = *model_object_old.volumes[i_old];
        if (type_filter(mv_old.type()))
            // ModelVolume was deleted.
            return true;
    }
    for (; i_new < model_object_new.volumes.size(); ++ i_new) {
        const ModelVolume &mv_new = *model_object_new.volumes[i_new];
        if (type_filter(mv_new.type()))
            // ModelVolume was added.
            return true;
    }
    return false;
}

bool model_volume_list_changed(const ModelObject &model_object_old, const ModelObject &model_object_new, const ModelVolumeType type)
{
    return model_volume_list_changed(model_object_old, model_object_new, [type](const ModelVolumeType t) { return t == type; });
}

bool model_volume_list_changed(const ModelObject &model_object_old, const ModelObject &model_object_new, const std::initializer_list<ModelVolumeType> &types)
{
    return model_volume_list_changed(model_object_old, model_object_new, [&types](const ModelVolumeType t) {
        return std::find(types.begin(), types.end(), t) != types.end();
    });
}

template< typename TypeFilterFn, typename CompareFn>
bool model_property_changed(const ModelObject &model_object_old, const ModelObject &model_object_new, TypeFilterFn type_filter, CompareFn compare)
{
    assert(! model_volume_list_changed(model_object_old, model_object_new, type_filter));
    size_t i_old, i_new;
    for (i_old = 0, i_new = 0; i_old < model_object_old.volumes.size() && i_new < model_object_new.volumes.size();) {
        const ModelVolume &mv_old = *model_object_old.volumes[i_old];
        const ModelVolume &mv_new = *model_object_new.volumes[i_new];
        if (! type_filter(mv_old.type())) {
            ++ i_old;
            continue;
        }
        if (! type_filter(mv_new.type())) {
            ++ i_new;
            continue;
        }
        assert(mv_old.type() == mv_new.type() && mv_old.id() == mv_new.id());
        if (! compare(mv_old, mv_new))
            return true;
        ++ i_old;
        ++ i_new;
    }
    return false;
}

bool model_custom_supports_data_changed(const ModelObject& mo, const ModelObject& mo_new)
{
    return model_property_changed(mo, mo_new,
        [](const ModelVolumeType t) { return t == ModelVolumeType::MODEL_PART; },
        [](const ModelVolume &mv_old, const ModelVolume &mv_new){ return mv_old.supported_facets.timestamp_matches(mv_new.supported_facets); });
}

bool model_support_group_data_changed(const ModelObject& mo, const ModelObject& mo_new)
{
    // Compare the serialised values pairwise over MODEL_PART volumes: cheap, and it treats an
    // added, removed or edited key the same way. Runs before model_volume_list_copy_configs
    // copies the new configs over, so both sides are still available.
    static const std::vector<std::string> keys = []() {
        std::vector<std::string> k = Slic3r::part_support_keys();
        k.emplace_back("support_group");
        return k;
    }();
    // Modifier support groups: a modifier's label and values decide a group too (an unlabelled
    // modifier's values are compared as well - cheap, and a re-run of the support step over
    // inert keys changes nothing).
    return model_property_changed(mo, mo_new,
        [](const ModelVolumeType t) { return t == ModelVolumeType::MODEL_PART || t == ModelVolumeType::PARAMETER_MODIFIER; },
        [](const ModelVolume &mv_old, const ModelVolume &mv_new) {
            for (const std::string &key : keys) {
                const ConfigOption *a = mv_old.config.option(key);
                const ConfigOption *b = mv_new.config.option(key);
                if ((a == nullptr) != (b == nullptr))
                    return false;
                if (a != nullptr && a->serialize() != b->serialize())
                    return false;
            }
            return true;
        });
}

bool model_support_group_zero_gap_changed(const ModelObject& mo, const ModelObject& mo_new)
{
    auto zero_gap = [](const ModelVolume &mv) {
        const auto *label = dynamic_cast<const ConfigOptionString*>(mv.config.option("support_group"));
        const ConfigOption *gap = mv.config.option("support_top_z_distance");
        return label != nullptr && ! label->value.empty() && gap != nullptr && gap->getFloat() < EPSILON;
    };
    return model_property_changed(mo, mo_new,
        [](const ModelVolumeType t) { return t == ModelVolumeType::PARAMETER_MODIFIER; },
        [&zero_gap](const ModelVolume &mv_old, const ModelVolume &mv_new) { return zero_gap(mv_old) == zero_gap(mv_new); });
}

bool model_custom_seam_data_changed(const ModelObject& mo, const ModelObject& mo_new)
{
    return model_property_changed(mo, mo_new,
        [](const ModelVolumeType t) { return t == ModelVolumeType::MODEL_PART; },
        [](const ModelVolume &mv_old, const ModelVolume &mv_new){ return mv_old.seam_facets.timestamp_matches(mv_new.seam_facets); });
}

bool model_precise_seam_config_changed(const ModelObject &mo, const ModelObject &mo_new)
{
    // Assumes the Precise Seam volume list is synchronized (ids, types, transforms, order).
    // Config-only invalidation is future-proofing: PreciseSeam does not read helper config yet.
    return model_property_changed(mo, mo_new,
        [](const ModelVolumeType t) { return is_precise_seam(t); },
        [](const ModelVolume &mv_old, const ModelVolume &mv_new) { return mv_old.config.timestamp_matches(mv_new.config); });
}

bool model_mmu_segmentation_data_changed(const ModelObject& mo, const ModelObject& mo_new)
{
    return model_property_changed(mo, mo_new,
        [](const ModelVolumeType t) { return t == ModelVolumeType::MODEL_PART; },
        [](const ModelVolume &mv_old, const ModelVolume &mv_new){ return mv_old.mmu_segmentation_facets.timestamp_matches(mv_new.mmu_segmentation_facets); });
}

bool model_fuzzy_skin_data_changed(const ModelObject &mo, const ModelObject &mo_new)
{
    return model_property_changed(mo, mo_new,
        [](const ModelVolumeType t) { return t == ModelVolumeType::MODEL_PART; },
        [](const ModelVolume &mv_old, const ModelVolume &mv_new){ return mv_old.fuzzy_skin_facets.timestamp_matches(mv_new.fuzzy_skin_facets); });
}

bool model_inset_data_changed(const ModelObject &mo, const ModelObject &mo_new)
{
    return model_property_changed(mo, mo_new,
        [](const ModelVolumeType t) { return t == ModelVolumeType::MODEL_PART; },
        [](const ModelVolume &mv_old, const ModelVolume &mv_new){ return mv_old.inset_facets.timestamp_matches(mv_new.inset_facets); });
}

bool model_open_top_data_changed(const ModelObject &mo, const ModelObject &mo_new)
{
    return model_property_changed(mo, mo_new,
        [](const ModelVolumeType t) { return t == ModelVolumeType::MODEL_PART; },
        [](const ModelVolume &mv_old, const ModelVolume &mv_new){ return mv_old.open_top_facets.timestamp_matches(mv_new.open_top_facets); });
}

bool model_brim_points_data_changed(const ModelObject& mo, const ModelObject& mo_new)
{
    if (mo.brim_points.size() != mo_new.brim_points.size())
        return true;
    for (size_t i = 0; i < mo.brim_points.size(); ++i) {
        if (mo.brim_points[i] != mo_new.brim_points[i])
            return true;
    }
    return false;
}

bool model_has_multi_part_objects(const Model &model)
{
    for (const ModelObject *model_object : model.objects)
    	if (model_object->volumes.size() != 1 || ! model_object->volumes.front()->is_model_part())
    		return true;
    return false;
}

bool model_has_advanced_features(const Model &model)
{
	auto config_is_advanced = [](const ModelConfig &config) {
        return ! (config.empty() || (config.size() == 1 && config.cbegin()->first == "extruder"));
	};
    for (const ModelObject *model_object : model.objects) {
        // Is there more than one instance or advanced config data?
        if (model_object->instances.size() > 1 || config_is_advanced(model_object->config))
        	return true;
        // Is there any modifier or advanced config data?
        for (const ModelVolume* model_volume : model_object->volumes)
            if (! model_volume->is_model_part() || config_is_advanced(model_volume->config))
            	return true;
    }
    return false;
}

// Orca #14591: a project may store only the bare filename of a source (the default), while the file read
// back from disk carries its full path (or the reverse), so compare the exact path first and then the
// filename alone, case-insensitively.
static bool same_reload_source(const std::string &new_input_file, const std::string &old_input_file)
{
    return new_input_file == old_input_file ||
           boost::algorithm::iequals(boost::filesystem::path(new_input_file).filename().string(),
                                     boost::filesystem::path(old_input_file).filename().string());
}

std::pair<int, int> find_reload_from_disk_match(const Model &new_model, const ModelVolume &old_volume,
                                                bool file_matches_source, bool file_named_like_volume)
{
    // The volume at the indices the old volume remembers, when it still comes from the same file.
    int source_object = -1, source_volume = -1;
    if (file_matches_source) {
        const int o = old_volume.source.object_idx, v = old_volume.source.volume_idx;
        if (o >= 0 && o < int(new_model.objects.size()) && v >= 0 && v < int(new_model.objects[o]->volumes.size()) &&
            same_reload_source(new_model.objects[o]->volumes[v]->source.input_file, old_volume.source.input_file)) {
            source_object = o;
            source_volume = v;
        }
    }
    // Trust the remembered indices only while they still point at a volume of that name.
    if (source_object >= 0 && (old_volume.name.empty() || new_model.objects[source_object]->volumes[source_volume]->name == old_volume.name))
        return {source_object, source_volume};

    if ((file_matches_source || file_named_like_volume) && !old_volume.name.empty()) {
        for (int o = 0; o < int(new_model.objects.size()); ++o) {
            const ModelObject *obj = new_model.objects[o];
            for (int v = 0; v < int(obj->volumes.size()); ++v)
                if (obj->volumes[v]->name == old_volume.name)
                    return {o, v};
            // A STEP model loaded as one volume: the object carries the name.
            if (obj->name == old_volume.name)
                return {o, -1};
        }
    }
    // Nothing of that name: the volume was renamed, so the remembered indices are all there is.
    return {source_object, source_volume};
}

#ifndef NDEBUG
// Verify whether the IDs of Model / ModelObject / ModelVolume / ModelInstance / ModelMaterial are valid and unique.
void check_model_ids_validity(const Model &model)
{
    std::set<ObjectID> ids;
    auto check = [&ids](ObjectID id) {
        assert(id.valid());
        assert(ids.find(id) == ids.end());
        ids.insert(id);
    };
    for (const ModelObject *model_object : model.objects) {
        check(model_object->id());
        check(model_object->config.id());
        for (const ModelVolume *model_volume : model_object->volumes) {
            check(model_volume->id());
	        check(model_volume->config.id());
        }
        for (const ModelInstance *model_instance : model_object->instances)
            check(model_instance->id());
    }
    for (const auto& mm : model.materials) {
        check(mm.second->id());
        check(mm.second->config.id());
    }
}

void check_model_ids_equal(const Model &model1, const Model &model2)
{
    // Verify whether the IDs of model1 and model match.
    assert(model1.objects.size() == model2.objects.size());
    for (size_t idx_model = 0; idx_model < model2.objects.size(); ++ idx_model) {
        const ModelObject &model_object1 = *model1.objects[idx_model];
        const ModelObject &model_object2 = *  model2.objects[idx_model];
        assert(model_object1.id() == model_object2.id());
        assert(model_object1.config.id() == model_object2.config.id());
        assert(model_object1.volumes.size() == model_object2.volumes.size());
        assert(model_object1.instances.size() == model_object2.instances.size());
        for (size_t i = 0; i < model_object1.volumes.size(); ++ i) {
            assert(model_object1.volumes[i]->id() == model_object2.volumes[i]->id());
        	assert(model_object1.volumes[i]->config.id() == model_object2.volumes[i]->config.id());
        }
        for (size_t i = 0; i < model_object1.instances.size(); ++ i)
            assert(model_object1.instances[i]->id() == model_object2.instances[i]->id());
    }
    assert(model1.materials.size() == model2.materials.size());
    {
        auto it1 = model1.materials.begin();
        auto it2 = model2.materials.begin();
        for (; it1 != model1.materials.end(); ++ it1, ++ it2) {
            assert(it1->first == it2->first); // compare keys
            assert(it1->second->id() == it2->second->id());
        	assert(it1->second->config.id() == it2->second->config.id());
        }
    }
}

#endif /* NDEBUG */

bool hoist_sole_part_feature_filaments(ModelObject &object, int max_physical_filament)
{
    if (object.volumes.size() != 1 || ! object.volumes.front()->is_model_part())
        return false;
    ModelVolume  &part           = *object.volumes.front();
    const auto   *part_extruder  = part.config.get().option<ConfigOptionInt>("extruder");
    const bool    sets_extruder  = part_extruder != nullptr && part_extruder->value != 0;
    bool          changed        = false;
    for (const char *key : { "wall_filament", "outer_wall_filament", "sparse_infill_filament", "solid_infill_filament",
                             "top_surface_filament", "bottom_surface_filament", "ironing_filament" }) {
        const ConfigOption *opt = part.config.get().option(key);
        if (opt == nullptr)
            continue;
        // A mixed or image row id stays: the image fill tool keeps its binding on the part.
        if (opt->getInt() > max_physical_filament)
            continue;
        // Wall / sparse / solid infill filament 0 is "default": below a part "extruder" it drops the object's
        // choice (keep_object_feature_filaments), otherwise slicing ignores it and the object's value prints.
        const std::string k(key);
        const bool ignored_default = opt->getInt() == 0 && ! sets_extruder &&
            (k == "wall_filament" || k == "sparse_infill_filament" || k == "solid_infill_filament");
        if (! ignored_default)
            object.config.set_key_value(key, opt->clone());
        part.config.erase(key);
        changed = true;
    }
    return changed;
}

}

#if 0
CEREAL_REGISTER_TYPE(Slic3r::ModelObject)
CEREAL_REGISTER_TYPE(Slic3r::ModelVolume)
CEREAL_REGISTER_TYPE(Slic3r::ModelInstance)
CEREAL_REGISTER_TYPE(Slic3r::Model)

CEREAL_REGISTER_POLYMORPHIC_RELATION(Slic3r::ObjectBase, Slic3r::ModelObject)
CEREAL_REGISTER_POLYMORPHIC_RELATION(Slic3r::ObjectBase, Slic3r::ModelVolume)
CEREAL_REGISTER_POLYMORPHIC_RELATION(Slic3r::ObjectBase, Slic3r::ModelInstance)
CEREAL_REGISTER_POLYMORPHIC_RELATION(Slic3r::ObjectBase, Slic3r::Model)
#endif
