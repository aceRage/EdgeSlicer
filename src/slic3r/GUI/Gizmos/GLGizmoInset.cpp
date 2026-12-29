#include "GLGizmoInset.hpp"

#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PaintedInset.hpp"
#include "libslic3r/PaintedInsetGhost.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/ResinWells.hpp"
#include "libslic3r/Tesselate.hpp"

#include "slic3r/GUI/3DScene.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GLShader.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_Colors.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/ImGuiWrapper.hpp"
#include "slic3r/GUI/Jobs/InsetPermanentJob.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/format.hpp"
#include "slic3r/Utils/UndoRedo.hpp"

#include <glad/gl.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace Slic3r::GUI {

// On unless it was turned off.
static const char *SHOW_RESULT_KEY = "inset_show_result";
// While a stroke is being painted the ghost follows it only if it is made this fast. Else the paint is shown until the stroke ends.
static constexpr double GHOST_WHILE_PAINTING_MS = 30.;
// The walls are drawn this far inside the pocket, mm. (An offset in depth that is enough for a wall seen at a flat angle pulls one
// that is seen from its edge through the face in front of it.)
static constexpr double WALL_SHIFT = 0.01;

void GLGizmoInset::GhostView::clear()
{
    parts.clear();
    for (GLModel &cut : cuts)
        cut.reset();
    cut_known = false;
}

void GLGizmoInset::on_shutdown()
{
    m_parent.use_slope(false);
    m_parent.toggle_model_objects_visibility(true);
    m_ghost.clear();
}

std::string GLGizmoInset::on_get_name() const
{
    return _u8L("Inset");
}

std::string GLGizmoInset::get_toolbar_tooltip() const
{
    return _u8L("Inset: paint an area to sink it into the part.");
}

bool GLGizmoInset::on_init()
{
    m_shortcut_key = 0;

    // FIXME: maybe should be using GUI::shortkey_ctrl_prefix() or equivalent?
    const wxString ctrl  = _L("Ctrl+");
    // FIXME: maybe should be using GUI::shortkey_alt_prefix() or equivalent?
    const wxString alt   = _L("Alt+");
    const wxString shift = _L("Shift+");

    m_desc["clipping_of_view_caption"]  = alt + _L("Mouse wheel");
    m_desc["clipping_of_view"]          = _L("Section view");
    m_desc["reset_direction"]           = _L("Reset direction");
    m_desc["cursor_size_caption"]       = ctrl + _L("Mouse wheel");
    m_desc["cursor_size"]               = _L("Brush size");
    m_desc["cursor_type"]               = _L("Brush shape") ;
    m_desc["add_inset_caption"]    = _L("Left mouse button");
    m_desc["add_inset"]            = _L("Add inset");
    m_desc["remove_inset_caption"] = shift + _L("Left mouse button");
    m_desc["remove_inset"]         = _L("Remove inset");
    m_desc["remove_all"]                = _L("Erase all painting");
    m_desc["apply"]                     = _L("Apply Inset");
    m_desc["circle"]                    = _L("Circle");
    m_desc["sphere"]                    = _L("Sphere");
    m_desc["pointer"]                   = _L("Triangles");
    m_desc["tool_type"]                 = _L("Tool type");
    m_desc["tool_brush"]                = _L("Brush");
    m_desc["tool_smart_fill"]           = _L("Smart fill");
    m_desc["smart_fill_angle_caption"]  = ctrl + _L("Mouse wheel");
    m_desc["smart_fill_angle"]          = _L("Smart fill angle");
    // TRN Inset tool: adds a second, third or fourth depth to paint with.
    m_desc["add_depth"]                 = _L("Add depth");
    // TRN Inset tool: tick box, shows the painted areas sunk into the part.
    m_desc["show_result"]               = _L("Show result");
    // TRN Inset tool: tick box, sets "Resin wells" of the object to "Seal recesses".
    m_desc["seal"]                      = _L("Seal for resin");

    m_show_result = wxGetApp().app_config->get(SHOW_RESULT_KEY).empty() || wxGetApp().app_config->get_bool(SHOW_RESULT_KEY);

    return true;
}

GLGizmoInset::GLGizmoInset(GLCanvas3D& parent, const std::string& icon_filename, unsigned int sprite_id)
    : GLGizmoPainterBase(parent, icon_filename, sprite_id), m_current_tool(ImGui::CircleButtonIcon)
{
}

void GLGizmoInset::render_painter_gizmo()
{
    const Selection &selection = m_parent.get_selection();

    glsafe(::glEnable(GL_BLEND));
    glsafe(::glEnable(GL_DEPTH_TEST));

    const bool ghost = update_ghost();
    for (auto &selector : m_triangle_selectors)
        static_cast<TriangleSelectorPatch *>(selector.get())->set_hide_painted(ghost);
    render_triangles(selection);
    if (ghost)
        render_ghost();
    m_c->object_clipper()->render_cut();
    m_c->instances_hider()->render_cut();
    if (ghost)
        render_ghost_cut();
    render_cursor();

    glsafe(::glDisable(GL_BLEND));
}

void GLGizmoInset::show_tooltip_information(float caption_max, float x, float y)
{
    ImTextureID normal_id = m_parent.get_gizmos_manager().get_icon_texture_id(GLGizmosManager::MENU_ICON_NAME::IC_TOOLBAR_TOOLTIP);
    ImTextureID hover_id  = m_parent.get_gizmos_manager().get_icon_texture_id(GLGizmosManager::MENU_ICON_NAME::IC_TOOLBAR_TOOLTIP_HOVER);

    caption_max += m_imgui->calc_text_size(std::string_view{": "}).x + 15.f;

    float  scale       = m_parent.get_scale();
    ImVec2 button_size = ImVec2(25 * scale, 25 * scale); // ORCA: Use exact resolution will prevent blur on icon
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {0, 0}); // ORCA: Dont add padding
    ImGui::ImageButton3(normal_id, hover_id, button_size);

    if (ImGui::IsItemHovered()) {
        ImGui::BeginTooltip2(ImVec2(x, y));
        auto draw_text_with_caption = [this, &caption_max](const wxString& caption, const wxString& text) {
            m_imgui->text_colored(ImGuiWrapper::COL_ACTIVE, caption);
            ImGui::SameLine(caption_max);
            m_imgui->text_colored(ImGuiWrapper::COL_WINDOW_BG, text);
        };

        std::vector<std::string> tip_items;
        switch (m_tool_type) {
            case ToolType::BRUSH:
                if (m_cursor_type == TriangleSelector::POINTER) {
                    tip_items = {"add_inset", "remove_inset", "clipping_of_view"};
                } else {
                    tip_items = {"add_inset", "remove_inset", "cursor_size", "clipping_of_view"};
                }
                break;
            case ToolType::SMART_FILL:
                tip_items = {"add_inset", "remove_inset", "smart_fill_angle", "clipping_of_view"};
                break;
            default:
                break;
        }
        for (const auto &t : tip_items) draw_text_with_caption(m_desc.at(t + "_caption") + ": ", m_desc.at(t));
        ImGui::EndTooltip();
    }
    ImGui::PopStyleVar(2);
}

void GLGizmoInset::set_object_option(ModelObject &mo, const std::string &key, ConfigOption *value, bool undo_step)
{
    if (undo_step)
        wxGetApp().plater()->take_snapshot(_u8L("Change inset"), UndoRedo::SnapshotType::GizmoAction);
    mo.config.set_key_value(key, value);
    m_parent.post_event(SimpleEvent(EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS));
    m_parent.set_as_dirty();
}

// What the object is sliced with: its own value, else the process preset's.
static const DynamicPrintConfig &config_with(const ModelObject &mo, const std::string &key)
{
    return mo.config.has(key) ? mo.config.get() : wxGetApp().preset_bundle->prints.get_edited_preset().config;
}

// Of the setting of a slot: 0 when it is not set.
static double own_depth(const ModelObject &mo, int slot)
{
    const char *key = PaintedInset::depth_key(slot);
    return config_with(mo, key).opt_float(key);
}

double GLGizmoInset::slot_depth(const ModelObject &mo, int slot) const { return PaintedInset::depth_of_slot(own_depth(mo, slot), own_depth(mo, 1)); }

bool GLGizmoInset::slot_painted(int slot) const
{
    std::vector<size_t> revisions;
    for (const auto &selector : m_triangle_selectors)
        revisions.push_back(selector->paint_revision());
    if (revisions != m_slot_painted_revisions) {
        for (int s = 1; s <= PaintedInset::MAX_SLOTS; ++s)
            m_slot_painted[size_t(s)] = std::any_of(m_triangle_selectors.begin(), m_triangle_selectors.end(), [s](const auto &selector) {
                return static_cast<const TriangleSelector &>(*selector).has_facets(EnforcerBlockerType(s));
            });
        m_slot_painted_revisions = std::move(revisions);
    }
    return m_slot_painted[size_t(slot)];
}

bool GLGizmoInset::slot_in_use(const ModelObject &mo, int slot) const { return slot == 1 || own_depth(mo, slot) > 0. || slot_painted(slot); }

bool GLGizmoInset::on_number_key_down(int number)
{
    const ModelObject *mo = m_c->selection_info()->model_object();
    if (mo == nullptr || number < 1 || number > PaintedInset::MAX_SLOTS || !slot_in_use(*mo, number))
        return false;
    m_slot = number;
    m_parent.set_as_dirty();
    return true;
}

ColorRGBA GLGizmoInset::get_cursor_sphere_left_button_color() const
{
    ColorRGBA color = ui_colors().inset_slots[size_t(m_slot - 1)];
    color.a(0.25f);
    return color;
}

void GLGizmoInset::add_slot(ModelObject &mo)
{
    double deepest = 0.;
    int    added   = 0;
    for (int slot = 1; slot <= PaintedInset::MAX_SLOTS; ++slot)
        if (slot_in_use(mo, slot))
            deepest = std::max(deepest, slot_depth(mo, slot));
        else if (added == 0)
            added = slot;
    if (added == 0)
        return;
    const double depth = std::min(deepest + 0.6, double(print_config_def.get("inset_depth")->max));
    set_object_option(mo, PaintedInset::depth_key(added), new ConfigOptionFloat(std::round(depth * 100.) / 100.), true);
    m_slot = added;
}

void GLGizmoInset::remove_slot(ModelObject &mo, int slot)
{
    const std::string key = PaintedInset::depth_key(slot);
    if (wxGetApp().preset_bundle->prints.get_edited_preset().config.opt_float(key) > 0.)
        // Set in the print profile: off for this object.
        set_object_option(mo, key, new ConfigOptionFloat(0.), true);
    else {
        wxGetApp().plater()->take_snapshot(_u8L("Change inset"), UndoRedo::SnapshotType::GizmoAction);
        mo.config.erase(key);
        m_parent.post_event(SimpleEvent(EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS));
        m_parent.set_as_dirty();
    }
}

void GLGizmoInset::store_depth(ModelObject &mo, int slot, bool undo_step)
{
    const ConfigOptionDef *def   = print_config_def.get("inset_depth");
    // Two decimals, as the field shows.
    const double           depth = std::round(std::clamp(double(m_depth), double(def->min), double(def->max)) * 100.) / 100.;
    if (std::abs(depth - own_depth(mo, slot)) > EPSILON)
        set_object_option(mo, PaintedInset::depth_key(slot), new ConfigOptionFloat(depth), undo_step);
}

double GLGizmoInset::level_depth(const ModelObject &mo, double depth) const
{
    if (!mo.layer_height_profile.empty() || !mo.layer_config_ranges.empty())
        return depth;
    const PaintedInset::Depth printed = PaintedInset::round_depth(depth, config_with(mo, "layer_height").opt_float("layer_height"));
    return printed.layers > 0 ? printed.mm : depth;
}

bool GLGizmoInset::update_ghost()
{
    const ModelObject *mo = m_c->selection_info()->model_object();
    if (!m_show_result || mo == nullptr || m_parent.get_canvas_type() == GLCanvas3D::CanvasAssembleView) {
        m_ghost.clear();
        return false;
    }

    // Of each part, what the ghost has to be made from now.
    std::vector<const ModelVolume *>         volumes;
    std::vector<PaintedInset::Ghost::Key>    keys;
    std::vector<PaintedInset::Ghost::Change> changes;
    PaintedInset::Ghost::SlotDepths depths;
    for (int slot = 1; slot <= PaintedInset::MAX_SLOTS; ++slot) {
        const double depth       = slot_depth(*mo, slot);
        depths[size_t(slot - 1)] = { level_depth(*mo, depth), depth };
    }
    const Transform3d instance = mo->instances[m_parent.get_selection().get_instance_idx()]->get_transformation().get_matrix();
    for (const ModelVolume *mv : mo->volumes)
        if (mv->is_model_part() && volumes.size() < m_triangle_selectors.size()) {
            const size_t i = volumes.size();
            keys.push_back({ m_triangle_selectors[i]->paint_revision(), instance * mv->get_matrix(), depths });
            const GhostView::Part *part = i < m_ghost.parts.size() ? m_ghost.parts[i].get() : nullptr;
            changes.push_back(part != nullptr ? PaintedInset::Ghost::change(part->key, keys.back()) : PaintedInset::Ghost::Change::Paint);
            if (part != nullptr && changes.back() == PaintedInset::Ghost::Change::Paint && is_painting() && part->build_ms > GHOST_WHILE_PAINTING_MS)
                return false;
            volumes.push_back(mv);
        }

    m_ghost.cut_known &= m_ghost.parts.size() == volumes.size();
    while (m_ghost.parts.size() < volumes.size())
        m_ghost.parts.push_back(std::make_unique<GhostView::Part>());
    m_ghost.parts.resize(volumes.size());
    bool any = false;
    for (size_t i = 0; i < volumes.size(); ++i) {
        GhostView::Part &part = *m_ghost.parts[i];
        if (changes[i] != PaintedInset::Ghost::Change::None) {
            const auto start = std::chrono::steady_clock::now();
            const bool anew  = changes[i] == PaintedInset::Ghost::Change::Paint;
            if (anew) {
                part.ghost.clear();
                part.ghost.add(*m_triangle_selectors[i], volumes[i]->mesh().its, keys[i].trafo);
            }
            part.ghost.set_depth(depths);
            part.key          = keys[i];
            m_ghost.cut_known = false;
            upload_ghost(part);
            if (anew)
                part.build_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        }
        any |= !part.ghost.empty();
    }
    return any;
}

void GLGizmoInset::upload_ghost(GhostView::Part &part)
{
    part.model.reset();
    const PaintedInset::Ghost &ghost = part.ghost;
    if (ghost.empty())
        return;
    GLModel::Geometry data;
    data.format = { GLModel::Geometry::EPrimitiveType::Triangles, GLModel::Geometry::EVertexLayout::P3 };
    size_t count = 0, count_walls = 0;
    for (int slot = 1; slot <= PaintedInset::MAX_SLOTS; ++slot) {
        count += ghost.floor(slot).size() + ghost.undersides(slot).size();
        count_walls += ghost.walls(slot).size();
    }
    for (const PaintedInset::Ghost::Steps &steps : ghost.steps())
        count += steps.triangles.size();
    data.reserve_vertices(ghost.points().size() + 3 * count_walls);
    data.reserve_indices(3 * (count + count_walls));
    for (const Vec3d &p : ghost.points())
        data.add_vertex(Vec3f(p.cast<float>()));
    const auto add = [&data](const PaintedInset::Ghost::Triangles &triangles) {
        for (const std::array<int, 3> &t : triangles)
            data.add_triangle(unsigned(t[0]), unsigned(t[1]), unsigned(t[2]));
    };
    unsigned   next      = unsigned(ghost.points().size());
    const auto add_walls = [&data, &ghost, &next](const PaintedInset::Ghost::Triangles &triangles) {
        for (const std::array<int, 3> &t : triangles) {
            const Vec3d &a = ghost.points()[size_t(t[0])], &b = ghost.points()[size_t(t[1])], &c = ghost.points()[size_t(t[2])];
            const Vec3d  shift = WALL_SHIFT * (b - a).cross(c - a).normalized();
            for (const Vec3d *p : { &a, &b, &c })
                data.add_vertex(Vec3f((*p + shift).cast<float>()));
            data.add_triangle(next, next + 1, next + 2);
            next += 3;
        }
    };
    // As render_ghost() draws them.
    for (int slot = 1; slot <= PaintedInset::MAX_SLOTS; ++slot) {
        add(ghost.floor(slot));
        add_walls(ghost.walls(slot));
        add(ghost.undersides(slot));
    }
    for (const PaintedInset::Ghost::Steps &steps : ghost.steps())
        add(steps.triangles);
    part.model.init_from(std::move(data));
}

void GLGizmoInset::render_ghost()
{
    GLShaderProgram *shader = wxGetApp().get_shader("mm_gouraud");
    if (shader == nullptr)
        return;
    shader->start_using();

    const ClippingPlaneDataWrapper clp_data    = this->get_clipping_plane_data();
    const Camera                  &camera      = wxGetApp().plater()->get_camera();
    const Transform3d             &view_matrix = camera.get_view_matrix();
    shader->set_uniform("clipping_plane", clp_data.clp_dataf);
    shader->set_uniform("z_range", clp_data.z_range);
    shader->set_uniform("view_model_matrix", view_matrix);
    shader->set_uniform("projection_matrix", camera.get_projection_matrix());
    shader->set_uniform("view_normal_matrix", Matrix3d(view_matrix.matrix().block<3, 3>(0, 0)));
    shader->set_uniform("volume_world_matrix", Transform3d(Transform3d::Identity()));
    shader->set_uniform("volume_mirrored", false);
    shader->set_uniform("slope.actived", false);
    shader->set_uniform("show_wireframe", false);

    // Where the paint ends at an edge of the part, a wall lies in the face next to it. It shows from inside the pocket only, and there
    // it is a hair in front of that face (WALL_SHIFT).
    glsafe(::glEnable(GL_CULL_FACE));
    for (const std::unique_ptr<GhostView::Part> &part : m_ghost.parts) {
        if (part->ghost.empty())
            continue;
        size_t     first = 0;
        // The walls are the darkest, so the edge of the pocket shows from straight above too. Undersides stay as painted.
        const auto draw  = [&](const PaintedInset::Ghost::Triangles &triangles, int slot, float shade) {
            if (triangles.empty())
                return;
            part->model.set_color(shaded(ui_colors().inset_slots[size_t(slot - 1)], shade));
            part->model.render({ first, first + 3 * triangles.size() });
            first += 3 * triangles.size();
        };
        for (int slot = 1; slot <= PaintedInset::MAX_SLOTS; ++slot) {
            draw(part->ghost.floor(slot), slot, INSET_FLOOR_SHADE);
            draw(part->ghost.walls(slot), slot, INSET_WALL_SHADE);
            draw(part->ghost.undersides(slot), slot, 1.f);
        }
        // The step from one depth to another belongs to the deeper pocket.
        const auto depth = [&part](int slot) { return part->key.depths[size_t(slot - 1)].slope; };
        for (const PaintedInset::Ghost::Steps &steps : part->ghost.steps())
            draw(steps.triangles, depth(steps.slot) > depth(steps.other) ? steps.slot : steps.other, INSET_WALL_SHADE);
    }
    glsafe(::glDisable(GL_CULL_FACE));
    shader->stop_using();
}

void GLGizmoInset::render_ghost_cut()
{
    if (m_c->object_clipper()->get_position() == 0.)
        return;
    const ClippingPlane *plane = m_c->object_clipper()->get_clipping_plane();
    if (plane == nullptr || !plane->is_active())
        return;

    if (!m_ghost.cut_known || m_ghost.cut_plane != plane->get_data()) {
        m_ghost.cut_known = true;
        m_ghost.cut_plane = plane->get_data();
        // Turned so that the plane is level, at height 0.
        Transform3d to_plane = Transform3d::Identity();
        to_plane.rotate(Eigen::Quaterniond::FromTwoVectors(plane->get_normal(), Vec3d::UnitZ()));
        to_plane.pretranslate(Vec3d(0., 0., -plane->get_offset()));
        const Transform3d        from_plane = to_plane.inverse();
        Polygons                 others;
        for (int slot = 1; slot <= PaintedInset::MAX_SLOTS; ++slot) {
            GLModel &cut = m_ghost.cuts[size_t(slot - 1)];
            cut.reset();
            Polygons section;
            for (const std::unique_ptr<GhostView::Part> &part : m_ghost.parts)
                polygons_append(section, part->ghost.section(to_plane, slot));
            // A little above the cut face of the part, on the side the camera looks from.
            const std::vector<Vec3d> triangles = triangulate_expolygons_3d(others.empty() ? union_ex(section) : diff_ex(section, others), 0.02);
            if (triangles.empty())
                continue;
            polygons_append(others, section);
            GLModel::Geometry data;
            data.format = { GLModel::Geometry::EPrimitiveType::Triangles, GLModel::Geometry::EVertexLayout::P3 };
            data.reserve_vertices(triangles.size());
            data.reserve_indices(triangles.size());
            for (const Vec3d &p : triangles) {
                data.add_vertex(Vec3f((from_plane * p).cast<float>()));
                data.add_index(unsigned(data.indices_count()));
            }
            cut.init_from(std::move(data));
        }
    }
    if (std::none_of(m_ghost.cuts.begin(), m_ghost.cuts.end(), [](const GLModel &cut) { return cut.is_initialized(); }))
        return;

    GLShaderProgram *shader = wxGetApp().get_shader("flat");
    if (shader == nullptr)
        return;
    shader->start_using();
    const Camera &camera = wxGetApp().plater()->get_camera();
    shader->set_uniform("view_model_matrix", camera.get_view_matrix());
    shader->set_uniform("projection_matrix", camera.get_projection_matrix());
    glsafe(::glDisable(GL_CULL_FACE));
    for (size_t i = 0; i < m_ghost.cuts.size(); ++i)
        if (m_ghost.cuts[i].is_initialized()) {
            m_ghost.cuts[i].set_color(shaded(ui_colors().inset_slots[i], INSET_FLOOR_SHADE));
            m_ghost.cuts[i].render();
        }
    shader->stop_using();
}

void GLGizmoInset::render_seal(ModelObject &mo, float tooltip_width)
{
    const std::string key     = "resin_well_mode";
    const auto        mode_of = [&key](const DynamicPrintConfig &config) { return config.opt_enum<ResinWellMode>(key); };
    const auto        own     = [&](const ModelConfigObject &config) { return config.has(key) ? std::make_optional(mode_of(config.get())) : std::nullopt; };
    const ResinWellMode process = mode_of(wxGetApp().preset_bundle->prints.get_edited_preset().config);
    const std::optional<ResinWellMode>        object = own(mo.config);
    std::vector<std::optional<ResinWellMode>> parts;
    for (const ModelVolume *mv : mo.volumes)
        if (mv->is_model_part() && mv->is_inset_painted())
            parts.push_back(own(mv->config));
    const ResinWells::SealBox box    = ResinWells::seal_box(process, object, parts);
    const bool                locked = box.by_part || box.by_other;
    bool                      sealed = box.ticked;
    m_imgui->disabled_begin(locked);
    const bool changed = m_imgui->bbl_checkbox(m_desc.at("seal"), sealed);
    const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
    m_imgui->disabled_end();
    if (hovered)
        m_imgui->tooltip(box.by_part  ? _L("A painted part has its own Resin wells setting. Change it in the settings of that part.") :
                         box.by_other ? _L("Resin wells is already on for this object, and that seals pockets too. Change it in the print settings.") :
                                        _L("Print the pocket walls and floor closed so the pocket can hold resin. Test with water first.\n"
                                           "Only pockets in flat tops can be sealed. Sets Resin wells of the object to Seal recesses."),
                         tooltip_width);
    if (!changed || locked)
        return;
    if (sealed)
        m_seal_replaced[mo.id()] = object;
    const auto replaced = m_seal_replaced.find(mo.id());
    const std::optional<ResinWellMode> mode = ResinWells::seal_box_clicked(sealed, process, replaced == m_seal_replaced.end() ? std::nullopt : replaced->second);
    wxGetApp().plater()->take_snapshot(_u8L("Change inset"), UndoRedo::SnapshotType::GizmoAction);
    if (mode)
        set_object_option(mo, key, new ConfigOptionEnum<ResinWellMode>(*mode), false);
    else {
        mo.config.erase(key);
        m_parent.post_event(SimpleEvent(EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS));
        m_parent.set_as_dirty();
    }
    wxGetApp().obj_list()->update_and_show_object_settings_item();
}

void GLGizmoInset::render_slot(ModelObject &mo, int slot, float input_left, float input_width, float tooltip_width)
{
    const ConfigOptionDef *depth_def = print_config_def.get("inset_depth");
    ImGui::PushID(slot);

    // The number on its colour, as the filaments in the colour painting tool.
    const ColorRGBA color    = ui_colors().inset_slots[size_t(slot - 1)];
    const ImVec4    fill     = ImGuiWrapper::to_ImVec4(color);
    const bool      dark     = 0.299f * color.r() + 0.587f * color.g() + 0.114f * color.b() < 0.51f;
    const bool      selected = slot == m_slot;
    ImGui::PushStyleColor(ImGuiCol_Button, fill);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, fill);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, fill);
    ImGui::PushStyleColor(ImGuiCol_Text, dark ? ImVec4(1.f, 1.f, 1.f, 1.f) : ImVec4(0.f, 0.f, 0.f, 1.f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.f);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 2.f);
    const float  side    = ImGui::GetFrameHeight();
    const bool   clicked = ImGui::Button(std::to_string(slot).c_str(), ImVec2(side, side));
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(4);
    if (selected) {
        // A ring around it, with a gap so that it shows on every colour.
        const float  gap = 2.f * m_imgui->get_style_scaling();
        const ImVec2 min = ImGui::GetItemRectMin(), max = ImGui::GetItemRectMax();
        ImGui::GetWindowDrawList()->AddRect(ImVec2(min.x - gap, min.y - gap), ImVec2(max.x + gap, max.y + gap),
                                            ImGui::GetColorU32(ImGuiWrapper::COL_ORCA), 3.f, 0, gap);
    }
    if (clicked && !selected) {
        m_slot = slot;
        m_parent.set_as_dirty();
    }
    if (ImGui::IsItemHovered())
        m_imgui->tooltip(_L("Shortcut Key ") + std::to_string(slot), tooltip_width);

    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    // TRN Inset tool: one of up to four depths to paint with. %1% is its number.
    m_imgui->text(format_wxstr(_L("Depth %1%"), slot));
    if (ImGui::IsItemHovered())
        m_imgui->tooltip(_(depth_def->tooltip), tooltip_width);

    ImGui::SameLine(input_left);
    ImGui::PushItemWidth(input_width);
    float depth = m_edited_slot == slot ? m_depth : float(slot_depth(mo, slot));
    if (ImGui::BBLDragFloat("##inset_depth", &depth, 0.05f, float(depth_def->min), float(depth_def->max), "%.2f")) {
        // Stored at every change, so slicing never uses an old number; one undo step for all of them.
        m_depth = depth;
        store_depth(mo, slot, m_edited_slot != slot);
        m_edited_slot = slot;
    }
    if (ImGui::IsItemActivated())
        m_slot = slot;
    if (m_edited_slot == slot && !ImGui::IsItemActive())
        m_edited_slot = 0;
    ImGui::PopItemWidth();
    if (ImGui::IsItemHovered() && !ImGui::IsItemActive())
        m_imgui->tooltip(_(depth_def->tooltip), tooltip_width);
    ImGui::SameLine();
    m_imgui->text(_L("mm"));

    if (slot > 1) {
        ImGui::SameLine();
        const bool painted = slot_painted(slot);
        m_imgui->disabled_begin(painted);
        const bool removed = m_imgui->button(_L("Remove"));
        const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
        m_imgui->disabled_end();
        if (hovered && painted)
            m_imgui->tooltip(_L("This depth has paint. Erase that or paint over it with another depth first."), tooltip_width);
        if (removed && !painted)
            remove_slot(mo, slot);
    }
    ImGui::PopID();
}

void GLGizmoInset::render_settings(ModelObject &mo, float input_left, float input_width, float tooltip_width)
{
    const ConfigOptionDef *depth_def = print_config_def.get("inset_depth");
    int                    count     = 0;
    for (int slot = 1; slot <= PaintedInset::MAX_SLOTS; ++slot)
        if (slot_in_use(mo, slot)) {
            render_slot(mo, slot, input_left, input_width, tooltip_width);
            ++count;
        }
    // The selected one can be gone: removed, undone, or another object is selected.
    if (!slot_in_use(mo, m_slot))
        m_slot = 1;
    if (count < PaintedInset::MAX_SLOTS) {
        if (m_imgui->button(m_desc.at("add_depth")))
            add_slot(mo);
        if (ImGui::IsItemHovered())
            m_imgui->tooltip(_L("Add another depth to paint with, for pockets with steps or of different depths. Up to 4."), tooltip_width);
    }

    // Only when whole layers change the depth. They do on flat tops; slopes and sides get the depth as it is.
    if (!mo.layer_height_profile.empty() || !mo.layer_config_ranges.empty())
        m_imgui->text(_L("Flat tops: rounded to whole layers."));
    else {
        const double              asked   = std::clamp(slot_depth(mo, m_slot), double(depth_def->min), double(depth_def->max));
        const PaintedInset::Depth printed = PaintedInset::round_depth(asked, config_with(mo, "layer_height").opt_float("layer_height"));
        if (printed.layers > 0 && std::abs(printed.mm - asked) > 0.005)
            // TRN Inset tool: %1% is the depth in mm after rounding, %2% the number of layers.
            m_imgui->text(format_wxstr(_L_PLURAL("Flat tops: %1% mm deep (%2% layer)", "Flat tops: %1% mm deep (%2% layers)", printed.layers),
                                       PaintedInset::mm_text(printed.mm), printed.layers));
    }

    const ConfigOptionDef *wall_def  = print_config_def.get("inset_edge_wall");
    bool                   edge_wall = config_with(mo, "inset_edge_wall").opt_bool("inset_edge_wall");
    if (m_imgui->bbl_checkbox(_(wall_def->label), edge_wall))
        set_object_option(mo, "inset_edge_wall", new ConfigOptionBool(edge_wall), true);
    if (ImGui::IsItemHovered())
        m_imgui->tooltip(_(wall_def->tooltip), tooltip_width);

    render_seal(mo, tooltip_width);

    if (m_imgui->bbl_checkbox(m_desc.at("show_result"), m_show_result)) {
        wxGetApp().app_config->set_bool(SHOW_RESULT_KEY, m_show_result);
        m_parent.set_as_dirty();
    }
    if (ImGui::IsItemHovered())
        m_imgui->tooltip(_L("Show the painted areas sunk by the depth before slicing. This is a sketch: edge walls and pockets that come out "
                            "shallower only show in the sliced preview."),
                         tooltip_width);
}

void GLGizmoInset::on_render_input_window(float x, float y, float bottom_limit)
{
    ModelObject *mo = m_c->selection_info()->model_object();
    if (!mo)
        return;

    dock_setup_next_window(x, y, bottom_limit, 0.f, /*size_to_content=*/true);

    // BBS
    ImGuiWrapper::push_toolbar_style(m_parent.get_scale());

    GizmoImguiBegin(get_name(), dock_window_flags(ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoTitleBar));
    if (!dock_render_titlebar(get_name())) {
        GizmoImguiEnd();
        ImGuiWrapper::pop_toolbar_style();
        return;
    }

    // First calculate width of all the texts that are could possibly be shown. We will decide set the dialog width based on that:
    const float space_size = m_imgui->get_style_scaling() * 8;
    const float clipping_slider_left  = std::max(m_imgui->calc_text_size(m_desc.at("clipping_of_view")).x + m_imgui->scaled(1.5f),
        m_imgui->calc_text_size(m_desc.at("reset_direction")).x + m_imgui->scaled(1.5f) + ImGui::GetStyle().FramePadding.x * 2);
    const float cursor_slider_left     = m_imgui->calc_text_size(m_desc.at("cursor_size")).x + m_imgui->scaled(1.5f);
    const float smart_fill_slider_left = m_imgui->calc_text_size(m_desc.at("smart_fill_angle")).x + m_imgui->scaled(1.5f);

    const float cursor_type_radio_circle  = m_imgui->calc_text_size(m_desc["circle"]).x + m_imgui->scaled(2.5f);
    const float cursor_type_radio_sphere  = m_imgui->calc_text_size(m_desc["sphere"]).x + m_imgui->scaled(2.5f);
    const float cursor_type_radio_pointer = m_imgui->calc_text_size(m_desc["pointer"]).x + m_imgui->scaled(2.5f);

    const float button_width         = m_imgui->calc_text_size(m_desc.at("remove_all")).x + m_imgui->scaled(1.f);
    const float buttons_width        = m_imgui->scaled(0.5f);
    const float minimal_slider_width = m_imgui->scaled(4.f);

    const float tool_type_radio_left       = m_imgui->calc_text_size(m_desc["tool_type"]).x + m_imgui->scaled(1.f);
    const float tool_type_radio_brush      = m_imgui->calc_text_size(m_desc["tool_brush"]).x + m_imgui->scaled(2.5f);
    const float tool_type_radio_smart_fill = m_imgui->calc_text_size(m_desc["tool_smart_fill"]).x + m_imgui->scaled(2.5f);

    float caption_max    = 0.f;
    float total_text_max = 0.f;
    for (const std::string t : {"add_inset", "remove_inset"}) {
        caption_max    = std::max(caption_max, m_imgui->calc_text_size(m_desc[t + "_caption"]).x);
        total_text_max = std::max(total_text_max, m_imgui->calc_text_size(m_desc[t]).x);
    }
    total_text_max += caption_max + m_imgui->scaled(1.f);
    caption_max    += m_imgui->scaled(1.f);

    const float circle_max_width = std::max(clipping_slider_left, cursor_slider_left);

    const float sliders_left_width = std::max(smart_fill_slider_left, std::max(cursor_slider_left, clipping_slider_left));
    const float slider_icon_width  = m_imgui->get_slider_icon_size().x;
    float window_width = minimal_slider_width + sliders_left_width + slider_icon_width;
    const float empty_button_width = m_imgui->calc_button_size("").x;

    window_width                   = std::max(window_width, total_text_max);
    window_width                   = std::max(window_width, button_width);
    window_width                   = std::max(window_width, cursor_type_radio_circle + cursor_type_radio_sphere + cursor_type_radio_pointer);
    window_width                   = std::max(window_width, tool_type_radio_left + tool_type_radio_brush + tool_type_radio_smart_fill);
    window_width                   = std::max(window_width, 2.f * buttons_width + m_imgui->scaled(1.f));
    
    const float sliders_width = m_imgui->scaled(7.0f);
    const float drag_left_width = ImGui::GetStyle().WindowPadding.x + sliders_width - space_size;

    const float max_tooltip_width = ImGui::GetFontSize() * 20.0f;

    ImGui::AlignTextToFramePadding();
    m_imgui->text(m_desc["tool_type"]);

    std::array<wchar_t, 4> tool_ids;
    tool_ids = { ImGui::CircleButtonIcon, ImGui::SphereButtonIcon, ImGui::TriangleButtonIcon, ImGui::FillButtonIcon };
    std::array<wchar_t, 4> icons;
    if (m_is_dark_mode)
        icons = { ImGui::CircleButtonDarkIcon, ImGui::SphereButtonDarkIcon, ImGui::TriangleButtonDarkIcon, ImGui::FillButtonDarkIcon };
    else
        icons = { ImGui::CircleButtonIcon, ImGui::SphereButtonIcon, ImGui::TriangleButtonIcon, ImGui::FillButtonIcon };
    std::array<wxString, 4> tool_tips = { _L("Circle"), _L("Sphere"), _L("Triangle"), _L("Click a face to paint it up to its edges.") };
    for (int i = 0; i < tool_ids.size(); i++) {
        std::string  str_label = std::string("");
        std::wstring btn_name  = icons[i] + boost::nowide::widen(str_label);

        if (i != 0) ImGui::SameLine((empty_button_width + m_imgui->scaled(1.75f)) * i + m_imgui->scaled(1.5f));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0);
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.f, 0.f, 0.f, 0.f));                     // ORCA Removes button background on dark mode
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.f, 1.f, 1.f, 1.f));                       // ORCA Fixes icon rendered without colors while using Light theme
        if (m_current_tool == tool_ids[i]) {
            ImGui::PushStyleColor(ImGuiCol_Button,          ImVec4(0.f, 0.59f, 0.53f, 0.25f));  // ORCA use orca color for selected tool / brush
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered,   ImVec4(0.f, 0.59f, 0.53f, 0.25f));  // ORCA use orca color for selected tool / brush
            ImGui::PushStyleColor(ImGuiCol_ButtonActive,    ImVec4(0.f, 0.59f, 0.53f, 0.30f));  // ORCA use orca color for selected tool / brush
            ImGui::PushStyleColor(ImGuiCol_Border,          ImGuiWrapper::COL_ORCA);            // ORCA use orca color for border on selected tool / brush
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0);
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 1.0);
        }
        bool btn_clicked = ImGui::Button(into_u8(btn_name).c_str());
        if (m_current_tool == tool_ids[i])
        {
            ImGui::PopStyleColor(4);
            ImGui::PopStyleVar(2);
        }
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar(1);

        if (btn_clicked && m_current_tool != tool_ids[i]) {
            m_current_tool = tool_ids[i];
            for (auto &triangle_selector : m_triangle_selectors) {
                triangle_selector->seed_fill_unselect_all_triangles();
                triangle_selector->request_update_render_data();
            }
        }

        if (ImGui::IsItemHovered()) {
            m_imgui->tooltip(tool_tips[i], max_tooltip_width);
        }
    }

    ImGui::Dummy(ImVec2(0.0f, ImGui::GetFontSize() * 0.1));

    if (m_current_tool == ImGui::CircleButtonIcon || m_current_tool == ImGui::SphereButtonIcon) {
        if (m_current_tool == ImGui::CircleButtonIcon)
            m_cursor_type = TriangleSelector::CursorType::CIRCLE;
        else
            m_cursor_type = TriangleSelector::CursorType::SPHERE;
        m_tool_type = ToolType::BRUSH;

        ImGui::AlignTextToFramePadding();
        m_imgui->text(m_desc.at("cursor_size"));
        ImGui::SameLine(circle_max_width);
        ImGui::PushItemWidth(sliders_width);
        m_imgui->bbl_slider_float_style("##cursor_radius", &m_cursor_radius, CursorRadiusMin, CursorRadiusMax, "%.2f", 1.0f, true);
        ImGui::SameLine(drag_left_width + circle_max_width);
        ImGui::PushItemWidth(1.5 * slider_icon_width);
        ImGui::BBLDragFloat("##cursor_radius_input", &m_cursor_radius, 0.05f, 0.0f, 0.0f, "%.2f");
    } else if (m_current_tool == ImGui::TriangleButtonIcon) {
        m_cursor_type = TriangleSelector::CursorType::POINTER;
        m_tool_type   = ToolType::BRUSH;
    } else {
        assert(m_current_tool == ImGui::FillButtonIcon);
        m_cursor_type = TriangleSelector::CursorType::POINTER;
        m_tool_type = ToolType::SMART_FILL;

        ImGui::AlignTextToFramePadding();
        m_imgui->text(m_desc["smart_fill_angle"]);
        std::string format_str = std::string("%.f") +
                                 I18N::translate_utf8("°", "Degree sign to use in the respective slider in fuzzy skin gizmo,"
                                                           "placed after the number with no whitespace in between.");
        ImGui::SameLine(sliders_left_width);
        ImGui::PushItemWidth(sliders_width);
        if (m_imgui->bbl_slider_float_style("##smart_fill_angle", &m_smart_fill_angle, SmartFillAngleMin, SmartFillAngleMax, format_str.data(), 1.0f, true))
            for (auto &triangle_selector : m_triangle_selectors) {
                triangle_selector->seed_fill_unselect_all_triangles();
                triangle_selector->request_update_render_data();
            }
        ImGui::SameLine(drag_left_width + sliders_left_width);
        ImGui::PushItemWidth(1.5 * slider_icon_width);
        ImGui::BBLDragFloat("##smart_fill_angle_input", &m_smart_fill_angle, 0.05f, 0.0f, 0.0f, "%.2f");
    }

    ImGui::Separator();
    render_settings(*mo, sliders_left_width, 2.5f * slider_icon_width, max_tooltip_width);

    ImGui::Separator();
    if (m_c->object_clipper()->get_position() == 0.f) {
        ImGui::AlignTextToFramePadding();
        m_imgui->text(m_desc.at("clipping_of_view"));
    }
    else {
        if (m_imgui->button(m_desc.at("reset_direction"))) {
            wxGetApp().CallAfter([this](){
                    m_c->object_clipper()->set_position_by_ratio(-1., false);
                });
        }
    }

    auto clp_dist = float(m_c->object_clipper()->get_position());
    ImGui::SameLine(sliders_left_width);

    ImGui::PushItemWidth(sliders_width);
    bool slider_clp_dist = m_imgui->bbl_slider_float_style("##clp_dist", &clp_dist, 0.f, 1.f, "%.2f", 1.0f, true);

    ImGui::SameLine(drag_left_width + sliders_left_width);
    ImGui::PushItemWidth(1.5 * slider_icon_width);
    bool b_clp_dist_input = ImGui::BBLDragFloat("##clp_dist_input", &clp_dist, 0.05f, 0.0f, 0.0f, "%.2f");
    if (slider_clp_dist || b_clp_dist_input) { m_c->object_clipper()->set_position_by_ratio(clp_dist, true); }

    ImGui::Separator();

    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(6.0f, 10.0f));
    float get_cur_y = ImGui::GetContentRegionMax().y + ImGui::GetFrameHeight() + y;
    show_tooltip_information(caption_max, x, get_cur_y);

    float f_scale = m_parent.get_gizmos_manager().get_layout_scale();
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(6.0f, 4.0f * f_scale));

    ImGui::SameLine();

    if (m_imgui->button(m_desc.at("remove_all"))) {
        Plater::TakeSnapshot snapshot(wxGetApp().plater(), _u8L("Reset selection"), UndoRedo::SnapshotType::GizmoAction);
        int                  idx = -1;
        for (ModelVolume *mv : mo->volumes)
            if (mv->is_model_part()) {
                ++idx;
                m_triangle_selectors[idx]->reset();
                m_triangle_selectors[idx]->request_update_render_data(true);
            }

        update_model_object();
        m_parent.set_as_dirty();
    }

    ImGui::SameLine();
    const bool can_apply = mo->is_inset_painted() && wxGetApp().plater()->get_ui_job_worker().is_idle();
    m_imgui->disabled_begin(!can_apply);
    const bool apply_clicked = m_imgui->button(m_desc.at("apply"));
    const bool apply_hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
    m_imgui->disabled_end();
    if (apply_hovered)
        m_imgui->tooltip(_L("Cut the painted insets into the mesh, so exported files and other programs have them too. Each is exactly as deep "
                            "as set, not rounded to whole layers. The depth can no longer be changed after that, except by undo."),
                         max_tooltip_width);
    if (apply_clicked && can_apply)
        // The tool closes when the mesh changes, so not in the middle of its panel.
        wxGetApp().CallAfter([id = mo->id()]() {
            InsetPermanentJob::Request request;
            request.objects = { id };
            make_insets_permanent(*wxGetApp().plater(), request);
        });

    ImGui::PopStyleVar(2);
    GizmoImguiEnd();

    // BBS
    ImGuiWrapper::pop_toolbar_style();
}

void GLGizmoInset::update_model_object()
{
    bool         updated = false;
    ModelObject *mo      = m_c->selection_info()->model_object();
    int          idx     = -1;
    for (ModelVolume *mv : mo->volumes) {
        if (!mv->is_model_part())
            continue;

        ++idx;
        updated |= mv->inset_facets.set(*m_triangle_selectors[idx]);
    }

    if (updated) {
        const ModelObjectPtrs &mos = wxGetApp().model().objects;
        wxGetApp().obj_list()->update_info_items(std::find(mos.begin(), mos.end(), mo) - mos.begin());

        m_parent.post_event(SimpleEvent(EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS));
    }
}

void GLGizmoInset::update_from_model_object(bool first_update)
{
    wxBusyCursor wait;

    const ModelObject *mo = m_c->selection_info()->model_object();
    m_triangle_selectors.clear();

    int volume_id = -1;
    std::vector<ColorRGBA> ebt_colors;
    ebt_colors.push_back(GLVolume::NEUTRAL_COLOR);
    ebt_colors.insert(ebt_colors.end(), ui_colors().inset_slots.begin(), ui_colors().inset_slots.end());
    for (const ModelVolume *mv : mo->volumes) {
        if (!mv->is_model_part())
            continue;

        ++volume_id;

        // This mesh does not account for the possible Z up SLA offset.
        const TriangleMesh* mesh = &mv->mesh();
        auto selector = std::make_unique<TriangleSelectorPatch>(*mesh, ebt_colors);
        selector->set_live_inset_colors(true);
        m_triangle_selectors.emplace_back(std::move(selector));
        // Reset of TriangleSelector is done inside TriangleSelectorGUI's constructor, so we don't need it to perform it again in deserialize().
        m_triangle_selectors.back()->deserialize(mv->inset_facets.get_data(), false, EnforcerBlockerType(PaintedInset::MAX_SLOTS));
        m_triangle_selectors.back()->request_update_render_data();
    }
}

PainterGizmoType GLGizmoInset::get_painter_type() const
{
    return PainterGizmoType::INSET;
}

wxString GLGizmoInset::handle_snapshot_action_name(bool shift_down, GLGizmoPainterBase::Button button_down) const
{
    return shift_down ? _L("Remove inset") : _L("Add inset");
}

} // namespace Slic3r::GUI
