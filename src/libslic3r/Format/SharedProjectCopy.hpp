#ifndef slic3r_Format_SharedProjectCopy_hpp_
#define slic3r_Format_SharedProjectCopy_hpp_

// A copy of the open project, as a 3MF, that is handed to a plugin.
//
// The copy is made from copies of the model, the settings and the presets, so the open project does not change. Those
// copies lose everything that says whose project or whose printer it is:
//   * the settings of is_shared_copy_excluded_key() (PrintConfig.hpp), in the project settings, in presets saved in the
//     project, and in the settings of objects, parts, height ranges, materials and plates;
//   * the fields that exist for this computer only: source files of parts, full paths of SVGs, textures and fonts, print
//     history and printer confirmations of plates, prices, the Showcase scenes, links to a Layerling design, the files
//     attached to the project, and the account ids of a loaded file's designer and profile;
//   * in every other text (G-code, notes, names, SVG files ...): the values of PrivateValues, and the home folder of any
//     user.
// The finished file is then read again, and a file that still has one of the known values in it is deleted.

#include "../PrintConfig.hpp"
#include "bbs_3mf.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Slic3r {

class AppConfig;
class Model;
class Preset;
struct ThumbnailData;

namespace SharedProjectCopy {

// Values that must not be in the copy, wherever they are written. Only values that can be told from ordinary text are
// kept: at least six characters, with a digit, a dot or an @ (or 16 characters and more), and no loopback address.
class PrivateValues
{
public:
    // A login, code, serial number, address or account id.
    void add(const std::string &value);
    // A printer's address as it is typed in: the whole, its host, and a password in it.
    void add_address(const std::string &address);
    // The home folder of the user: every spelling of it is replaced by "~".
    void add_home(const std::string &folder);

    // The secret settings of a preset or project.
    void add_config(const DynamicPrintConfig &config);
    // What EdgeSlicer has saved about printers and accounts.
    void add_app_config(const AppConfig &config);

    // Takes the values, and the home folder of any user, out of text. True when something was taken out.
    bool redact(std::string &text) const;
    // True when one of the values is in text.
    bool found_in(const std::string &text) const;

    size_t size() const { return m_patterns.size(); }

private:
    friend class EntryScanner;

    enum class Kind { Anywhere, Word, Digits, Address, Home };
    struct Pattern
    {
        std::string text; // lower case
        Kind        kind;
        int         next; // the next pattern with the same first two characters, -1 for none
    };

    void   add_pattern(const std::string &text, Kind kind);
    void   add_spellings(const std::string &text, Kind kind);
    // Length of the longest pattern at pos, 0 for none.
    size_t match(const std::string &text, size_t pos) const;

    std::vector<Pattern> m_patterns;
    std::vector<int>     m_first; // 65536 entries, by the first two characters
    size_t               m_longest = 0;
};

// Takes the texts and the camera data out of a PNG or JPEG file; the picture itself stays as it is. Other data is returned
// unchanged.
std::string strip_image_texts(const std::string &image);

// For the copies, and for the tests.
void scrub_config(DynamicPrintConfig &config, const PrivateValues &values);
void scrub_model(Model &model, const PrivateValues &values);
void scrub_plate(PlateData &plate, const PrivateValues &values);

// Reads every entry of a 3MF; false when one of the values is in an entry or in its name, or the file cannot be read.
bool verify(const std::string &path, const PrivateValues &values);

struct Params
{
    // The open project. Nothing of it is changed.
    const Model               *model  = nullptr;
    const DynamicPrintConfig  *config = nullptr;
    std::vector<const Preset*> project_presets;
    // Made for this file by PartPlateList::store_to_3mf_structure() without slice results; changed here.
    PlateDataPtrs              plates;
    std::vector<ThumbnailData*> thumbnails;
    std::vector<ThumbnailData*> no_light_thumbnails;
    std::vector<ThumbnailData*> top_thumbnails;
    std::vector<ThumbnailData*> pick_thumbnails;

    // The file to write, and a folder for intermediate files that does not exist yet; the folder is removed again. UTF-8.
    std::string path;
    std::string work_folder;
};

// Writes and verifies the copy. On false there is no file at params.path, and error says why in words that name none of
// the values.
bool store(const Params &params, const PrivateValues &values, std::string &error);

} // namespace SharedProjectCopy
} // namespace Slic3r

#endif // slic3r_Format_SharedProjectCopy_hpp_
