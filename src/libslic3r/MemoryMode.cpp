#include "MemoryMode.hpp"
#include "libslic3r/AsciiCtype.hpp"

#include "Utils.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <thread>

#include <boost/log/trivial.hpp>

#include <tbb/global_control.h>

namespace Slic3r {

const char *memory_mode_key(MemoryMode mode)
{
    switch (mode) {
    case MemoryMode::Normal: return "normal";
    case MemoryMode::Low:    return "low";
    case MemoryMode::Auto:
    default:                 return "auto";
    }
}

bool parse_memory_mode(const std::string &value, MemoryMode &out)
{
    std::string key;
    key.reserve(value.size());
    for (char c : value)
        if (c != ' ' && c != '-' && c != '_')
            key.push_back(char(Slic3r::ascii_tolower(static_cast<unsigned char>(c))));
    if (key == "auto")
        out = MemoryMode::Auto;
    else if (key == "normal")
        out = MemoryMode::Normal;
    else if (key == "low" || key == "lowram")
        out = MemoryMode::Low;
    else
        return false;
    return true;
}

MemoryMode memory_mode_from_config_value(const std::string &value)
{
    MemoryMode mode = MemoryMode::Auto;
    return parse_memory_mode(value, mode) ? mode : MemoryMode::Auto;
}

bool resolve_low_memory(MemoryMode setting, uint64_t total_ram_bytes)
{
    switch (setting) {
    case MemoryMode::Low:    return true;
    case MemoryMode::Normal: return false;
    case MemoryMode::Auto:
    default:                 return total_ram_bytes > 0 && total_ram_bytes <= LOW_RAM_AUTO_MAX_BYTES;
    }
}

unsigned int low_ram_thread_cap(unsigned int cores, uint64_t total_ram_bytes)
{
    const uint64_t     gib        = 1024ULL * 1024 * 1024;
    // RAM rounded to whole GiB: an "8 GB" PC reports about 7.8 GiB and should get 4 threads, not 3.
    const uint64_t     by_ram     = (total_ram_bytes + gib / 2) / gib / 2;
    const unsigned int core_count = std::max(cores, 2u);
    const uint64_t     cap        = std::min<uint64_t>(core_count, by_ram);
    return unsigned(std::max<uint64_t>(2, cap));
}

size_t memory_guard_threshold_for_mode(bool low_memory, uint64_t total_ram_bytes, size_t default_bytes)
{
    if (!low_memory)
        return default_bytes;
    // 10 % of the RAM, capped at 1 GiB, never below the Normal threshold. PR 1's uncapped 15 % warned whenever less
    // than 9.6 GB was available on a 64 GB PC, far from running out, and stopped hub slices at 1.2 GB on an 8 GB one.
    const uint64_t ten_percent = total_ram_bytes / 10;
    const uint64_t capped      = std::min<uint64_t>(ten_percent, LOW_RAM_GUARD_CAP_BYTES);
    return size_t(std::max<uint64_t>(default_bytes, capped));
}

size_t undo_memory_limit_for_mode(bool low_memory, uint64_t total_ram_bytes)
{
    return low_memory ? size_t(std::min<uint64_t>(total_ram_bytes / 20, LOW_RAM_UNDO_CAP_BYTES))
                      : size_t(std::min<uint64_t>(total_ram_bytes / 10, NORMAL_UNDO_CAP_BYTES));
}

bool low_memory_mode_for_config_value(const std::string &value)
{
    return resolve_low_memory(memory_mode_from_config_value(value), uint64_t(total_physical_memory()));
}

// ---- Process-wide state -------------------------------------------------------------------------------

namespace {
std::atomic<int>          s_memmode_setting{int(MemoryMode::Auto)};
std::atomic<bool>         s_memmode_low{false};
std::atomic<bool>         s_memmode_set{false};
std::atomic<unsigned int> s_memmode_forced_cap{0};

uint64_t memmode_ram_bytes() { return uint64_t(total_physical_memory()); }
unsigned int memmode_hardware_cores() { return std::thread::hardware_concurrency(); }
} // namespace

void set_memory_mode(MemoryMode setting)
{
    const uint64_t ram  = memmode_ram_bytes();
    const bool     low  = resolve_low_memory(setting, ram);
    const int      prev = s_memmode_setting.exchange(int(setting));
    const bool     was_low = s_memmode_low.exchange(low);
    if (!s_memmode_set.exchange(true) || prev != int(setting) || was_low != low)
        BOOST_LOG_TRIVIAL(info) << "Memory mode: setting " << memory_mode_key(setting) << ", " << (low ? "Low RAM mode" : "Normal")
                                << " (RAM " << (ram / (1024 * 1024)) << " MB, " << memmode_hardware_cores() << " threads"
                                << (low ? ", slicing threads capped at " + std::to_string(low_ram_thread_cap(memmode_hardware_cores(), ram)) : std::string())
                                << ")";
}

MemoryMode memory_mode_setting() { return MemoryMode(s_memmode_setting.load()); }

bool low_memory_mode()
{
    // Before anything set the mode (a test, a tool), Auto against this PC.
    if (!s_memmode_set.load())
        return resolve_low_memory(MemoryMode::Auto, memmode_ram_bytes());
    return s_memmode_low.load();
}

void         set_forced_slicing_thread_cap(unsigned int threads) { s_memmode_forced_cap.store(threads); }
unsigned int forced_slicing_thread_cap() { return s_memmode_forced_cap.load(); }

unsigned int active_slicing_thread_cap()
{
    if (const unsigned int forced = forced_slicing_thread_cap(); forced > 0)
        return forced;
    if (!low_memory_mode())
        return 0;
    const unsigned int cores = memmode_hardware_cores();
    const unsigned int cap   = low_ram_thread_cap(cores, memmode_ram_bytes());
    return (cores == 0 || cap < cores) ? cap : 0;
}

struct SlicingThreadCap::Control
{
    explicit Control(unsigned int threads) : control(tbb::global_control::max_allowed_parallelism, threads) {}
    tbb::global_control control;
};

SlicingThreadCap::SlicingThreadCap()
{
    m_threads = active_slicing_thread_cap();
    if (m_threads > 0) {
        m_control = std::make_unique<Control>(m_threads);
        BOOST_LOG_TRIVIAL(info) << "Slicing threads capped at " << m_threads << (low_memory_mode() ? " (Low RAM mode)" : "");
    }
}

SlicingThreadCap::~SlicingThreadCap() = default;

} // namespace Slic3r
