#pragma once

// Order of the printers in the printer picker popup (SelectMachinePopup): "My Device" and
// "Other Device" lists.
//
//   * Name   (default): natural, case-insensitive name order, so "Printer 2" comes before
//                       "Printer 10". Before this, My Device was byte-sorted by name (so "Printer 10"
//                       came before "Printer 2" and "abc" after "Zed") and Other Device followed the
//                       dev_id (serial) order, which looks random.
//   * Status          : ready printers first, then busy, then ones that need an access code, then
//                       offline ones; by name inside each group.
//   * Model           : by printer model id, then by name.
//
// Every mode ends with the dev_id as the last tie-break, so the order is stable between refreshes.
// Header-only and free of wx / MachineObject so it can be unit-tested.

#include <cstddef>
#include <string>

namespace Slic3r {
namespace GUI {

enum class DeviceSortMode { Name = 0, Status = 1, Model = 2 };

// What a row needs for sorting. status_rank: 0 ready, 1 busy, 2 needs access code, 3 offline.
struct DeviceSortKey
{
    std::string dev_id;
    std::string name;
    std::string model;
    int         status_rank{0};
};

namespace detail {
inline char sort_lower(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }
inline bool sort_digit(char c) { return c >= '0' && c <= '9'; }
} // namespace detail

// Natural, case-insensitive compare: runs of digits compare by value, other bytes by lower-cased
// byte value. Returns <0, 0, >0.
inline int natural_compare(const std::string &a, const std::string &b)
{
    size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        if (detail::sort_digit(a[i]) && detail::sort_digit(b[j])) {
            size_t ie = i, je = j;
            while (ie < a.size() && detail::sort_digit(a[ie])) ++ie;
            while (je < b.size() && detail::sort_digit(b[je])) ++je;
            size_t is = i, js = j; // skip leading zeros
            while (is + 1 < ie && a[is] == '0') ++is;
            while (js + 1 < je && b[js] == '0') ++js;
            const size_t la = ie - is, lb = je - js;
            if (la != lb) return la < lb ? -1 : 1;
            for (size_t k = 0; k < la; ++k)
                if (a[is + k] != b[js + k]) return a[is + k] < b[js + k] ? -1 : 1;
            i = ie;
            j = je;
        } else {
            const unsigned char ca = static_cast<unsigned char>(detail::sort_lower(a[i]));
            const unsigned char cb = static_cast<unsigned char>(detail::sort_lower(b[j]));
            if (ca != cb) return ca < cb ? -1 : 1;
            ++i;
            ++j;
        }
    }
    if (i < a.size()) return 1;  // b ran out first
    if (j < b.size()) return -1;
    return 0;
}

// Strict weak ordering for std::sort / std::stable_sort.
inline bool device_sort_less(DeviceSortMode mode, const DeviceSortKey &a, const DeviceSortKey &b)
{
    if (mode == DeviceSortMode::Status && a.status_rank != b.status_rank)
        return a.status_rank < b.status_rank;
    if (mode == DeviceSortMode::Model) {
        const int c = natural_compare(a.model, b.model);
        if (c != 0) return c < 0;
    }
    const int n = natural_compare(a.name, b.name);
    if (n != 0) return n < 0;
    return a.dev_id < b.dev_id;
}

// AppConfig value of a mode ("printer_picker_sort"). Unknown or empty text means the default.
inline DeviceSortMode device_sort_mode_from_string(const std::string &s)
{
    if (s == "status") return DeviceSortMode::Status;
    if (s == "model") return DeviceSortMode::Model;
    return DeviceSortMode::Name;
}

inline const char *device_sort_mode_to_string(DeviceSortMode m)
{
    switch (m) {
    case DeviceSortMode::Status: return "status";
    case DeviceSortMode::Model: return "model";
    default: return "name";
    }
}

// The mode a click on the sort link switches to: Name -> Status -> Model -> Name.
inline DeviceSortMode device_sort_next_mode(DeviceSortMode m)
{
    switch (m) {
    case DeviceSortMode::Name: return DeviceSortMode::Status;
    case DeviceSortMode::Status: return DeviceSortMode::Model;
    default: return DeviceSortMode::Name;
    }
}

// The model line under a printer's name in the picker ("printer_picker_show_model"): the printer
// definition's display name without the maker prefix, "Bambu Lab X1 Carbon" -> "X1 Carbon". A name
// that is only the prefix, or empty, gives "" (nothing is drawn).
inline std::string short_model_name(const std::string &display_name)
{
    static const std::string prefix = "Bambu Lab ";
    std::string s = display_name;
    if (s.compare(0, prefix.size(), prefix) == 0) s.erase(0, prefix.size());
    const size_t b = s.find_first_not_of(" \t");
    if (b == std::string::npos) return std::string();
    const size_t e = s.find_last_not_of(" \t");
    return s.substr(b, e - b + 1);
}

// AppConfig value of the "show model" toggle: on unless it says "false"/"0" (empty = default on).
inline bool picker_show_model_from_string(const std::string &s) { return !(s == "false" || s == "0"); }

} // namespace GUI
} // namespace Slic3r
