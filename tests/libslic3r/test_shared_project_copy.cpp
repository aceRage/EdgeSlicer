// The project copy for plugins (libslic3r/Format/SharedProjectCopy.hpp). Every place of a project that can hold a login,
// an address, a serial number, an account id or a path of this computer is filled with a marker, the copy is written,
// every entry of the 3MF is unpacked, and no marker may be in any of them. The open project stays as it was.
#include <catch2/catch.hpp>

#include <edge_test_scratch.hpp>

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/CustomGCode.hpp"
#include "libslic3r/EmbossShape.hpp"
#include "libslic3r/Format/SharedProjectCopy.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Semver.hpp"
#include "libslic3r/TextConfiguration.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/miniz_extension.hpp"

#include <boost/algorithm/string.hpp>
#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include <algorithm>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace Slic3r;
namespace fs = boost::filesystem;
using SharedProjectCopy::PrivateValues;

namespace {

// Values the copy must not know of: only the rule about the place they are in can take them out.
const std::string k_place = "LEAKMARK";
// Values EdgeSlicer knows; they are put into places that stay in the copy.
const std::string k_code   = "Zx81QwErTy55";
const std::string k_serial = "0ZZ9AB123456789";
const std::string k_ip     = "192.168.77.204";
const std::string k_host   = "printer-77.made-up.example";
const std::string k_home   = "C:\\Users\\Made Up";

std::string known_text()
{
    return "code " + k_code + " serial " + k_serial + " ip " + k_ip + " host http://" + k_host + "/x file " + k_home + "\\stl\\part.stl end";
}

PrivateValues known_values()
{
    PrivateValues values;
    values.add(k_code);
    values.add(k_serial);
    values.add_address(k_ip);
    values.add_address("http://" + k_host + ":7125");
    values.add_home(k_home);
    return values;
}

std::map<std::string, std::string> unpack(const std::string &path)
{
    std::map<std::string, std::string> entries;
    MZ_Archive                         archive;
    if (!archive.open_reader(path))
        return entries;
    for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&archive.arch); ++i) {
        mz_zip_archive_file_stat stat;
        if (!mz_zip_reader_file_stat(&archive.arch, i, &stat))
            return {};
        std::string content(size_t(stat.m_uncomp_size), '\0');
        if (!content.empty() && !mz_zip_reader_extract_to_mem(&archive.arch, i, content.data(), content.size(), 0))
            return {};
        entries[stat.m_filename] = std::move(content);
    }
    return entries;
}

// The entries one of the needles is in, without regard to case.
std::vector<std::string> entries_with(const std::map<std::string, std::string> &entries, const std::vector<std::string> &needles)
{
    std::vector<std::string> out;
    for (const auto &[name, content] : entries) {
        const std::string text = boost::algorithm::to_lower_copy(name + "\n" + content);
        for (const std::string &needle : needles)
            if (text.find(boost::algorithm::to_lower_copy(needle)) != std::string::npos)
                out.push_back(name + ": " + needle);
    }
    return out;
}

std::string chunk(const std::string &type, const std::string &data)
{
    std::string out;
    for (int shift : {24, 16, 8, 0})
        out += char((data.size() >> shift) & 255);
    return out + type + data + "CRC.";
}

std::string png_with_text(const std::string &text)
{
    return std::string("\x89PNG\r\n\x1a\n", 8) + chunk("IHDR", std::string(13, 'x')) + chunk("tEXt", "Author" + text) + chunk("IDAT", "pixels") +
           chunk("IEND", "");
}

// Every setting that must not be in a copy gets the marker.
int fill_excluded(DynamicPrintConfig &config)
{
    int filled = 0;
    for (const auto &[key, def] : print_config_def.options) {
        if (!is_shared_copy_excluded_key(key))
            continue;
        const std::string value = k_place + "-" + key;
        if (def.type == coString)
            config.set_key_value(key, new ConfigOptionString(value));
        else if (def.type == coStrings)
            config.set_key_value(key, new ConfigOptionStrings({value}));
        else
            continue;
        ++filled;
    }
    return filled;
}

struct Project
{
    fs::path           folder;
    Model              model;
    DynamicPrintConfig config;
    Preset             printer{Preset::TYPE_PRINTER, "My printer " + k_ip};
    Preset             process{Preset::TYPE_PRINT, "My process"};
    int                excluded = 0;

    explicit Project(const std::string &name)
    {
        const fs::path root = edge_test::snorca_tests_dir();
        Slic3r::set_temporary_dir(root.string());
        folder = root / name;
        fs::create_directories(folder / "backup");
        model.set_backup_path((folder / "backup").string());
        boost::nowide::ofstream((folder / "backup" / "theirs.txt").string()) << "backup of the open project";

        config = DynamicPrintConfig::full_print_config();
        excluded = fill_excluded(config);
        config.set_key_value("machine_start_gcode", new ConfigOptionString("G28 ; " + known_text() + "\nG1 X1"));
        config.set_key_value("filament_notes", new ConfigOptionStrings({"notes " + known_text()}));
        config.set_key_value("layer_height", new ConfigOptionFloat(0.17));

        for (Preset *preset : {&printer, &process}) {
            preset->config.apply_only(config, {"layer_height", "machine_start_gcode"});
            fill_excluded(preset->config);
            preset->user_id     = k_place + "-user";
            preset->description = known_text();
            preset->version     = Semver(1, 2, 3);
        }
        printer.config.set_key_value("printer_settings_id", new ConfigOptionString(printer.name));
        process.config.set_key_value("print_settings_id", new ConfigOptionString(process.name));

        ModelObject *object      = model.add_object();
        object->name             = "part " + known_text();
        object->module_name      = known_text();
        object->input_file       = "C:\\" + k_place + "\\object.stl";
        object->layerling_design = k_place + "-design";
        object->add_instance();
        fill(object->config);
        fill(object->layer_config_ranges[{0., 2.}]);

        ModelVolume *volume       = object->add_volume(make_cube(10., 10., 10.));
        volume->name              = "volume " + known_text();
        volume->source.input_file = "C:\\" + k_place + "\\volume.stl";
        fill(volume->config);

        TextConfiguration text;
        text.text       = "text " + known_text();
        text.style.name = "style " + known_text();
        text.style.type = EmbossStyle::Type::file_path;
        text.style.path = "C:\\" + k_place + "\\font.ttf";
        ModelVolume *letters         = object->add_volume(make_cube(5., 5., 5.));
        letters->name                = "letters";
        letters->text_configuration  = text;

        ModelVolume         *drawing = object->add_volume(make_cube(6., 6., 6.));
        EmbossShape          shape;
        EmbossShape::SvgFile svg;
        svg.path        = "C:\\" + k_place + "\\drawing.svg";
        svg.path_in_3mf = "3D/" + k_place + "drawing.svg";
        svg.file_data   = std::make_shared<std::string>("<svg xmlns=\"http://www.w3.org/2000/svg\" docname=\"" + k_home +
                                                      "\\drawing.svg\"><!-- " + known_text() + " --><path d=\"M0 0L1 1\"/></svg>");
        shape.svg_file        = svg;
        drawing->name         = "drawing";
        drawing->emboss_shape = shape;

        TextureDisplacementLayer layer;
        layer.slot        = 0;
        layer.name        = "layer " + known_text();
        layer.path        = "C:\\" + k_place + "\\texture.png";
        layer.path_in_3mf = "3D/" + k_place + "texture.png";
        const std::string png = png_with_text(k_place);
        layer.image_data      = std::make_shared<std::vector<unsigned char>>(png.begin(), png.end());
        volume->texture_displacement_layers.push_back(layer);
        object->ensure_on_bed();

        object->image_object_recipe.group      = "0123456789abcdef";
        object->image_object_recipe.image_name = "image " + known_text();
        object->image_object_recipe.source_png = png;

        CustomGCode::Item pause{};
        pause.print_z  = 1.;
        pause.type     = CustomGCode::Custom;
        pause.extruder = 1;
        pause.extra    = "M117 " + known_text();
        model.plates_custom_gcodes[0].gcodes.push_back(pause);

        model.design_info                 = std::make_shared<ModelDesignInfo>();
        model.design_info->DesignId       = "design";
        model.design_info->Designer       = "Designer";
        model.design_info->DesignerUserId = k_place + "-designer";
        model.model_info                  = std::make_shared<ModelInfo>();
        model.model_info->cover_file      = "C:\\" + k_place + "\\cover.png";
        model.model_info->model_name      = "A model " + known_text(); // the title in the file
        model.model_info->description     = "about " + known_text();
        model.model_info->metadata_items  = {{"Title", "Old title"}, {"SomethingElse", k_place}, {"DesignerUserId", k_place}};
        model.profile_info                = std::make_shared<ModelProfileInfo>();
        model.profile_info->ProfileUserId = k_place + "-profile";
        model.profile_info->ProfileUserName = k_place + "-profile-name";
        model.mk_name    = k_place;
        model.mk_version = k_place;
        model.md_name    = {"made_up"};
        model.md_value   = {k_place};

        // Files attached to the project.
        fs::create_directories(folder / "backup" / "Auxiliaries" / "Others");
        boost::nowide::ofstream((folder / "backup" / "Auxiliaries" / "Others" / (k_place + ".txt")).string()) << k_place;
    }
    ~Project() { model.set_backup_path("detach"); }

    template<class Config> static void fill(Config &config)
    {
        DynamicPrintConfig own;
        fill_excluded(own);
        own.set_key_value("wall_loops", new ConfigOptionInt(3));
        config.assign_config(std::move(own));
    }

    // What PartPlateList::store_to_3mf_structure() makes for the writer.
    static std::unique_ptr<PlateData> plate()
    {
        auto out         = std::make_unique<PlateData>();
        out->plate_index = 0;
        out->objects_and_instances.emplace_back(0, 0);
        out->plate_name          = "plate " + known_text();
        out->dual_nozzle_confirm = "{\"printer\":\"" + k_place + "\"}";
        out->print_history       = "{\"printer\":\"" + k_place + "\"}";
        out->gcode_file          = "C:\\" + k_place + "\\plate.gcode";
        fill_excluded(out->config);
        return out;
    }

    bool store(const std::string &path, const PrivateValues &values, std::string &error, const fs::path &work)
    {
        const std::unique_ptr<PlateData> data = plate();
        SharedProjectCopy::Params        params;
        params.model           = &model;
        params.config          = &config;
        params.project_presets = {&printer, &process};
        params.plates          = {data.get()};
        params.path            = path;
        params.work_folder     = work.string();
        return SharedProjectCopy::store(params, values, error);
    }
};

const std::vector<std::string> &all_markers()
{
    static const std::vector<std::string> markers{k_place, k_code, k_serial, k_ip, k_host, "Made Up", "Made%20Up",
                                                  "shared_copy" /* the folder the project and the copy are in */};
    return markers;
}

} // namespace

TEST_CASE("A shared project copy has no login, address, serial number, account or local path in any entry", "[3mf][SharedProjectCopy]")
{
    Project           project("shared_copy");
    const fs::path    work = project.folder / "work";
    const std::string file = (project.folder / "copy.3mf").string();
    REQUIRE(project.excluded >= 12);

    std::string error;
    const bool  stored = project.store(file, known_values(), error, work);
    INFO(error);
    REQUIRE(stored);
    CHECK(error.empty());
    CHECK_FALSE(fs::exists(work));

    const std::map<std::string, std::string> entries = unpack(file);
    REQUIRE(entries.size() >= 5);
    CHECK(entries_with(entries, all_markers()) == std::vector<std::string>{});

    // The places the markers were in are in the file: they were cleaned, not skipped.
    const auto named = [&](const std::string &part) {
        return std::count_if(entries.begin(), entries.end(), [&](const auto &entry) { return entry.first.find(part) != std::string::npos; });
    };
    CHECK(named("project_settings.config") == 1);
    CHECK(named("machine_settings_1.config") == 1);
    CHECK(named("process_settings_1.config") == 1);
    CHECK(named("model_settings.config") == 1);
    CHECK(named(".svg") == 1);
    CHECK(named("Auxiliaries") == 0);
    const std::string all = [&] {
        std::string text;
        for (const auto &[name, content] : entries)
            text += content;
        return text;
    }();
    for (const char *kept : {"G28 ; code removed serial removed ip removed", "notes code removed", "part code removed", "volume code removed",
                             "text code removed", "M117 code removed", "A model code removed", "plate code removed", "about code removed",
                             "pixels", "M0 0L1 1", "Designer", "~"}) {
        INFO(kept);
        CHECK(all.find(kept) != std::string::npos);
    }

    // It is a project that opens.
    Model                     read;
    DynamicPrintConfig        read_config;
    ConfigSubstitutionContext substitutions{ForwardCompatibilitySubstitutionRule::EnableSilent};
    PlateDataPtrs             plates;
    std::vector<Preset *>     presets;
    bool                      is_bbl = false;
    Semver                    version;
    const bool loaded = load_bbs_3mf(file.c_str(), &read_config, &substitutions, &read, &plates, &presets, &is_bbl, &version, nullptr,
                                     LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::Silence);
    std::vector<std::string> names;
    for (const Preset *preset : presets)
        names.push_back(preset->name);
    std::sort(names.begin(), names.end());
    release_PlateData_list(plates);
    for (Preset *preset : presets)
        delete preset;
    REQUIRE(loaded);
    REQUIRE(read.objects.size() == 1);
    CHECK(read.objects[0]->volumes.size() == 3);
    CHECK(read.objects[0]->config.opt_int("wall_loops") == 3);
    CHECK(read_config.opt_float("layer_height") == 0.17);
    REQUIRE(names.size() == 2);
    CHECK(names[0].rfind("My printer removed", 0) == 0);
    CHECK(names[1].rfind("My process", 0) == 0);
}

TEST_CASE("Writing a shared project copy changes nothing of the open project", "[3mf][SharedProjectCopy]")
{
    Project                  project("shared_copy_same");
    const DynamicPrintConfig config   = project.config;
    const DynamicPrintConfig printer  = project.printer.config;
    const ModelObject       &object   = *project.model.objects[0];
    const DynamicPrintConfig settings = object.config.get();
    const auto               ranges   = object.layer_config_ranges.begin()->second.get();
    const auto               design   = project.model.design_info;
    const auto               svg      = object.volumes[2]->emboss_shape->svg_file->file_data;
    const std::string        svg_text = *svg;
    const auto               picture  = object.volumes[0]->texture_displacement_layers[0].image_data;
    const size_t             bytes    = picture->size();
    const auto               model_id = project.model.id();
    const auto               stamp    = static_cast<const ModelConfig &>(object.config).timestamp();
    const std::string        backup   = project.model.get_backup_path();
    const auto               listing  = [&] {
        std::vector<std::string> names;
        for (const auto &entry : fs::recursive_directory_iterator(backup))
            names.push_back(entry.path().string());
        std::sort(names.begin(), names.end());
        return names;
    };
    const std::vector<std::string> before = listing();

    std::string error;
    REQUIRE(project.store((project.folder / "copy.3mf").string(), known_values(), error, project.folder / "work"));

    CHECK(project.config == config);
    CHECK(project.printer.config == printer);
    CHECK(project.printer.user_id == k_place + "-user");
    CHECK(project.printer.file.empty());
    CHECK(project.model.id() == model_id);
    CHECK(project.model.design_info == design);
    CHECK(design->DesignerUserId == k_place + "-designer");
    CHECK(project.model.model_info->metadata_items.size() == 3);
    CHECK(project.model.mk_name == k_place);
    CHECK(object.name == "part " + known_text());
    CHECK(object.input_file == "C:\\" + k_place + "\\object.stl");
    CHECK(object.config.get() == settings);
    CHECK(static_cast<const ModelConfig &>(object.config).timestamp() == stamp);
    CHECK(object.layer_config_ranges.begin()->second.get() == ranges);
    CHECK(object.volumes[0]->source.input_file == "C:\\" + k_place + "\\volume.stl");
    CHECK(object.volumes[0]->texture_displacement_layers[0].image_data == picture);
    CHECK(picture->size() == bytes);
    CHECK(object.volumes[2]->emboss_shape->svg_file->file_data == svg);
    CHECK(*svg == svg_text);
    CHECK(object.volumes[2]->emboss_shape->svg_file->path == "C:\\" + k_place + "\\drawing.svg");
    CHECK(project.model.plates_custom_gcodes.at(0).gcodes[0].extra == "M117 " + known_text());

    // The backup of the open project: the same folder with the same files.
    CHECK(project.model.get_backup_path() == backup);
    std::string theirs;
    boost::nowide::ifstream(backup + "/theirs.txt") >> theirs;
    CHECK(theirs == "backup");
    CHECK(fs::exists(backup + "/Auxiliaries/Others/" + k_place + ".txt"));
    CHECK(before.size() >= 4);
    CHECK(listing() == before);
}

TEST_CASE("A shared project copy with a known value left in it is deleted", "[3mf][SharedProjectCopy]")
{
    Project           project("shared_copy_fails");
    const std::string file = (project.folder / "copy.3mf").string();
    std::string       error;

    // A value the cleaning does not reach: the name of an entry every project has.
    PrivateValues values = known_values();
    values.add("not-in-the-file-1");
    REQUIRE(project.store(file, values, error, project.folder / "work"));
    values.add("3dmodel.model");
    CHECK_FALSE(project.store(file, values, error, project.folder / "work"));
    CHECK(error == "the copy did not pass the check for private values");
    CHECK_FALSE(fs::exists(file));
    CHECK_FALSE(fs::exists(project.folder / "work"));

    // A folder that is there already is somebody else's.
    fs::create_directories(project.folder / "used");
    boost::nowide::ofstream((project.folder / "used" / "x.txt").string()) << "x";
    CHECK_FALSE(project.store(file, known_values(), error, project.folder / "used"));
    CHECK(fs::exists(project.folder / "used" / "x.txt"));
}

TEST_CASE("Private values are found in every spelling and ordinary text is left alone", "[SharedProjectCopy]")
{
    const PrivateValues values = known_values();
    const auto          clean  = [&](std::string text) {
        values.redact(text);
        return text;
    };

    CHECK(clean("a " + k_code + " b") == "a removed b");
    CHECK(clean("a " + boost::algorithm::to_upper_copy(k_code) + " b") == "a removed b");
    CHECK(clean("ip=" + k_ip + ":80") == "ip=removed:80");
    CHECK(clean("\\n" + k_ip) == "\\nremoved");
    CHECK(clean(k_ip + "9") == k_ip + "9");
    CHECK(clean("1" + k_ip) == "1" + k_ip);
    CHECK(clean(k_home + "\\x.stl") == "~\\x.stl");
    CHECK(clean("C:/Users/Made Up/x.stl") == "~/x.stl");
    CHECK(clean("C:\\\\Users\\\\Made Up\\\\x.stl") == "~\\\\x.stl");
    CHECK(clean("file:///C:/Users/Made%20Up/x.stl") == "file:///~/x.stl");

    // The home folder of somebody else, from a project that was made on another computer.
    CHECK(clean("C:\\Users\\Other\\a.stl") == "~\\a.stl");
    CHECK(clean("/home/other/a.stl") == "~/a.stl");
    CHECK(clean("/Users/other/a.stl") == "~/a.stl");
    CHECK(clean("https://example.com/users/other/a") == "https://example.com/users/other/a");
    for (const char *plain : {"G1 X10 Y20 F3000", "nozzle 0.4", "layer_height = 0.2", "at home/office", "", "x"}) {
        INFO(plain);
        CHECK(clean(plain) == plain);
    }

    // Too plain to be told from text.
    PrivateValues weak;
    for (const char *value : {"", "admin", "12345", "password", "100000", "127.0.0.1", "localhost", "2027-01-01", "02.09.01.70"})
        weak.add_address(value);
    weak.add_home("C:\\");
    weak.add_home("/");
    CHECK(weak.size() == 0);

    PrivateValues number;
    number.add("48151623");
    std::string text = "M1 48151623 x1.48151623 148151623 48151623.5";
    CHECK(number.redact(text));
    CHECK(text == "M1 removed x1.48151623 148151623 48151623.5");

    PrivateValues login;
    login.add_address("http://me:s3cret-pass@10.11.12.13:7125/path");
    text = "a s3cret-pass b 10.11.12.13 c";
    CHECK(login.redact(text));
    CHECK(text == "a removed b removed c");
}

TEST_CASE("Private values are read from presets and from the saved printers", "[SharedProjectCopy]")
{
    DynamicPrintConfig config;
    config.set_key_value("print_host", new ConfigOptionString("10.20.30.40"));
    config.set_key_value("printhost_apikey", new ConfigOptionString("AbCdEf0123456789"));
    config.set_key_value("printhost_user", new ConfigOptionString("maker1"));
    PrivateValues values;
    values.add_config(config);
    CHECK(values.found_in("at 10.20.30.40"));
    CHECK(values.found_in("key abcdef0123456789"));
    CHECK_FALSE(values.found_in("maker1"));

    AppConfig app;
    app.set("access_code", "01P00A000000001", "31415926");
    app.set("app", "some_token", "{\"refresh\":\"tok-1234567890\"}");
    app.set("app", "version", "2.5.0.0-made-up");
    PrivateValues saved;
    saved.add_app_config(app);
    CHECK(saved.found_in("01P00A000000001"));
    CHECK(saved.found_in("code 31415926"));
    CHECK(saved.found_in("tok-1234567890"));
    CHECK_FALSE(saved.found_in("2.5.0.0-made-up"));
}

TEST_CASE("Pictures lose their texts and keep their pixels", "[SharedProjectCopy]")
{
    const std::string plain = SharedProjectCopy::strip_image_texts(png_with_text("author"));
    CHECK(plain.find("author") == std::string::npos);
    CHECK(plain.find("tEXt") == std::string::npos);
    CHECK(plain.find("pixels") != std::string::npos);
    CHECK(SharedProjectCopy::strip_image_texts(plain) == plain);

    // FF D8, APP0, APP1 (Exif), a comment, then the scan to the end.
    const std::string head = std::string("\xFF\xD8", 2) + std::string("\xFF\xE0\x00\x06JFIF", 8);
    const std::string exif = std::string("\xFF\xE1\x00\x0A" "ExifGPS!", 12) + std::string("\xFF\xFE\x00\x06Note", 8);
    const std::string scan = std::string("\xFF\xDA\x00\x04..pixels\xFF\xD9", 14);
    CHECK(SharedProjectCopy::strip_image_texts(head + exif + scan) == head + scan);
    CHECK(SharedProjectCopy::strip_image_texts("no picture") == "no picture");
    CHECK(SharedProjectCopy::strip_image_texts("") == "");
}
