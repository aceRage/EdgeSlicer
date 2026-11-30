// Project page metadata round trip (MakerWorld parity P1, 2026-11-30): model-level <metadata>
// text keeps its exact value through any number of save / load cycles, a MakerWorld file keeps
// its designer id and creation date, and the MakerWorld ids pass through.

#include <catch2/catch.hpp>

#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Semver.hpp"
#include "libslic3r/Time.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/miniz_extension.hpp"

#include <boost/filesystem.hpp>

#include <map>
#include <regex>
#include <vector>

using namespace Slic3r;
namespace fs = boost::filesystem;

namespace {

fs::path scratch_dir(const std::string &name)
{
    const fs::path dir = fs::temp_directory_path() / fs::unique_path("snorca_meta_" + name + "_%%%%-%%%%");
    fs::create_directories(dir);
    return dir;
}

std::map<std::string, std::string> zip_entries(const std::string &zip_path)
{
    std::map<std::string, std::string> out;
    mz_zip_archive archive;
    mz_zip_zero_struct(&archive);
    if (!open_zip_reader(&archive, zip_path))
        return out;
    const mz_uint n = mz_zip_reader_get_num_files(&archive);
    for (mz_uint i = 0; i < n; ++i) {
        mz_zip_archive_file_stat st;
        if (!mz_zip_reader_file_stat(&archive, i, &st) || mz_zip_reader_is_file_a_directory(&archive, i))
            continue;
        size_t size = 0;
        void  *data = mz_zip_reader_extract_to_heap(&archive, i, &size, 0);
        if (data != nullptr) {
            out[st.m_filename].assign(static_cast<const char *>(data), size);
            mz_free(data);
        }
    }
    close_zip_reader(&archive);
    return out;
}

bool write_zip(const std::string &zip_path, const std::map<std::string, std::string> &entries)
{
    mz_zip_archive archive;
    mz_zip_zero_struct(&archive);
    if (!open_zip_writer(&archive, zip_path))
        return false;
    bool ok = true;
    for (const auto &e : entries)
        ok = ok && mz_zip_writer_add_mem(&archive, e.first.c_str(), e.second.data(), e.second.size(), MZ_DEFAULT_COMPRESSION);
    ok = ok && mz_zip_writer_finalize_archive(&archive);
    close_zip_writer(&archive);
    return ok;
}

const char *ROOT_MODEL = "3D/3dmodel.model";

// The raw element text of a root-model <metadata name="key">, or "<absent>".
std::string raw_metadata(const std::string &zip_path, const std::string &key)
{
    const std::string xml = zip_entries(zip_path)[ROOT_MODEL];
    const std::regex  re("<metadata name=\"" + key + "\">([^<]*)</metadata>");
    std::smatch       m;
    return std::regex_search(xml, m, re) ? m[1].str() : std::string("<absent>");
}

// Replace the root model's metadata block with `items` (raw element text, written as given).
bool set_raw_metadata(const std::string &zip_path, const std::vector<std::pair<std::string, std::string>> &items)
{
    auto        entries = zip_entries(zip_path);
    std::string xml     = entries[ROOT_MODEL];
    const size_t resources = xml.find(" <resources>");
    if (resources == std::string::npos)
        return false;
    std::string head = std::regex_replace(xml.substr(0, resources), std::regex(" <metadata name=\"[^\"]*\">[^<]*</metadata>\n"), "");
    for (const auto &item : items)
        head += " <metadata name=\"" + item.first + "\">" + item.second + "</metadata>\n";
    entries[ROOT_MODEL] = head + xml.substr(resources);
    return write_zip(zip_path, entries);
}

DynamicPrintConfig project_config()
{
    DynamicPrintConfig cfg = DynamicPrintConfig::full_print_config();
    for (const std::string &key : cfg.keys())
        if (const ConfigOption *opt = cfg.option(key); opt != nullptr && opt->type() == coEnums) {
            cfg.erase(key);
            cfg.option(key, true);
        }
    cfg.set_num_extruders(1);
    cfg.set_num_filaments(1);
    cfg.option<ConfigOptionFloats>("nozzle_diameter")->values  = {0.4};
    cfg.option<ConfigOptionStrings>("filament_colour")->values = {"#FF0000"};
    cfg.set_key_value("printer_model", new ConfigOptionString("Bambu Lab P1S"));
    return cfg;
}

void one_cube(Model &model)
{
    ModelObject *object = model.add_object();
    object->name        = "cube";
    object->add_volume(make_cube(20., 20., 20.));
    object->add_instance();
    object->ensure_on_bed();
}

bool store(const fs::path &path, Model &model, DynamicPrintConfig &cfg)
{
    const std::string p = path.string();
    StoreParams       sp;
    sp.path     = p.c_str();
    sp.model    = &model;
    sp.config   = &cfg;
    sp.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
    return store_bbs_3mf(sp);
}

bool load(const fs::path &path, Model &model)
{
    DynamicPrintConfig        config;
    ConfigSubstitutionContext ctxt{ForwardCompatibilitySubstitutionRule::EnableSilent};
    PlateDataPtrs             plates;
    std::vector<Preset *>     presets;
    bool                      is_bbl = false;
    Semver                    version;
    const bool ok = load_bbs_3mf(path.string().c_str(), &config, &ctxt, &model, &plates, &presets, &is_bbl, &version, nullptr,
                                 LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances |
                                     LoadStrategy::Silence);
    release_PlateData_list(plates);
    for (Preset *preset : presets)
        delete preset;
    return ok;
}

std::string pass_through(const Model &model, const std::string &key)
{
    if (!model.model_info)
        return "<no model_info>";
    auto it = model.model_info->metadata_items.find(key);
    return it == model.model_info->metadata_items.end() ? std::string("<absent>") : it->second;
}

// Text a MakerWorld description really carries: HTML, a literal entity, ampersands, quotes.
const std::string TITLE       = "Bracket &lt;M3&gt; & Nut's \"v2\"";
const std::string DESCRIPTION = "<p>M3 &lt;10 mm &amp; washers</p>\n<p style=\"color:#ff0000\">Don't</p>";
const std::string DESIGNER    = "Jane & Co";
const std::string PROFILE     = "0.2mm &lt;fast&gt; & strong";
const std::string PROFILE_DSC = "Use PLA & PETG <b>only</b>";

// How Bambu Studio / MakerWorld write a text field: xml_escape into the map, xml_escape again.
std::string bambu_field(const std::string &text) { return xml_escape(xml_escape(text)); }

std::vector<std::pair<std::string, std::string>> makerworld_metadata(const std::string &application)
{
    return {{"Application", application},
            {"BambuStudio:3mfVersion", "1"},
            {"Title", bambu_field(TITLE)},
            {"Description", bambu_field(DESCRIPTION)},
            {"Designer", bambu_field(DESIGNER)},
            {"DesignerUserId", "1234567890"},
            {"License", bambu_field("BY-NC-SA")},
            {"Origin", bambu_field("original")},
            {"CreationDate", "2025-03-14"},
            {"ModificationDate", "2025-04-01"},
            {"ProfileTitle", bambu_field(PROFILE)},
            {"ProfileDescription", bambu_field(PROFILE_DSC)},
            {"ProfileCover", bambu_field("Auxiliaries/Profile Pictures/cover.png")},
            {"ProfileUserId", "555"},
            {"ProfileUserName", xml_escape(DESIGNER)},
            {"DesignModelId", "987654"},
            {"DesignProfileId", "112233"},
            {"DesignRegion", "Global"},
            {"MakerLab", "Name Tag Maker"},
            {"MakerLabVersion", "1.2"}};
}

void check_makerworld_values(const Model &model)
{
    REQUIRE(model.model_info);
    CHECK(model.model_info->model_name == TITLE);
    CHECK(model.model_info->description == DESCRIPTION);
    CHECK(model.model_info->license == "BY-NC-SA");
    CHECK(model.model_info->origin == "original");
    REQUIRE(model.design_info);
    CHECK(model.design_info->Designer == DESIGNER);
    CHECK(model.design_info->DesignerUserId == "1234567890");
    REQUIRE(model.profile_info);
    CHECK(model.profile_info->ProfileTile == PROFILE);
    CHECK(model.profile_info->ProfileDescription == PROFILE_DSC);
    CHECK(model.profile_info->ProfileCover == "Auxiliaries/Profile Pictures/cover.png");
    CHECK(model.profile_info->ProfileUserId == "555");
    CHECK(model.profile_info->ProfileUserName == DESIGNER);
    CHECK(pass_through(model, "DesignModelId") == "987654");
    CHECK(pass_through(model, "DesignProfileId") == "112233");
    CHECK(pass_through(model, "DesignRegion") == "Global");
    CHECK(pass_through(model, "MakerLab") == "Name Tag Maker");
    CHECK(pass_through(model, "MakerLabVersion") == "1.2");
    CHECK(pass_through(model, "CreationDate") == "2025-03-14");
}

// What Bambu Studio's reader makes of an element text: expat, then xml_unescape (&lt; &gt; &amp;).
std::string as_bambu_studio_reads(const std::string &raw) { return xml_unescape(bbs_3mf_metadata_inner_unescape(raw)); }

} // namespace

TEST_CASE("3MF metadata: a MakerWorld file survives three save and load cycles", "[3mf][ProjectPage]")
{
    const fs::path dir = scratch_dir("mw");
    set_temporary_dir(dir.string());
    DynamicPrintConfig cfg = project_config();

    Model seed;
    one_cube(seed);
    const fs::path fixture = dir / "makerworld.3mf";
    REQUIRE(store(fixture, seed, cfg));
    REQUIRE(set_raw_metadata(fixture.string(), makerworld_metadata("BambuStudio-02.09.02.62")));

    Model model;
    REQUIRE(load(fixture, model));
    check_makerworld_values(model);

    const std::string today = Utils::utc_timestamp(Utils::get_current_time_utc()).substr(0, 10);
    for (int cycle = 1; cycle <= 3; ++cycle) {
        const fs::path next = dir / ("cycle" + std::to_string(cycle) + ".3mf");
        REQUIRE(store(next, model, cfg));
        INFO("cycle " << cycle);
        CHECK(raw_metadata(next.string(), "DesignerUserId") == "1234567890");
        CHECK(raw_metadata(next.string(), "CreationDate") == "2025-03-14");
        CHECK(raw_metadata(next.string(), "ModificationDate") == today);
        CHECK(raw_metadata(next.string(), "edgeslicer_metadata_escape") == "2");
        // Bambu Studio reads our file to the same text (it decodes a second level too).
        CHECK(as_bambu_studio_reads(raw_metadata(next.string(), "Description")) == DESCRIPTION);
        CHECK(as_bambu_studio_reads(raw_metadata(next.string(), "ProfileTitle")) == PROFILE);
        Model back;
        REQUIRE(load(next, back));
        check_makerworld_values(back);
        model = std::move(back);
    }

    boost::system::error_code ec;
    fs::remove_all(dir, ec);
}

TEST_CASE("3MF metadata: our own entity text keeps its exact value", "[3mf][ProjectPage]")
{
    const fs::path dir = scratch_dir("own");
    set_temporary_dir(dir.string());
    DynamicPrintConfig cfg = project_config();

    // One model carries every case (each field a different mix), so three cycles stay fast.
    const std::string all = "< | &lt; | &amp; | &amp;lt; | ' | \" | Chris's | &nbsp; | a & b < c > d | &#39; &quot; &apos;";
    const std::string rev = "&apos; &quot; &#39; | > & < | &amp;amp; | Don't";
    Model model;
    one_cube(model);
    model.model_info                                  = std::make_shared<ModelInfo>();
    model.model_info->model_name                      = all;
    model.model_info->description                     = "<p>" + all + "</p>\n<p>" + rev + "</p>";
    model.model_info->metadata_items["DesignModelId"] = "US&lt;x&gt;&amp;" + rev;
    model.SetDesigner(rev, "");
    model.profile_info                     = std::make_shared<ModelProfileInfo>();
    model.profile_info->ProfileTile        = all;
    model.profile_info->ProfileDescription = rev;
    for (int cycle = 1; cycle <= 3; ++cycle) {
        INFO("cycle " << cycle);
        const fs::path path = dir / ("own_" + std::to_string(cycle) + ".3mf");
        REQUIRE(store(path, model, cfg));
        CHECK(as_bambu_studio_reads(raw_metadata(path.string(), "Title")) == all);
        Model back;
        REQUIRE(load(path, back));
        REQUIRE(back.model_info);
        CHECK(back.model_info->model_name == all);
        CHECK(back.model_info->description == "<p>" + all + "</p>\n<p>" + rev + "</p>");
        CHECK(pass_through(back, "DesignModelId") == "US&lt;x&gt;&amp;" + rev);
        REQUIRE(back.design_info);
        CHECK(back.design_info->Designer == rev);
        REQUIRE(back.profile_info);
        CHECK(back.profile_info->ProfileTile == all);
        CHECK(back.profile_info->ProfileDescription == rev);
        model = std::move(back);
    }

    boost::system::error_code ec;
    fs::remove_all(dir, ec);
}

TEST_CASE("3MF metadata: a new project gets a creation date and never a designer id", "[3mf][ProjectPage]")
{
    const fs::path dir = scratch_dir("new");
    set_temporary_dir(dir.string());
    DynamicPrintConfig cfg = project_config();
    const std::string  today = Utils::utc_timestamp(Utils::get_current_time_utc()).substr(0, 10);

    Model model;
    one_cube(model);
    const fs::path path = dir / "new.3mf";
    REQUIRE(store(path, model, cfg));
    CHECK(raw_metadata(path.string(), "CreationDate") == today);
    CHECK(raw_metadata(path.string(), "ModificationDate") == today);
    CHECK(raw_metadata(path.string(), "DesignerUserId").empty());
    // No profile keys appear in a project that never had any.
    CHECK(raw_metadata(path.string(), "ProfileTitle") == "<absent>");

    SECTION("changing the designer of a MakerWorld file drops its designer id") {
        REQUIRE(set_raw_metadata(path.string(), makerworld_metadata("BambuStudio-02.09.02.62")));
        Model mw;
        REQUIRE(load(path, mw));
        REQUIRE(mw.design_info);
        CHECK(mw.design_info->DesignerUserId == "1234567890");
        mw.SetDesigner("Somebody else", "");
        const fs::path changed = dir / "changed.3mf";
        REQUIRE(store(changed, mw, cfg));
        CHECK(raw_metadata(changed.string(), "DesignerUserId").empty());
        CHECK(raw_metadata(changed.string(), "CreationDate") == "2025-03-14");
    }

    boost::system::error_code ec;
    fs::remove_all(dir, ec);
}

TEST_CASE("3MF metadata: files from EdgeSlicer 2.4.0.0 .. 2.4.9.8 carry one entity level", "[3mf][ProjectPage]")
{
    CHECK(bbs_3mf_metadata_single_level(std::string(SLIC3R_APP_NAME) + "-2.4.9.8", false));
    CHECK(bbs_3mf_metadata_single_level(std::string(SLIC3R_APP_NAME) + "-2.4.0.0", false));
    CHECK_FALSE(bbs_3mf_metadata_single_level(std::string(SLIC3R_APP_NAME) + "-2.4.9.8", true));
    CHECK_FALSE(bbs_3mf_metadata_single_level(std::string(SLIC3R_APP_NAME) + "-2.3.8.5", false));
    CHECK_FALSE(bbs_3mf_metadata_single_level("BambuStudio-02.09.02.62", false));
    CHECK_FALSE(bbs_3mf_metadata_single_level("OrcaSlicer-2.3.1", false));
    CHECK_FALSE(bbs_3mf_metadata_single_level("", false));

    const fs::path dir = scratch_dir("legacy");
    set_temporary_dir(dir.string());
    DynamicPrintConfig cfg = project_config();
    Model seed;
    one_cube(seed);
    const fs::path path = dir / "legacy.3mf";
    REQUIRE(store(path, seed, cfg));

    SECTION("a 2.4.9.8 file (one level) reads exactly") {
        REQUIRE(set_raw_metadata(path.string(), {{"Application", std::string(SLIC3R_APP_NAME) + "-2.4.9.8"}, {"BambuStudio:3mfVersion", "1"},
                                                 {"Title", xml_escape(TITLE)},
                                                 {"Description", xml_escape(DESCRIPTION)}}));
        Model back;
        REQUIRE(load(path, back));
        REQUIRE(back.model_info);
        CHECK(back.model_info->model_name == TITLE);
        CHECK(back.model_info->description == DESCRIPTION);
    }
    SECTION("a 2.3.8.5 file (two levels, as Bambu Studio) reads exactly") {
        REQUIRE(set_raw_metadata(path.string(), {{"Application", std::string(SLIC3R_APP_NAME) + "-2.3.8.5"}, {"BambuStudio:3mfVersion", "1"},
                                                 {"Title", bambu_field(TITLE)},
                                                 {"Description", bambu_field(DESCRIPTION)}}));
        Model back;
        REQUIRE(load(path, back));
        REQUIRE(back.model_info);
        CHECK(back.model_info->model_name == TITLE);
        CHECK(back.model_info->description == DESCRIPTION);
    }

    boost::system::error_code ec;
    fs::remove_all(dir, ec);
}
