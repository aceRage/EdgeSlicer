#include "PresetGcodeSync.hpp"

#include "Preset.hpp"
#include "PrintConfig.hpp"
#include "Utils.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <unordered_map>

#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>

#include <miniz/miniz.h>
#include "nlohmann/json.hpp"

namespace Slic3r {
namespace GcodeSync {

namespace fs = boost::filesystem;

const std::vector<std::string> &machine_gcode_keys()
{
    // Every field of Printer settings > Machine G-code (Tab.cpp, TabPrinter::build_fff).
    static const std::vector<std::string> keys = {
        "file_start_gcode",          "machine_start_gcode",       "machine_end_gcode",
        "printing_by_object_gcode",  "before_layer_change_gcode", "layer_change_gcode",
        "time_lapse_gcode",          "change_filament_gcode",     "change_extrusion_role_gcode",
        "machine_pause_gcode",       "template_custom_gcode",
    };
    return keys;
}

const std::vector<std::string> &filament_gcode_keys()
{
    // Filament settings > Advanced (Tab.cpp, TabFilament::build).
    static const std::vector<std::string> keys = {"filament_start_gcode", "filament_end_gcode", "filament_change_extrusion_role_gcode"};
    return keys;
}

const std::vector<std::string> &gcode_keys(int preset_type)
{
    static const std::vector<std::string> none;
    if (preset_type == Preset::TYPE_PRINTER)
        return machine_gcode_keys();
    if (preset_type == Preset::TYPE_FILAMENT)
        return filament_gcode_keys();
    return none;
}

bool get_gcode(const DynamicPrintConfig &config, const std::string &key, std::string &out)
{
    const ConfigOption *opt = config.option(key);
    if (opt == nullptr)
        return false;
    if (const auto *str = dynamic_cast<const ConfigOptionString *>(opt)) {
        out = str->value;
        return true;
    }
    if (const auto *strs = dynamic_cast<const ConfigOptionStrings *>(opt); strs != nullptr && strs->values.size() == 1) {
        out = strs->values.front();
        return true;
    }
    return false;
}

void set_gcode(DynamicPrintConfig &config, const std::string &key, const std::string &text)
{
    if (dynamic_cast<const ConfigOptionStrings *>(config.option(key)) != nullptr)
        config.set_key_value(key, new ConfigOptionStrings{text});
    else
        config.set_key_value(key, new ConfigOptionString(text));
}

std::string normalise(const std::string &text)
{
    std::vector<std::string> lines;
    std::string              cur;
    auto push = [&]() {
        size_t end = cur.size();
        while (end > 0 && (cur[end - 1] == ' ' || cur[end - 1] == '\t' || cur[end - 1] == '\r'))
            --end;
        cur.resize(end);
        lines.emplace_back(std::move(cur));
        cur.clear();
    };
    for (char c : text) {
        if (c == '\n')
            push();
        else
            cur += c;
    }
    push();
    while (!lines.empty() && lines.back().empty())
        lines.pop_back();
    std::string out;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (i)
            out += '\n';
        out += lines[i];
    }
    return out;
}

std::vector<std::string> split_lines(const std::string &normalised)
{
    std::vector<std::string> out;
    if (normalised.empty())
        return out;
    size_t start = 0;
    for (;;) {
        size_t nl = normalised.find('\n', start);
        if (nl == std::string::npos) {
            out.emplace_back(normalised.substr(start));
            break;
        }
        out.emplace_back(normalised.substr(start, nl - start));
        start = nl + 1;
    }
    return out;
}

std::string text_hash(const std::string &text)
{
    std::uint64_t h = 1469598103934665603ull;
    for (unsigned char c : normalise(text)) {
        h ^= c;
        h *= 1099511628211ull;
    }
    char buf[17];
    snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
    return buf;
}

namespace {

using Ids = std::vector<int>;

struct Interner
{
    std::unordered_map<std::string, int> ids;
    Ids                                  operator()(const std::string &normalised)
    {
        Ids out;
        for (std::string &l : split_lines(normalised)) {
            auto it = ids.find(l);
            if (it == ids.end())
                it = ids.emplace(std::move(l), int(ids.size())).first;
            out.push_back(it->second);
        }
        return out;
    }
};

// For each line of a, the index of the line of b it is matched with in a longest common
// subsequence, or -1.
std::vector<int> lcs_match(const Ids &a, const Ids &b)
{
    std::vector<int> match(a.size(), -1);
    size_t pre = 0;
    while (pre < a.size() && pre < b.size() && a[pre] == b[pre]) {
        match[pre] = int(pre);
        ++pre;
    }
    size_t suf = 0;
    while (suf < a.size() - pre && suf < b.size() - pre && a[a.size() - 1 - suf] == b[b.size() - 1 - suf]) {
        match[a.size() - 1 - suf] = int(b.size() - 1 - suf);
        ++suf;
    }
    const size_t n = a.size() - pre - suf, m = b.size() - pre - suf;
    if (n == 0 || m == 0)
        return match;
    // dp[i][j] = LCS of a[pre+i..] and b[pre+j..].
    std::vector<std::uint32_t> dp((n + 1) * (m + 1), 0);
    auto at = [&](size_t i, size_t j) -> std::uint32_t & { return dp[i * (m + 1) + j]; };
    for (size_t i = n; i-- > 0;)
        for (size_t j = m; j-- > 0;)
            at(i, j) = a[pre + i] == b[pre + j] ? at(i + 1, j + 1) + 1 : std::max(at(i + 1, j), at(i, j + 1));
    size_t i = 0, j = 0;
    while (i < n && j < m) {
        if (a[pre + i] == b[pre + j]) {
            match[pre + i] = int(pre + j);
            ++i;
            ++j;
        } else if (at(i + 1, j) >= at(i, j + 1))
            ++i;
        else
            ++j;
    }
    return match;
}

size_t lcs_length(const Ids &a, const Ids &b)
{
    size_t pre = 0;
    while (pre < a.size() && pre < b.size() && a[pre] == b[pre])
        ++pre;
    size_t suf = 0;
    while (suf < a.size() - pre && suf < b.size() - pre && a[a.size() - 1 - suf] == b[b.size() - 1 - suf])
        ++suf;
    const size_t n = a.size() - pre - suf, m = b.size() - pre - suf;
    if (n == 0 || m == 0)
        return pre + suf;
    std::vector<std::uint32_t> prev(m + 1, 0), cur(m + 1, 0);
    for (size_t i = 0; i < n; ++i) {
        for (size_t j = 0; j < m; ++j)
            cur[j + 1] = a[pre + i] == b[pre + j] ? prev[j] + 1 : std::max(prev[j + 1], cur[j]);
        std::swap(prev, cur);
    }
    return pre + suf + prev[m];
}

// An upper bound of the LCS: the size of the multiset intersection.
size_t common_bound(const Ids &a, const Ids &b)
{
    std::unordered_map<int, int> count;
    for (int x : a)
        ++count[x];
    size_t n = 0;
    for (int x : b) {
        auto it = count.find(x);
        if (it != count.end() && it->second > 0) {
            --it->second;
            ++n;
        }
    }
    return n;
}

double ratio(size_t common, size_t na, size_t nb) { return na + nb == 0 ? 1. : 2. * double(common) / double(na + nb); }

// Lines changed between base and other, a changed line counting once: per gap between matched
// lines, the larger of the two sides.
size_t changed_lines(const std::vector<int> &match, size_t other_size)
{
    size_t total = 0, last_b = 0, gap_a = 0;
    for (size_t i = 0; i < match.size(); ++i) {
        if (match[i] < 0) {
            ++gap_a;
            continue;
        }
        total += std::max(gap_a, size_t(match[i]) - last_b);
        gap_a  = 0;
        last_b = size_t(match[i]) + 1;
    }
    total += std::max(gap_a, other_size - last_b);
    return total;
}

} // namespace

double line_similarity(const std::string &a, const std::string &b)
{
    Interner   in;
    const Ids  ia = in(a), ib = in(b);
    return ratio(lcs_length(ia, ib), ia.size(), ib.size());
}

size_t changed_line_count(const std::string &a, const std::string &b)
{
    Interner  in;
    const Ids ia = in(a), ib = in(b);
    return changed_lines(lcs_match(ia, ib), ib.size());
}

Diff3Result diff3(const std::string &base_text, const std::string &ours_text, const std::string &theirs_text)
{
    Interner                       in;
    const Ids                      o = in(base_text), a = in(ours_text), b = in(theirs_text);
    const std::vector<std::string> ol = split_lines(base_text), al = split_lines(ours_text), bl = split_lines(theirs_text);
    const std::vector<int>         ma = lcs_match(o, a), mb = lcs_match(o, b);

    Diff3Result res;
    res.ours_changed   = changed_lines(ma, a.size());
    res.theirs_changed = changed_lines(mb, b.size());

    std::vector<std::string> out;
    std::vector<Origin>     &origin = res.origin;
    auto append = [&out, &origin](const std::vector<std::string> &src, size_t from, size_t to, Origin o) {
        out.insert(out.end(), src.begin() + from, src.begin() + to);
        origin.insert(origin.end(), to - from, o);
    };
    auto marker = [&out, &origin](const char *line) {
        out.emplace_back(line);
        origin.push_back(Origin::ConflictMarker);
    };
    auto same = [](const Ids &x, size_t x0, size_t x1, const Ids &y, size_t y0, size_t y1) {
        return x1 - x0 == y1 - y0 && std::equal(x.begin() + x0, x.begin() + x1, y.begin() + y0);
    };
    size_t io = 0, ia = 0, ib = 0;
    while (io < o.size() || ia < a.size() || ib < b.size()) {
        if (io < o.size() && ma[io] == int(ia) && mb[io] == int(ib)) {
            // A stable line: unchanged on both sides.
            out.push_back(ol[io]);
            origin.push_back(Origin::Base);
            ++io;
            ++ia;
            ++ib;
            continue;
        }
        // The next base line kept on both sides ends this unstable chunk.
        size_t no = io;
        while (no < o.size() && (ma[no] < 0 || mb[no] < 0))
            ++no;
        const size_t na = no < o.size() ? size_t(ma[no]) : a.size();
        const size_t nb = no < o.size() ? size_t(mb[no]) : b.size();
        const bool   a_same = same(o, io, no, a, ia, na);
        const bool   b_same = same(o, io, no, b, ib, nb);
        if (a_same)
            append(bl, ib, nb, Origin::Theirs);
        else if (b_same)
            append(al, ia, na, Origin::Ours);
        else if (same(a, ia, na, b, ib, nb))
            append(al, ia, na, Origin::Both);
        else {
            res.clean = false;
            ++res.conflicts;
            marker("<<<<<<< yours");
            append(al, ia, na, Origin::ConflictOurs);
            marker("=======");
            append(bl, ib, nb, Origin::ConflictTheirs);
            marker(">>>>>>> system");
        }
        io = no;
        ia = na;
        ib = nb;
    }
    for (size_t i = 0; i < out.size(); ++i) {
        if (i)
            res.merged += '\n';
        res.merged += out[i];
    }
    return res;
}

// ------------------------------------------------------------------------------------------------
// Side-by-side views

static void push_line(std::vector<LineRange> &out, size_t line, Highlight kind)
{
    if (kind == Highlight::None)
        return;
    if (!out.empty() && out.back().end == line && out.back().kind == kind)
        ++out.back().end;
    else
        out.push_back({line, line + 1, kind});
}

DiffRanges diff_ranges(const std::string &a, const std::string &b, Highlight a_kind, Highlight b_kind)
{
    Interner               in;
    const Ids              ia = in(a), ib = in(b);
    const std::vector<int> m  = lcs_match(ia, ib);
    DiffRanges             out;
    std::vector<bool>      b_matched(ib.size(), false);
    for (size_t i = 0; i < m.size(); ++i) {
        if (m[i] < 0)
            push_line(out.a, i, a_kind);
        else
            b_matched[size_t(m[i])] = true;
    }
    for (size_t j = 0; j < ib.size(); ++j)
        if (!b_matched[j])
            push_line(out.b, j, b_kind);
    return out;
}

std::vector<LineRange> merged_ranges(const Diff3Result &r)
{
    std::vector<LineRange> out;
    for (size_t i = 0; i < r.origin.size(); ++i) {
        Highlight kind = Highlight::None;
        switch (r.origin[i]) {
        case Origin::Base: break;
        case Origin::Ours: kind = Highlight::Yours; break;
        case Origin::Theirs:
        case Origin::Both: kind = Highlight::System; break;
        case Origin::ConflictMarker:
        case Origin::ConflictOurs:
        case Origin::ConflictTheirs: kind = Highlight::Conflict; break;
        }
        push_line(out, i, kind);
    }
    return out;
}

std::vector<size_t> line_map(const std::string &a, const std::string &b)
{
    Interner               in;
    const Ids              ia = in(a), ib = in(b);
    const std::vector<int> m  = lcs_match(ia, ib);
    std::vector<size_t>    out(ia.size(), 0);
    if (ib.empty())
        return out;
    long last_a = -1, last_b = -1;
    for (size_t i = 0; i < m.size(); ++i) {
        if (m[i] >= 0) {
            last_a = long(i);
            last_b = m[i];
            out[i] = size_t(m[i]);
        } else
            out[i] = size_t(std::min<long>(last_b + (long(i) - last_a), long(ib.size()) - 1));
    }
    return out;
}

// ------------------------------------------------------------------------------------------------
// History

void History::add_search_dir(const std::string &dir)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_dirs.push_back(dir);
    m_loaded.clear(); // a vendor loaded before the new folder was known is read again
    m_vendors.clear();
}

bool History::add_vendor_json(const std::string &vendor, const std::string &json_text)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_loaded.insert(vendor);
    return add_vendor_json_locked(vendor, json_text);
}

bool History::add_vendor_json_locked(const std::string &vendor, const std::string &json_text) const
{
    nlohmann::json j;
    try {
        j = nlohmann::json::parse(json_text);
    } catch (const std::exception &ex) {
        BOOST_LOG_TRIVIAL(error) << "G-code history of " << vendor << " does not parse: " << ex.what();
        return false;
    }
    if (!j.is_object() || !j.contains("texts") || !j.contains("printers") || !j["texts"].is_array() || !j["printers"].is_object())
        return false;
    if (j.contains("filaments") && !j["filaments"].is_object())
        return false;
    Vendor &v = m_vendors[vendor];
    // Texts of this document -> index in v.texts (texts already known keep their index).
    std::vector<size_t> remap;
    for (const auto &t : j["texts"]) {
        const std::string text = t.is_string() ? normalise(t.get<std::string>()) : std::string();
        auto it = std::find(v.texts.begin(), v.texts.end(), text);
        if (it == v.texts.end()) {
            v.texts.push_back(text);
            remap.push_back(v.texts.size() - 1);
        } else
            remap.push_back(size_t(it - v.texts.begin()));
    }
    // Printers and (PR 3) filaments share one map: their G-code keys never overlap.
    std::vector<const nlohmann::json *> sections = {&j["printers"]};
    if (j.contains("filaments"))
        sections.push_back(&j["filaments"]);
    for (const nlohmann::json *section : sections) {
        for (auto p = section->begin(); p != section->end(); ++p) {
            if (!p.value().is_object())
                continue;
            for (auto k = p.value().begin(); k != p.value().end(); ++k) {
                if (!k.value().is_array())
                    continue;
                std::vector<size_t> &dst = v.printers[p.key()][k.key()];
                for (const auto &idx : k.value()) {
                    if (!idx.is_number_unsigned() || idx.get<size_t>() >= remap.size())
                        continue;
                    const size_t id = remap[idx.get<size_t>()];
                    dst.erase(std::remove(dst.begin(), dst.end(), id), dst.end());
                    dst.push_back(id);
                }
            }
        }
    }
    return true;
}

static bool read_file(const fs::path &path, std::string &out)
{
    std::ifstream f(path.string(), std::ios::binary);
    if (!f)
        return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

void History::ensure_loaded(const std::string &vendor) const
{
    if (vendor.empty() || m_loaded.count(vendor))
        return;
    m_loaded.insert(vendor);
    for (const std::string &dir : m_dirs) {
        boost::system::error_code ec;
        const fs::path z = fs::path(dir) / (vendor + ".json.z");
        const fs::path plain = fs::path(dir) / (vendor + ".json");
        std::string data;
        if (fs::exists(z, ec) && read_file(z, data)) {
            size_t out_len = 0;
            void  *out = tinfl_decompress_mem_to_heap(data.data(), data.size(), &out_len, TINFL_FLAG_PARSE_ZLIB_HEADER);
            if (out == nullptr) {
                BOOST_LOG_TRIVIAL(error) << "G-code history " << z.string() << " cannot be decompressed";
                continue;
            }
            std::string json(static_cast<const char *>(out), out_len);
            mz_free(out);
            add_vendor_json_locked(vendor, json);
        } else if (fs::exists(plain, ec) && read_file(plain, data))
            add_vendor_json_locked(vendor, data);
    }
}

std::vector<std::string> History::texts(const std::string &vendor, const std::string &printer, const std::string &key) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    ensure_loaded(vendor);
    std::vector<std::string> out;
    auto v = m_vendors.find(vendor);
    if (v == m_vendors.end())
        return out;
    auto p = v->second.printers.find(printer);
    if (p == v->second.printers.end())
        return out;
    auto k = p->second.find(key);
    if (k == p->second.end())
        return out;
    for (size_t id : k->second)
        out.push_back(v->second.texts[id]);
    return out;
}

History &History::app()
{
    static History *history = [] {
        auto *h = new History();
        if (!resources_dir().empty())
            h->add_search_dir((fs::path(resources_dir()) / "gcode_history").string());
        if (!data_dir().empty())
            h->add_search_dir((fs::path(data_dir()) / PRESET_SYSTEM_DIR / "gcode_history").string());
        return h;
    }();
    return *history;
}

// ------------------------------------------------------------------------------------------------
// Classification

FieldStatus classify(const std::string &key, const std::string &user_text, const std::string &parent_text,
                     const std::vector<std::string> &history, const std::string &base_hash)
{
    FieldStatus st;
    st.key         = key;
    st.user_text   = user_text;
    st.parent_text = parent_text;
    const std::string u = normalise(user_text);
    const std::string p = normalise(parent_text);
    if (u == p)
        return st; // Follows
    st.system_lines = changed_line_count(p, u);
    for (const std::string &h : history)
        if (h == u) {
            st.state = State::Stale;
            return st;
        }

    // The closest parent text, its current one included (last, so it wins a tie).
    std::vector<const std::string *> candidates;
    for (const std::string &h : history)
        if (h != p)
            candidates.push_back(&h);
    candidates.push_back(&p);

    Interner           in;
    const Ids          iu   = in(u);
    double             best = -1.;
    const std::string *base = nullptr;
    // The base recorded when the copy was saved, when the parent shipped it.
    if (!base_hash.empty())
        for (const std::string *c : candidates)
            if (text_hash(*c) == base_hash) {
                base = c;
                best = line_similarity(u, *c);
                break;
            }
    if (base == nullptr) {
        for (const std::string *c : candidates) {
            const Ids    ic    = in(*c);
            const double bound = ratio(common_bound(iu, ic), iu.size(), ic.size());
            if (bound < best || bound < CUSTOM_THRESHOLD)
                continue;
            const double sim = ratio(lcs_length(iu, ic), iu.size(), ic.size());
            if (sim >= best) {
                best = sim;
                base = c;
            }
        }
    }
    if (base == nullptr || best < CUSTOM_THRESHOLD) {
        st.state      = State::Custom;
        st.similarity = std::max(0., best);
        if (base == nullptr) {
            // Every candidate was cut by its bound: report the similarity to the current text.
            st.similarity = line_similarity(u, p);
        }
        return st;
    }
    st.similarity = best;
    if (base == &p) {
        st.state = State::UpToDate;
        return st;
    }
    const Diff3Result r = diff3(*base, u, p);
    if (r.clean && r.merged == u) {
        // Edge's change is in the user's text already.
        st.state = State::UpToDate;
        return st;
    }
    st.state      = State::UpdateAvailable;
    st.base       = *base;
    st.clean      = r.clean;
    st.edge_lines = r.theirs_changed;
    st.user_lines = r.ours_changed;
    st.merged     = r.merged;
    if (r.clean && !parent_text.empty() && parent_text.back() == '\n')
        st.merged += '\n';
    return st;
}

static std::string base_of(const BaseHashes *bases, const std::string &key)
{
    if (bases == nullptr)
        return std::string();
    auto it = bases->find(key);
    return it == bases->end() ? std::string() : it->second;
}

std::vector<FieldStatus> check_config(const DynamicPrintConfig &config, const Preset &parent, const History &history,
                                      const BaseHashes *bases)
{
    std::vector<FieldStatus> out;
    if (!parent.is_system)
        return out;
    const std::string vendor = parent.vendor ? parent.vendor->id : std::string();
    for (const std::string &key : gcode_keys(parent.type)) {
        std::string user, par;
        if (!get_gcode(config, key, user) || !get_gcode(parent.config, key, par) || user == par)
            continue;
        FieldStatus st = classify(key, user, par, history.texts(vendor, parent.name, key), base_of(bases, key));
        if (st.state != State::Follows)
            out.emplace_back(std::move(st));
    }
    return out;
}

BaseHashes bases_on_save(const DynamicPrintConfig &config, const Preset &parent, const History &history,
                         const BaseHashes &source_bases, const DynamicPrintConfig *source_config)
{
    BaseHashes out;
    if (!parent.is_system)
        return out;
    const std::string vendor = parent.vendor ? parent.vendor->id : std::string();
    for (const std::string &key : gcode_keys(parent.type)) {
        std::string user_text, parent_text;
        if (!get_gcode(config, key, user_text) || !get_gcode(parent.config, key, parent_text))
            continue;
        const std::string u = normalise(user_text);
        const std::string p = normalise(parent_text);
        if (u == p)
            continue; // not stored: follows the parent
        std::string src;
        if (source_config != nullptr && get_gcode(*source_config, key, src) && normalise(src) == p) {
            // The field becomes an override now: the edit started from the parent's current text.
            if (line_similarity(u, p) >= CUSTOM_THRESHOLD)
                out[key] = text_hash(p);
            continue;
        }
        const std::string old_hash = base_of(&source_bases, key);
        const FieldStatus st       = classify(key, user_text, parent_text, history.texts(vendor, parent.name, key), old_hash);
        if (st.state == State::UpToDate)
            out[key] = text_hash(p);
        else if (st.state == State::UpdateAvailable && !old_hash.empty())
            out[key] = text_hash(st.base); // the recorded base, or the closest text when the history lost it
    }
    return out;
}

std::vector<FieldStatus> check_loaded_project(const PresetCollection &printers, const History &history)
{
    std::vector<FieldStatus> out;
    const Preset &selected = printers.get_selected_preset();
    const Preset *parent   = selected.is_system ? &selected : printers.get_preset_parent(selected);
    if (parent == nullptr || !parent->is_system)
        return out;
    const BaseHashes *bases = selected.is_user() ? &selected.gcode_bases : nullptr;
    for (FieldStatus &st : check_config(printers.get_edited_preset().config, *parent, history, bases))
        if (st.state == State::Stale || st.state == State::UpdateAvailable)
            out.emplace_back(std::move(st));
    return out;
}

std::vector<LoadEvent> apply_on_load(PresetCollection &printers, const History &history, bool auto_apply_clean, const KeptFn &is_kept)
{
    std::vector<LoadEvent> events;
    Preset &edited = printers.get_edited_preset();
    for (Preset &preset : printers) {
        if (!preset.is_user() || preset.is_default)
            continue;
        const Preset *parent = printers.get_preset_parent(preset);
        if (parent == nullptr || !parent->is_system)
            continue;
        for (const FieldStatus &st : check_config(preset.config, *parent, history, &preset.gcode_bases)) {
            std::string new_value;
            LoadEvent   ev;
            ev.printer  = preset.name;
            ev.key      = st.key;
            ev.filament = parent->type == Preset::TYPE_FILAMENT;
            if (st.state == State::Stale) {
                new_value = st.parent_text;
                ev.kind   = LoadEvent::Kind::Followed;
                BOOST_LOG_TRIVIAL(warning) << "G-code sync: " << preset.name << ": " << st.key
                                           << " is an earlier system text, unedited; it follows " << parent->name << " now";
            } else if (auto_apply_clean && st.state == State::UpdateAvailable && st.clean &&
                       !(is_kept && is_kept(preset.name, st.key, st.parent_text))) {
                new_value = st.merged;
                ev.kind   = LoadEvent::Kind::AutoMerged;
                BOOST_LOG_TRIVIAL(warning) << "G-code sync: " << preset.name << ": " << st.key << ": applied the " << st.edge_lines
                                           << " changed lines of " << parent->name << " (automatic, clean merge)";
            } else
                continue;
            std::string edited_text;
            if (edited.name == preset.name && get_gcode(edited.config, st.key, edited_text) && edited_text == st.user_text)
                set_gcode(edited.config, st.key, new_value);
            set_gcode(preset.config, st.key, new_value);
            events.emplace_back(std::move(ev));
        }
    }
    return events;
}

// ------------------------------------------------------------------------------------------------
// Detached printers

bool is_detached(const PresetCollection &printers, const Preset &preset)
{
    return preset.type == Preset::TYPE_PRINTER && preset.is_user() && !preset.is_default && printers.get_preset_parent(preset) == nullptr;
}

namespace {

// The best similarity of user (normalised, not empty) to any of texts, with a cache per text.
double best_similarity(const std::string &user, const Ids &iu, Interner &in, const std::vector<std::string> &texts,
                       std::unordered_map<std::string, double> &cache)
{
    double best = 0.;
    for (const std::string &t : texts) {
        auto it = cache.find(t);
        if (it == cache.end()) {
            double sim = 0.;
            if (t == user)
                sim = 1.;
            else {
                const Ids ic = in(t);
                // Below the threshold the exact value does not matter: the bound is enough.
                const double bound = ratio(common_bound(iu, ic), iu.size(), ic.size());
                sim = bound < CUSTOM_THRESHOLD ? bound : ratio(lcs_length(iu, ic), iu.size(), ic.size());
            }
            it = cache.emplace(t, sim).first;
        }
        best = std::max(best, it->second);
        if (best >= 1.)
            break;
    }
    return best;
}

std::string config_string(const DynamicPrintConfig &config, const std::string &key)
{
    const auto *opt = config.option<ConfigOptionString>(key);
    return opt ? opt->value : std::string();
}

bool same_option(const DynamicPrintConfig &a, const DynamicPrintConfig &b, const std::string &key)
{
    const ConfigOption *oa = a.option(key), *ob = b.option(key);
    return oa != nullptr && ob != nullptr && *oa == *ob;
}

// "<name> ..." or "<name>": printer_model as Create Printer writes it, "<vendor> <model>".
bool begins_with_word(const std::string &text, const std::string &word)
{
    return !word.empty() && text.size() >= word.size() && text.compare(0, word.size(), word) == 0 &&
           (text.size() == word.size() || text[word.size()] == ' ');
}

// The settings compared when two candidates tie: everything but the G-code and the names.
size_t other_differences(const DynamicPrintConfig &config, const DynamicPrintConfig &candidate)
{
    static const std::set<std::string> skip = {"inherits", "printer_settings_id", "printer_model", "printer_variant", "nozzle_diameter",
                                               "print_settings_id", "filament_settings_id"};
    size_t n = 0;
    for (const std::string &key : config.diff(candidate)) {
        if (skip.count(key) ||
            std::find(machine_gcode_keys().begin(), machine_gcode_keys().end(), key) != machine_gcode_keys().end())
            continue;
        ++n;
    }
    return n;
}

} // namespace

std::vector<AttachCandidate> attach_candidates(const PresetCollection &printers, const DynamicPrintConfig &config, const History &history)
{
    std::vector<AttachCandidate> out;
    // The copy's G-code fields worth comparing: not empty.
    struct Field
    {
        std::string key;
        std::string text; // normalised
        Ids         ids;
        std::unordered_map<std::string, double> cache;
    };
    Interner           in;
    std::vector<Field> fields;
    for (const std::string &key : machine_gcode_keys()) {
        std::string text;
        if (!get_gcode(config, key, text))
            continue;
        Field f;
        f.key  = key;
        f.text = normalise(text);
        if (f.text.empty())
            continue;
        f.ids = in(f.text);
        fields.emplace_back(std::move(f));
    }
    if (fields.empty())
        return out;

    const std::string model = config_string(config, "printer_model");
    auto score = [&](const Preset &sys) {
        AttachCandidate c;
        c.preset = &sys;
        c.fields = fields.size();
        const std::string vendor = sys.vendor ? sys.vendor->id : std::string();
        double sum = 0.;
        for (Field &f : fields) {
            std::string current;
            std::vector<std::string> texts = history.texts(vendor, sys.name, f.key);
            if (get_gcode(sys.config, f.key, current)) {
                current = normalise(current);
                if (f.text == current)
                    ++c.equal_fields;
                else if (std::find(texts.begin(), texts.end(), f.text) != texts.end())
                    ++c.stale_fields;
                texts.push_back(current);
            }
            sum += texts.empty() ? 0. : best_similarity(f.text, f.ids, in, texts, f.cache);
        }
        c.score = sum / double(fields.size());
        return c;
    };
    auto finish = [&](std::vector<AttachCandidate> &list) {
        for (AttachCandidate &c : list) {
            c.same_model   = !model.empty() && config_string(c.preset->config, "printer_model") == model;
            c.same_nozzle  = same_option(config, c.preset->config, "nozzle_diameter");
            c.same_variant = same_option(config, c.preset->config, "printer_variant");
            c.other_diffs  = other_differences(config, c.preset->config);
        }
        std::stable_sort(list.begin(), list.end(), [](const AttachCandidate &a, const AttachCandidate &b) {
            if (std::abs(a.score - b.score) > 1e-9)
                return a.score > b.score;
            if (a.same_model != b.same_model)
                return a.same_model;
            if (a.same_nozzle != b.same_nozzle)
                return a.same_nozzle;
            if (a.same_variant != b.same_variant)
                return a.same_variant;
            if (a.other_diffs != b.other_diffs)
                return a.other_diffs < b.other_diffs;
            return a.preset->name < b.preset->name;
        });
    };
    // System printers only: never a template (Create Printer's own vendor) or a default.
    auto eligible = [](const Preset &p) {
        return p.is_system && !p.is_default && p.type == Preset::TYPE_PRINTER && !(p.vendor && p.vendor->id == "Template");
    };

    // 1. The same printer model.
    std::set<std::string> vendors;
    if (!model.empty())
        for (const Preset &p : printers)
            if (eligible(p) && config_string(p.config, "printer_model") == model) {
                if (p.vendor != nullptr)
                    vendors.insert(p.vendor->id);
                AttachCandidate c = score(p);
                if (c.score >= CUSTOM_THRESHOLD)
                    out.emplace_back(std::move(c));
            }
    if (out.empty() && !model.empty()) {
        // 2. The same vendor: of the same-model printers, or named at the start of printer_model.
        for (const Preset &p : printers)
            if (eligible(p) && p.vendor != nullptr && (begins_with_word(model, p.vendor->name) || begins_with_word(model, p.vendor->id)))
                vendors.insert(p.vendor->id);
        for (const Preset &p : printers)
            if (eligible(p) && p.vendor != nullptr && vendors.count(p.vendor->id) && config_string(p.config, "printer_model") != model) {
                AttachCandidate c = score(p);
                if (c.score >= CUSTOM_THRESHOLD)
                    out.emplace_back(std::move(c));
            }
    }
    finish(out);
    return out;
}

size_t tied_count(const std::vector<AttachCandidate> &candidates)
{
    if (candidates.empty())
        return 0;
    const AttachCandidate &first = candidates.front();
    size_t n = 1;
    while (n < candidates.size()) {
        const AttachCandidate &c = candidates[n];
        if (std::abs(c.score - first.score) > 1e-9 || c.same_model != first.same_model || c.same_nozzle != first.same_nozzle ||
            c.same_variant != first.same_variant || c.other_diffs != first.other_diffs)
            break;
        ++n;
    }
    return n;
}

std::vector<std::string> link_to_system(DynamicPrintConfig &config, const Preset &system_printer, const History &history)
{
    std::vector<std::string> followed;
    config.set_key_value("inherits", new ConfigOptionString(system_printer.name));
    const std::string vendor = system_printer.vendor ? system_printer.vendor->id : std::string();
    for (const std::string &key : machine_gcode_keys()) {
        std::string user, current;
        if (!get_gcode(config, key, user) || !get_gcode(system_printer.config, key, current) || user == current)
            continue;
        const std::vector<std::string> texts = history.texts(vendor, system_printer.name, key);
        const std::string              u     = normalise(user);
        if (u != normalise(current) && std::find(texts.begin(), texts.end(), u) == texts.end())
            continue; // edited (or custom): kept as it is
        set_gcode(config, key, current);
        followed.push_back(key);
    }
    return followed;
}

} // namespace GcodeSync
} // namespace Slic3r
