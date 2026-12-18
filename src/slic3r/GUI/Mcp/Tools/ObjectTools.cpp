// The objects of the project: what there is and what is selected.
// Edge, the MCP port (OrcaSlicer #17819): object_list and object_select, under upstream's names. Upstream's
// versions sit on its Operations layer (ObjectOps), which EdgeSlicer does not have: these read the model and select
// through the object list, as a click in the list does, so the list, the 3D view and the gizmos agree.
// Scene mutations (add_shape, transform_objects, ...) are in SceneTools.cpp (mcp gaps PR-04). Not ported: clone,
// split, cut, and the rest of object ops.

#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Selection.hpp"

#include "libslic3r/Model.hpp"

#include <nlohmann/json.hpp>

#include <set>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

// The objects selected in the 3D view, by index.
std::set<int> selected_objects(Plater& plater)
{
    std::set<int> out;
    if (GLCanvas3D* canvas = plater.canvas3D())
        for (const auto& entry : canvas->get_selection().get_content())
            out.insert(entry.first);
    return out;
}

json objects_json(Plater& plater)
{
    const Model&        model    = plater.model();
    PartPlateList&      plates   = plater.get_partplate_list();
    const std::set<int> selected = selected_objects(plater);
    json                list     = json::array();
    for (size_t i = 0; i < model.objects.size(); ++i) {
        const ModelObject* object    = model.objects[i];
        bool               printable = false;
        for (const ModelInstance* instance : object->instances)
            printable = printable || instance->printable;
        // The plate its first instance stands on, -1 for none.
        int plate = -1;
        if (!object->instances.empty())
            plate = plates.find_instance(int(i), 0);
        const BoundingBoxf3 box = object->bounding_box_exact();
        json size = box.defined ? json{box.size().x(), box.size().y(), box.size().z()} : json(nullptr);
        bool supports = false, seam = false, mm = false, fuzzy = false;
        for (const ModelVolume* volume : object->volumes) {
            if (volume == nullptr || !volume->is_model_part())
                continue;
            supports = supports || volume->is_fdm_support_painted();
            seam     = seam || volume->is_seam_painted();
            mm       = mm || volume->is_mm_painted();
            fuzzy    = fuzzy || volume->is_fuzzy_skin_painted();
        }
        list.push_back({{"index", i},
                        {"name", object->name},
                        {"instances", object->instances.size()},
                        {"parts", object->volumes.size()},
                        {"printable", printable},
                        {"plate", plate},
                        {"size_mm", std::move(size)},
                        {"selected", selected.count(int(i)) != 0},
                        {"painting",
                         {{"supports", supports},
                          {"seam", seam},
                          {"multi_material", mm},
                          {"fuzzy_skin", fuzzy}}}});
    }
    return list;
}

} // namespace

void register_object_tools(CommandCatalog& catalog)
{
    NativeCommand list = inspect_tool(
        "object_list", L("List objects"),
        "The project's objects in the order of the object list: index (what object_select takes), name, instances, "
        "parts, printable, plate (the plate its first instance stands on, -1 for none), size_mm [x, y, z], selected, "
        "and painting {supports, seam, multi_material, fuzzy_skin} booleans (any model part painted).",
        object_schema({}),
        [](const json&, ToolContext& ctx) {
            return ToolResult::ok(ctx.run_ui([] {
                Plater& plater = ui_plater();
                return json{{"objects", objects_json(plater)}};
            }));
        });
    list.group = "Objects";
    catalog.add(list);

    NativeCommand select = change_tool(
        "object_select", L("Select objects"), "Objects",
        "Select whole objects by their index in object_list, as clicks in the object list do: the list, the 3D view and "
        "the gizmos follow. `objects` replaces the selection; an empty list clears it. The reply lists the objects "
        "selected afterwards. Parts and single instances are not selected by this command. A window_screenshot of "
        "the canvas on the Prepare tab shows the selection.",
        object_schema({{"objects", {{"type", "array"}, {"items", {{"type", "integer"}, {"minimum", 0}}}, {"description", "Object indexes; empty clears the selection."}}}},
                      {"objects"}),
        [](const json& args, ToolContext& ctx) {
            std::vector<int> wanted;
            for (const json& item : args.at("objects")) {
                if (!item.is_number_integer())
                    fail("invalid_argument", "objects holds object indexes");
                wanted.push_back(item.get<int>());
            }
            return ToolResult::ok(ctx.run_ui([wanted] {
                Plater&     plater = ui_plater();
                Model&      model  = plater.model();
                ObjectList* list   = wxGetApp().obj_list();
                if (list == nullptr)
                    fail("not_ready", "The object list is not up yet");
                for (int index : wanted)
                    if (index < 0 || index >= int(model.objects.size()))
                        fail("no_such_object", "No object " + std::to_string(index) + ": the project has " + std::to_string(model.objects.size()));
                if (wanted.empty()) {
                    plater.deselect_all();
                    list->unselect_objects();
                } else {
                    std::vector<ObjectVolumeID> ids;
                    for (int index : wanted)
                        ids.push_back({model.objects[size_t(index)], nullptr});
                    list->select_items(ids);
                }
                json selected = json::array();
                for (int index : selected_objects(plater))
                    selected.push_back(index);
                return json{{"selected", std::move(selected)}};
            }));
        });
    catalog.add(select);
}

}}} // namespace Slic3r::GUI::Mcp
