#pragma once

// Copied printers keep receiving the machine G-code updates Edge ships for their parent printer.
// Design: tests/design_printer_gcode_sync.md (PR 1).
//
// A user printer that inherits from a system printer stores only the keys it changed. An unedited
// G-code field is therefore not stored and follows the parent already. This module handles the
// stored ones:
//   - Stale: the stored text is one the parent shipped in the past, unedited. It follows the parent
//     silently in memory at load (the file is not rewritten; the next normal save drops the key).
//   - UpdateAvailable: the stored text is an edit of a past parent text (line similarity >= 0.6),
//     and the parent has changed since. The GUI offers a three-way merge; nothing changes without a
//     click unless the "apply clean G-code updates automatically" preference is on.
//   - UpToDate: an edit of the parent's current text.
//   - Custom: resembles no text the parent shipped. Compare only, never merged.
// Only the copy's current parent printer is searched (owner decision D12).
//
// PR 3: the filament G-code of copied filaments (filament start / end / change extrusion role
// G-code) is classified and followed the same way against the system filament it inherits from
// (D9). Detached printers (no "inherits": the Detach button, Create Printer, or a parent that is
// gone) get a best-matching system printer offered to re-attach to (D8); attach_candidates(). They
// are never re-parented without the user's click.
//
// The history of shipped texts comes from scripts/gen_gcode_history.py: resources/gcode_history/
// <Vendor>.json.z (zlib JSON; a plain <Vendor>.json is read too). A second folder
// (<datadir>/system/gcode_history) is merged in, so a profile update between releases can ship
// the texts it adds (D10).

#include <cstddef>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace Slic3r {

class DynamicPrintConfig;
class Preset;
class PresetCollection;

namespace GcodeSync {

// The machine G-code keys of a printer preset this module looks after.
const std::vector<std::string> &machine_gcode_keys();
// The filament G-code keys of a filament preset (PR 3). They are lists in the config (one value per
// filament); only lists of one value are followed.
const std::vector<std::string> &filament_gcode_keys();
// The keys of a preset of this type (Preset::TYPE_PRINTER or TYPE_FILAMENT; empty for others).
const std::vector<std::string> &gcode_keys(int preset_type);

// The text of a G-code key: the string, or the single value of a one-value list. False when the
// key is missing, of another type, or a list of more than one value.
bool get_gcode(const DynamicPrintConfig &config, const std::string &key, std::string &out);
// Sets the text of a G-code key, keeping its type (a list keeps one value).
void set_gcode(DynamicPrintConfig &config, const std::string &key, const std::string &text);

// CRLF to LF, trailing spaces / tabs removed from every line, trailing blank lines removed (so no
// final newline). Matching is done on decoded config values, never on file bytes.
std::string normalise(const std::string &text);
std::vector<std::string> split_lines(const std::string &normalised);
// Stable (FNV-1a 64, hex) hash of normalise(text).
std::string text_hash(const std::string &text);

// 2 * common lines / (lines of a + lines of b), on normalised texts; 1 for two empty texts.
double line_similarity(const std::string &a, const std::string &b);
// Lines changed between two normalised texts, a changed line counting once.
size_t changed_line_count(const std::string &a, const std::string &b);

// Where a line of a three-way merge result comes from.
enum class Origin : unsigned char {
    Base,           // unchanged on both sides
    Ours,           // the user's change
    Theirs,         // Edge's change
    Both,           // the same change on both sides
    ConflictMarker, // <<<<<<< / ======= / >>>>>>>
    ConflictOurs,   // the user's side of a conflict
    ConflictTheirs, // Edge's side of a conflict
};

struct Diff3Result
{
    bool        clean     = true;
    std::vector<Origin> origin;  // one per line of merged
    std::string merged;          // with git-style conflict markers when !clean; LF line ends, no final newline
    size_t      conflicts = 0;
    size_t      theirs_changed = 0; // lines changed between base and theirs (a changed line counts once)
    size_t      ours_changed   = 0; // lines changed between base and ours
};

// Line-based three-way merge (normalised inputs). Changes on one side apply; the same change on
// both sides applies once; different changes to the same or adjacent lines conflict.
Diff3Result diff3(const std::string &base, const std::string &ours, const std::string &theirs);

// ------------------------------------------------------------------------------------------------
// Side-by-side views: which lines to highlight, and how to scroll panes together.

enum class Highlight : int { None = 0, Yours = 1, System = 2, Conflict = 3 };

struct LineRange
{
    size_t    begin = 0; // first line, 0-based
    size_t    end   = 0; // one past the last line
    Highlight kind  = Highlight::None;
    bool operator==(const LineRange &o) const { return begin == o.begin && end == o.end && kind == o.kind; }
};

struct DiffRanges
{
    std::vector<LineRange> a; // lines of a not in b (removed or changed), with a_kind
    std::vector<LineRange> b; // lines of b not in a (added or changed), with b_kind
};

// The lines two normalised texts do not have in common (a longest common subsequence of lines).
DiffRanges diff_ranges(const std::string &a, const std::string &b, Highlight a_kind, Highlight b_kind);

// The merge result's lines by origin: the user's changes Yours, Edge's (and changes made on both
// sides) System, conflict blocks with their markers Conflict.
std::vector<LineRange> merged_ranges(const Diff3Result &r);

// For each line of a, the line of b shown next to it: its match, or after a change the line
// following the last match. Empty when a is empty; all 0 when b is empty.
std::vector<size_t> line_map(const std::string &a, const std::string &b);

// Shipped G-code texts per vendor, printer and key. Thread safe; vendors load on first use.
class History
{
public:
    History() = default;
    // Folders holding <Vendor>.json.z / <Vendor>.json, in order; texts of later folders are added
    // after the earlier ones' (a newer profile bundle extends the shipped history).
    void add_search_dir(const std::string &dir);
    // Adds one vendor document (the JSON the generator writes). False when it does not parse.
    bool add_vendor_json(const std::string &vendor, const std::string &json_text);
    // The printer's (or filament's, PR 3) texts for the key, oldest first, normalised. Empty when
    // unknown. A filament whose only text is the current one has no entry: that classifies the same.
    std::vector<std::string> texts(const std::string &vendor, const std::string &printer, const std::string &key) const;

    // The history the application uses: <resources>/gcode_history then <datadir>/system/gcode_history.
    static History &app();

private:
    struct Vendor
    {
        std::vector<std::string>                                            texts;
        std::map<std::string, std::map<std::string, std::vector<size_t>>>   printers;
    };
    void ensure_loaded(const std::string &vendor) const;
    bool add_vendor_json_locked(const std::string &vendor, const std::string &json_text) const;

    mutable std::mutex                    m_mutex;
    std::vector<std::string>              m_dirs;
    mutable std::map<std::string, Vendor> m_vendors;
    mutable std::set<std::string>         m_loaded;
};

enum class State {
    Follows,         // not stored, or equal to the parent's current text
    Stale,           // equal to a text the parent shipped before: follows the parent silently
    UpdateAvailable, // an edit of an older parent text; the parent changed since
    UpToDate,        // an edit of the parent's current text
    Custom,          // similarity below the threshold to every parent text
};

// Below this line similarity to every text the parent shipped, a stored field counts as custom (D5).
constexpr double CUSTOM_THRESHOLD = 0.6;

struct FieldStatus
{
    std::string key;
    State       state      = State::Follows;
    double      similarity = 1.;    // to the closest parent text
    std::string user_text;          // the stored value as it is
    std::string parent_text;        // the parent's current value as it is
    size_t      system_lines = 0;   // lines changed between the parent's current text and the user's
    // UpdateAvailable only:
    std::string base;               // the closest past parent text (normalised)
    std::string merged;             // the update applied to the user's text (when clean)
    bool        clean      = false;
    size_t      edge_lines = 0;     // lines Edge changed between base and the current text
    size_t      user_lines = 0;     // lines the user changed between base and their text
};

// One field: the user's value against the parent's current value and the parent's history.
// base_hash (PR 2): text_hash of the shipped text the user's edit was based on, recorded in the
// preset's .info when it was saved. When the parent's history (or its current text) holds that text,
// it is the merge base instead of the closest text; otherwise, and when it is empty, the closest
// text is (copies saved by an older Edge have no hash).
FieldStatus classify(const std::string &key, const std::string &user_text, const std::string &parent_text,
                     const std::vector<std::string> &history, const std::string &base_hash = std::string());

// G-code key -> text_hash of its base (Preset::gcode_bases, the .info lines "gcode_base_<key>").
using BaseHashes = std::map<std::string, std::string>;

// Every machine G-code field of a printer config (or filament G-code field of a filament config,
// by the parent's type) against its system parent. Empty when the parent is not a system preset.
// Fields that follow the parent are left out. bases: the preset's recorded bases, if any.
std::vector<FieldStatus> check_config(const DynamicPrintConfig &config, const Preset &parent, const History &history,
                                      const BaseHashes *bases = nullptr);

// The bases to record when a printer preset is saved (PR 2), for every stored machine G-code field:
//   - not stored before (source_config, the config the edit started from, held the parent's current
//     text): the parent's current text, unless the new text is custom (below the threshold);
//   - stored before with a recorded base: kept, or moved to the parent's current text once the field
//     holds Edge's update (UpToDate); dropped when the field became custom;
//   - stored before without one (older copies): the parent's current text when the field is UpToDate,
//     otherwise nothing (the closest-text search stays the fallback, never frozen into a guess).
// Fields that equal the parent's text are not stored, so they get no entry.
BaseHashes bases_on_save(const DynamicPrintConfig &config, const Preset &parent, const History &history,
                         const BaseHashes &source_bases, const DynamicPrintConfig *source_config);

// A 3MF project just loaded (D7, warning only): the selected printer's machine G-code fields, as the
// project set them, that are an earlier system text (Stale) or an edit of one with an update
// (UpdateAvailable), against the system printer: the selected preset when it is a system one, else
// its system parent. Nothing is changed.
std::vector<FieldStatus> check_loaded_project(const PresetCollection &printers, const History &history);

// What load_printers() changed in memory.
struct LoadEvent
{
    enum class Kind { Followed, AutoMerged };
    std::string printer;  // the preset's name (a filament's with filament set)
    std::string key;
    Kind        kind = Kind::Followed;
    bool        filament = false;
};

// "Keep mine" for (printer, key, parent's current text): such a field is never merged automatically.
using KeptFn = std::function<bool(const std::string &printer, const std::string &key, const std::string &parent_text)>;

// Run on the printer (or filament, PR 3) collection after the user presets are loaded: stale fields follow the
// parent (D4); with auto_apply_clean, clean merges are applied too, except fields the user chose
// to keep (is_kept). In memory only: no file is written. The edited copy of the selected preset is
// kept in step when it holds the same text.
std::vector<LoadEvent> apply_on_load(PresetCollection &printers, const History &history, bool auto_apply_clean,
                                     const KeptFn &is_kept = KeptFn());

// ------------------------------------------------------------------------------------------------
// Detached printers (PR 3, D8)

// A user printer with no system parent: no "inherits" (detached, Create Printer), or one naming a
// preset that is not loaded. Such a printer gets no G-code updates until it is linked again.
bool is_detached(const PresetCollection &printers, const Preset &preset);

struct AttachCandidate
{
    const Preset *preset       = nullptr;
    double        score        = 0.;    // mean line similarity of the copy's non-empty G-code fields to this printer's texts
    size_t        fields       = 0;     // the fields scored
    bool          same_model   = false; // printer_model equal
    bool          same_nozzle  = false; // nozzle_diameter equal
    bool          same_variant = false; // printer_variant equal
    size_t        other_diffs  = 0;     // other settings that differ
    size_t        stale_fields = 0;     // fields equal to an earlier text of this printer: they follow it once linked
    size_t        equal_fields = 0;     // fields equal to its current text: they drop out of the file at the next save
};

// System printers a detached printer could be linked to, best first, all with a score of at least
// CUSTOM_THRESHOLD. Searched: system printers with the same printer_model; when none of them is
// close enough, every system printer of the same vendor (the vendor of those printers, or the
// vendor whose name begins the printer_model, as Create Printer names it: "<vendor> <model>").
// Ranked by score, then same model, same nozzle diameter, same variant, fewest other differences.
// Empty when nothing is close enough.
std::vector<AttachCandidate> attach_candidates(const PresetCollection &printers, const DynamicPrintConfig &config, const History &history);
// How many leading candidates are tied with the first (1 when the first is the clear best, 0 when
// there are none). The user picks among tied ones; nothing picks for them.
size_t tied_count(const std::vector<AttachCandidate> &candidates);

// Links a detached printer's config to a system printer, as an edit of the config: "inherits" is
// set, and fields that are an earlier text of that printer, unedited, take its current text (what
// the next start would do anyway). Edited fields keep their text. Saving the printer then stores
// only what differs from the system printer. Returns the keys that took the system text.
std::vector<std::string> link_to_system(DynamicPrintConfig &config, const Preset &system_printer, const History &history);

} // namespace GcodeSync
} // namespace Slic3r
