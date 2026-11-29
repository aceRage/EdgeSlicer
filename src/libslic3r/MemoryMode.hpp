#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

// Low RAM slicing mode (tests/design_low_memory_slicing.md). One app-wide setting, Auto / Normal / Low RAM:
// Preferences > Slicing ("memory_mode" in the app config) and `--memory-mode` on the command line.
// Low RAM keeps less in memory. It never changes the G-code: everything it does only drops data after the
// G-code is written, or caps how many threads slice at once (proved identical by the G-code gate).
//
// PR 1 holds the setting, its Auto rule, the slicing thread cap and the earlier memory guard threshold.
// PR 2 releases a finished plate's layers and moves (Print::release_slice_data(), GCodeProcessorResult::
// release_moves()). PR 3: the undo budget (undo_memory_limit_for_mode()), no auto slicing, and a preview that leaves
// travel out while travel is hidden (libvgcode::convert(..., skip_travels)); those follow the setting as it is now
// (low_memory_mode_for_config_value()).

namespace Slic3r {

enum class MemoryMode {
    Auto,   // Low RAM on PCs with LOW_RAM_AUTO_MAX_BYTES of RAM or less, Normal above
    Normal,
    Low,
};

// app_config key; the values are the memory_mode_key() strings. Absent or unknown: Auto.
constexpr const char *MEMORY_MODE_CONFIG_KEY = "memory_mode";

// Auto picks Low RAM at or below this much physical RAM (8 GiB; an "8 GB" PC reports a little less).
constexpr uint64_t LOW_RAM_AUTO_MAX_BYTES = 8ULL * 1024 * 1024 * 1024;

// "auto", "normal", "low".
const char *memory_mode_key(MemoryMode mode);
// Accepts the keys above, ignoring case, plus "low_ram" / "low-ram" / "lowram". False for anything else.
bool parse_memory_mode(const std::string &value, MemoryMode &out);
// The app_config value as a mode: an empty or unknown value is Auto.
MemoryMode memory_mode_from_config_value(const std::string &value);

// Whether `setting` means Low RAM on a PC with `total_ram_bytes` of physical RAM. Auto with an unknown
// RAM size (0) stays Normal.
bool resolve_low_memory(MemoryMode setting, uint64_t total_ram_bytes);

// Slicing threads in Low RAM: max(2, min(cores, RAM in GiB / 2)). 0 cores (unknown) counts as 2.
// Fewer threads at once means less per-thread scratch memory; the G-code does not depend on it.
unsigned int low_ram_thread_cap(unsigned int cores, uint64_t total_ram_bytes);

// The Low RAM memory guard threshold never goes above this (1 GiB).
constexpr uint64_t LOW_RAM_GUARD_CAP_BYTES = 1024ULL * 1024 * 1024;

// Memory guard threshold: default_bytes in Normal; in Low RAM max(default_bytes, min(10 % of the physical RAM,
// 1 GiB)), so the warning comes a little before Windows starts paging: 512 MB on 4 GB, 819 MB on 8 GB, and
// 1 GiB from about 10 GB of RAM up.
size_t memory_guard_threshold_for_mode(bool low_memory, uint64_t total_ram_bytes, size_t default_bytes);

// Undo / redo memory budget (PR 3, D7). Normal: min(10 % of the RAM, 1 GiB), the stack's own default.
// Low RAM: min(5 % of the RAM, 256 MiB), so heavy mesh edits keep fewer undo steps.
constexpr uint64_t NORMAL_UNDO_CAP_BYTES  = 1024ULL * 1024 * 1024;
constexpr uint64_t LOW_RAM_UNDO_CAP_BYTES = 256ULL * 1024 * 1024;
size_t undo_memory_limit_for_mode(bool low_memory, uint64_t total_ram_bytes);

// Whether an app_config "memory_mode" value means Low RAM on this PC, without touching the process-wide
// state below (which a slice sets when it starts). For the GUI parts that follow the setting as it is now:
// the undo budget, the auto-slice switch and the preview.
bool low_memory_mode_for_config_value(const std::string &value);

// ---- Process-wide state -------------------------------------------------------------------------------
// Set from the GUI (each time a slice starts, from the Preferences value) or from the CLI (--memory-mode).
// Resolves Auto against total_physical_memory() and logs the result once per change.
void       set_memory_mode(MemoryMode setting);
MemoryMode memory_mode_setting();
// True when the active setting resolves to Low RAM on this PC.
bool       low_memory_mode();

// A thread count the next LowMemoryThreadCap applies whatever the mode (0 = none): the CLI's
// --max-slicing-threads, for gate runs that prove the cap leaves the G-code alone on a PC whose Low RAM
// cap would be "all cores".
void         set_forced_slicing_thread_cap(unsigned int threads);
unsigned int forced_slicing_thread_cap();

// The thread cap the current state asks for: the forced cap if any, else low_ram_thread_cap() in Low RAM
// (0 when it is not below the core count), else 0.
unsigned int active_slicing_thread_cap();

// Holds a tbb::global_control(max_allowed_parallelism) for its lifetime when active_slicing_thread_cap()
// asks for one; does nothing otherwise. Create it on the thread that runs the slice, for the slice only.
class SlicingThreadCap
{
public:
    SlicingThreadCap();
    ~SlicingThreadCap();
    SlicingThreadCap(const SlicingThreadCap &)            = delete;
    SlicingThreadCap &operator=(const SlicingThreadCap &) = delete;
    // The cap in force (0 = none).
    unsigned int threads() const { return m_threads; }

private:
    struct Control;
    std::unique_ptr<Control> m_control;
    unsigned int             m_threads{0};
};

} // namespace Slic3r
