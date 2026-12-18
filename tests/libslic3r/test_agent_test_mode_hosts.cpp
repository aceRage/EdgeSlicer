#include <catch2/catch.hpp>

#include "libslic3r/AgentTestMode.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Utils.hpp"

#include "../fff_print/test_data.hpp"

#include <boost/filesystem.hpp>

#include <fstream>
#include <iterator>
#include <memory>
#include <string>

using namespace Slic3r;
namespace fs = boost::filesystem;

// Edge, owner decision D2 (2026-12-18): a test copy in agent test mode never has a system printer preset that carries
// a printer address, URL, credential, certificate file, port name or serial number. Vendors installed into its data
// folder (preset_add_system copies them from resources into <datadir>/system) are loaded the way the app loads them
// (load_presets over the data folder); the blanking happens on that load path, so it holds after a restart too,
// for a value a preset inherits from its parent, and for a user printer that inherits a system one.

namespace {

void copy_tree(const fs::path &from, const fs::path &to)
{
    fs::create_directories(to);
    for (fs::recursive_directory_iterator it(from), end; it != end; ++it) {
        const fs::path rel = fs::relative(it->path(), from);
        if (fs::is_directory(it->path()))
            fs::create_directories(to / rel);
        else
            fs::copy_file(it->path(), to / rel, fs::copy_option::overwrite_if_exists);
    }
}

void write_user_printer(const fs::path &datadir, const std::string &name, const std::string &parent, const std::string &host)
{
    const fs::path folder = datadir / PRESET_USER_DIR / DEFAULT_USER_FOLDER_NAME / PRESET_PRINTER_NAME;
    fs::create_directories(folder);
    std::ofstream out((folder / (name + ".json")).string(), std::ios::binary);
    out << R"({"type":"machine","name":")" << name << R"(","from":"User","version":"2.0.0.0","inherits":")" << parent << '"';
    if (!host.empty())
        out << R"(,"print_host":")" << host << '"';
    out << "}";
}

std::string read_file(const fs::path &file)
{
    std::ifstream in(file.string(), std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

struct ScratchDataDir
{
    fs::path    root;
    std::string saved = data_dir();
    ScratchDataDir()
    {
        root = fs::temp_directory_path() / fs::unique_path("agent_hosts_%%%%-%%%%");
        const fs::path profiles = fs::path(TEST_DATA_DIR) / ".." / ".." / "resources" / "profiles";
        const fs::path system   = root / PRESET_SYSTEM_DIR;
        fs::create_directories(system);
        // Volumic (26 printers with a LAN print_host) and Artillery (6), as preset_add_system installs them.
        for (const char *vendor : {PresetBundle::ORCA_FILAMENT_LIBRARY, "Volumic", "Artillery"}) {
            fs::copy_file(profiles / (std::string(vendor) + ".json"), system / (std::string(vendor) + ".json"));
            copy_tree(profiles / vendor, system / vendor);
        }
        write_user_printer(root, "EXO42 inherited host", "EXO42 (0.4 nozzle)", "");
        write_user_printer(root, "EXO42 own host", "EXO42 (0.4 nozzle)", "192.0.2.1");
        set_data_dir(root.string());
    }
    ~ScratchDataDir()
    {
        set_data_dir(saved);
        boost::system::error_code ec;
        fs::remove_all(root, ec);
    }
};

std::unique_ptr<PresetBundle> load(bool agent_test_mode)
{
    AgentTestMode::ScopedForTests mode(agent_test_mode);
    auto      bundle = std::make_unique<PresetBundle>();
    AppConfig app_config;
    bundle->load_presets(app_config, ForwardCompatibilitySubstitutionRule::EnableSilent);
    return bundle;
}

size_t presets_with_host_values(PresetBundle &bundle, bool system)
{
    size_t count = 0;
    for (const Preset &preset : bundle.printers) {
        if (preset.is_system != system)
            continue;
        for (const std::string &key : PresetBundle::printer_host_address_keys())
            if (const auto *opt = preset.config.option<ConfigOptionString>(key); opt != nullptr && !opt->value.empty()) {
                ++count;
                break;
            }
    }
    return count;
}

std::string host_of(PresetBundle &bundle, const std::string &name)
{
    const Preset *preset = bundle.printers.find_preset(name, false);
    REQUIRE(preset != nullptr);
    return preset->config.opt_string("print_host");
}

} // namespace

TEST_CASE("agent test mode: installed system printers carry no printer address", "[AgentTestMode][Presets]")
{
    ScratchDataDir scratch;
    const fs::path exo42 = scratch.root / PRESET_SYSTEM_DIR / "Volumic" / "machine" / "EXO42 (0.4 nozzle).json";
    const std::string file_before = read_file(exo42);
    REQUIRE(file_before.find("192.168.0.60") != std::string::npos);

    // A normal start keeps the vendors' values: this is what agent test mode changes.
    {
        auto normal = load(false);
        CHECK(presets_with_host_values(*normal, true) >= 20);
        CHECK(host_of(*normal, "EXO42 (0.4 nozzle)") == "192.168.0.60");
        CHECK(host_of(*normal, "EXO42 inherited host") == "192.168.0.60");
    }

    auto test_copy = load(true);
    // Every resolved system printer, a value it inherits included, has every address key empty.
    size_t system_printers = 0;
    for (const Preset &preset : test_copy->printers) {
        if (!preset.is_system)
            continue;
        ++system_printers;
        for (const std::string &key : PresetBundle::printer_host_address_keys()) {
            INFO(preset.name << " " << key);
            if (const auto *opt = preset.config.option<ConfigOptionString>(key))
                CHECK(opt->value.empty());
        }
    }
    CHECK(system_printers > 20);
    CHECK(presets_with_host_values(*test_copy, true) == 0);
    // host_type is a kind, not a destination, and stays.
    CHECK(test_copy->printers.find_preset("EXO42 (0.4 nozzle)", false)->config.opt_serialize("host_type") == "esp3d");

    // A user printer inherits the blank; one that sets its own host (the launcher's seeded send preset) keeps it.
    CHECK(host_of(*test_copy, "EXO42 inherited host").empty());
    CHECK(host_of(*test_copy, "EXO42 own host") == "192.0.2.1");

    // Selecting the printer gives the edited copy the blank too.
    REQUIRE(test_copy->printers.select_preset_by_name("EXO42 (0.4 nozzle)", true));
    CHECK(test_copy->printers.get_edited_preset().config.opt_string("print_host").empty());

    // The files are not rewritten: a later load does it again (a restart of the copy), and a normal start is unchanged.
    CHECK(read_file(exo42) == file_before);
    auto restarted = load(true);
    CHECK(presets_with_host_values(*restarted, true) == 0);
}
