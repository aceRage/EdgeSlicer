#include "CustomView.hpp"

#include "PrintConfig.hpp"
#include "Utils.hpp"

#include <nlohmann/json.hpp>

#include <boost/filesystem/operations.hpp>
#include <boost/log/trivial.hpp>

#include <algorithm>
#include <cstdio>
#include <limits>
#include <random>
#include <string_view>

namespace Slic3r {

using json = nlohmann::json;

bool CustomViewSets::section_hidden(const std::string &page, const std::string &section) const
{
    const auto it = hidden_sections.find(page);
    return it != hidden_sections.end() && it->second.count(section) != 0;
}

void CustomViewSets::hide_page(const std::string &page, bool hide)
{
    if (hide)
        hidden_pages.insert(page);
    else
        hidden_pages.erase(page);
}

void CustomViewSets::hide_section(const std::string &page, const std::string &section, bool hide)
{
    if (hide) {
        hidden_sections[page].insert(section);
        return;
    }
    const auto it = hidden_sections.find(page);
    if (it == hidden_sections.end())
        return;
    it->second.erase(section);
    if (it->second.empty())
        hidden_sections.erase(it);
}

void CustomViewSets::hide_key(const std::string &key)
{
    hidden_keys.insert(key);
    shown_keys.erase(key);
}

void CustomViewSets::show_key(const std::string &key, bool base_shows)
{
    hidden_keys.erase(key);
    if (base_shows)
        shown_keys.erase(key);
    else
        shown_keys.insert(key);
}

std::string clean_frequent_name(const std::string &text)
{
    const auto trim = [](std::string_view name) {
        // Also what only looks empty: no-break, ideographic and zero-width spaces.
        static const std::string_view blanks[] = { " ", "\xC2\xA0", "\xE3\x80\x80", "\xE2\x80\x8B", "\xEF\xBB\xBF" };
        for (bool again = true; again;) {
            again = false;
            for (const std::string_view blank : blanks) {
                for (; name.substr(0, blank.size()) == blank; again = true)
                    name.remove_prefix(blank.size());
                for (; name.size() >= blank.size() && name.substr(name.size() - blank.size()) == blank; again = true)
                    name.remove_suffix(blank.size());
            }
        }
        return name;
    };
    std::string line = text;
    for (char &c : line)
        if ((unsigned char) c < ' ' || c == 0x7f)
            c = ' ';
    std::string_view name  = trim(line);
    size_t           count = 0;
    for (size_t i = 0; i < name.size(); ++i)
        if (((unsigned char) name[i] & 0xC0) != 0x80 && ++count > max_frequent_name) {
            name = trim(name.substr(0, i));
            break;
        }
    return std::string(name);
}

namespace {

bool holds(const std::vector<std::string> &keys, const std::string &key) { return std::find(keys.begin(), keys.end(), key) != keys.end(); }

std::string new_section_id(const FrequentPage &page)
{
    std::random_device random;
    for (;;) {
        char id[9];
        snprintf(id, sizeof(id), "%08x", unsigned(random()));
        if (std::none_of(page.begin(), page.end(), [&id](const FrequentSection &section) { return section.id == id; }))
            return id;
    }
}

} // namespace

const FrequentPage &CustomViewSets::default_frequent()
{
    static const FrequentPage page{ { "", "", "", "", { "layer_height", "sparse_infill_density", "wall_loops", "enable_support" } } };
    return page;
}

int CustomViewSets::frequent_section_of(const std::string &key) const
{
    const FrequentPage &page = frequent_list();
    const auto          it   = std::find_if(page.begin(), page.end(), [&key](const FrequentSection &section) { return holds(section.keys, key); });
    return it == page.end() ? -1 : int(it - page.begin());
}

int CustomViewSets::frequent_section(const std::string &id) const
{
    const FrequentPage &page = frequent_list();
    const auto          it   = std::find_if(page.begin(), page.end(), [&id](const FrequentSection &section) { return section.id == id; });
    return it == page.end() ? -1 : int(it - page.begin());
}

void CustomViewSets::set_frequent(const std::string &key, bool on)
{
    const int at = frequent_section_of(key);
    if (on && at < 0)
        place_frequent(key, std::string());
    else if (!on && at >= 0) {
        FrequentPage page = frequent_list();
        auto        &keys = page[at].keys;
        keys.erase(std::find(keys.begin(), keys.end(), key));
        frequent = std::move(page);
    }
}

void CustomViewSets::place_frequent(const std::string &key, const std::string &id, bool first)
{
    const int to = frequent_section(id);
    if (to < 0 || to == frequent_section_of(key))
        return;
    set_frequent(key, false);
    FrequentPage page = frequent_list();
    auto        &keys = page[to].keys;
    keys.insert(first ? keys.begin() : keys.end(), key);
    frequent = std::move(page);
}

void CustomViewSets::swap_frequent(const std::string &a, const std::string &b)
{
    const int at = frequent_section_of(a);
    if (at < 0 || at != frequent_section_of(b) || a == b)
        return;
    FrequentPage page = frequent_list();
    auto        &keys = page[at].keys;
    std::iter_swap(std::find(keys.begin(), keys.end(), a), std::find(keys.begin(), keys.end(), b));
    frequent = std::move(page);
}

std::string CustomViewSets::add_frequent_section(const std::string &name)
{
    const std::string clean = clean_frequent_name(name);
    if (clean.empty())
        return std::string();
    FrequentPage page = frequent_list();
    page.push_back({ new_section_id(page), clean, "", "", {} });
    frequent = std::move(page);
    return frequent->back().id;
}

std::string CustomViewSets::add_frequent_section(const std::string &page, const std::string &section, const std::vector<std::string> &keys)
{
    if (keys.empty())
        return std::string();
    FrequentPage list = frequent_list();
    auto it = std::find_if(list.begin() + 1, list.end(), [&](const FrequentSection &s) { return s.page == page && s.section == section; });
    if (it == list.end())
        it = list.insert(it, FrequentSection{ new_section_id(list), "", page, section, {} });
    const std::string id = it->id;
    frequent             = std::move(list);
    for (const std::string &key : keys)
        place_frequent(key, id);
    return id;
}

bool CustomViewSets::rename_frequent_section(const std::string &id, const std::string &name)
{
    const std::string clean = clean_frequent_name(name);
    const int         at    = frequent_section(id);
    if (at < 1 || clean.empty())
        return false;
    FrequentPage page = frequent_list();
    page[at].name     = clean;
    frequent          = std::move(page);
    return true;
}

void CustomViewSets::remove_frequent_section(const std::string &id)
{
    const int at = frequent_section(id);
    if (at < 1)
        return;
    FrequentPage page = frequent_list();
    page.erase(page.begin() + at);
    frequent = std::move(page);
}

bool CustomViewSets::can_move_frequent_section(const std::string &id, bool up) const
{
    const int at = frequent_section(id);
    return at >= 1 && (up ? at > 1 : at + 1 < int(frequent_list().size()));
}

void CustomViewSets::move_frequent_section(const std::string &id, bool up)
{
    if (!can_move_frequent_section(id, up))
        return;
    const int    at   = frequent_section(id);
    FrequentPage page = frequent_list();
    std::swap(page[at], page[up ? at - 1 : at + 1]);
    frequent = std::move(page);
}

FrequentPage frequent_page_rows(const CustomViewSets *sets, bool items)
{
    if (sets != nullptr && sets->frequent)
        return *sets->frequent;
    return items ? CustomViewSets::default_frequent() : FrequentPage();
}

const CustomViewSets *CustomViewLayout::sets(CustomViewKind kind) const
{
    switch (kind) {
    case CustomViewKind::Process: return &process;
    case CustomViewKind::Filament: return &filament;
    case CustomViewKind::Printer: return &printer;
    case CustomViewKind::None: break;
    }
    return nullptr;
}

namespace CustomViewFile {

namespace {

using Strings = std::set<std::string>;

const json *member(const json &object, const char *name)
{
    if (!object.is_object())
        return nullptr;
    const auto it = object.find(name);
    return it == object.end() ? nullptr : &*it;
}

// The strings of a list; anything else in it, or another value, is passed over.
Strings strings(const json *list)
{
    Strings out;
    if (list != nullptr && list->is_array())
        for (const json &entry : *list)
            if (entry.is_string() && !entry.get_ref<const std::string &>().empty())
                out.insert(entry.get<std::string>());
    return out;
}

Strings present_keys(const Strings &keys)
{
    Strings out;
    for (const std::string &key : keys)
        out.insert(present_key(key));
    return out;
}

std::string string_of(const json *value) { return value != nullptr && value->is_string() ? value->get<std::string>() : std::string(); }

// The user's own list, each setting once: in a section rather than without one. A list with nothing readable in it is no
// list; an empty one is.
std::optional<FrequentPage> frequent_of(const json *list, const json *sections)
{
    const auto texts = [](const json *from) {
        std::vector<std::string> out;
        if (from != nullptr && from->is_array())
            for (const json &entry : *from)
                if (entry.is_string() && !entry.get_ref<const std::string &>().empty())
                    out.push_back(entry.get<std::string>());
        return out;
    };
    FrequentPage page(1);
    Strings      there, ids;
    const auto   take = [&there](const std::vector<std::string> &keys, std::vector<std::string> &to) {
        for (const std::string &key : keys)
            if (const std::string present = present_key(key); there.insert(present).second)
                to.push_back(present);
    };

    std::vector<std::string> loose = texts(list), nameless;
    const bool               listed = list != nullptr && list->is_array() && (list->empty() || !loose.empty());
    if (sections != nullptr && sections->is_array())
        for (const json &entry : *sections) {
            const std::vector<std::string> keys = texts(member(entry, "settings"));
            FrequentSection                section;
            section.name = clean_frequent_name(string_of(member(entry, "name")));
            if (const std::string title = string_of(member(entry, "section")); clean_frequent_name(title) == title && !title.empty()) {
                section.page    = string_of(member(entry, "page"));
                section.section = title;
            }
            if (section.name.empty() && section.section.empty()) {
                nameless.insert(nameless.end(), keys.begin(), keys.end());
                continue;
            }
            // "#" is for sections without a title (SettingsFolds).
            const auto usable = [&ids](const std::string &id) {
                return !id.empty() && id.front() != '#' && id.size() <= max_frequent_name && ids.count(id) == 0;
            };
            section.id = string_of(member(entry, "id"));
            for (size_t n = page.size(); !usable(section.id); ++n)
                section.id = "s" + std::to_string(n);
            ids.insert(section.id);
            take(keys, section.keys);
            page.push_back(std::move(section));
        }
    if (!listed && page.size() == 1 && nameless.empty())
        return std::nullopt;
    take(listed ? loose : CustomViewSets::default_frequent().front().keys, page.front().keys);
    take(nameless, page.front().keys);
    return page;
}

json sections_json(const FrequentPage &page, const json *previous)
{
    json out = json::array();
    for (size_t i = 1; i < page.size(); ++i) {
        const FrequentSection &section = page[i];
        json                   entry   = json::object();
        if (previous != nullptr && previous->is_array()) // what a later version has there stays
            for (const json &old : *previous)
                if (old.is_object() && string_of(member(old, "id")) == section.id)
                    entry = old;
        entry["id"] = section.id;
        for (const auto &[name, value] : { std::pair("name", &section.name), std::pair("page", &section.page), std::pair("section", &section.section) })
            if (value->empty())
                entry.erase(name);
            else
                entry[name] = *value;
        entry["settings"] = section.keys;
        out.push_back(std::move(entry));
    }
    return out;
}

const char *base_name(ViewChoice base)
{
    return base == ViewChoice::Basic ? "basic" : base == ViewChoice::Bambu ? "bambu" : "advanced";
}

ViewChoice base_of(const json *name)
{
    const std::string value = name != nullptr && name->is_string() ? name->get<std::string>() : std::string();
    return value == "basic" ? ViewChoice::Basic : value == "bambu" ? ViewChoice::Bambu : ViewChoice::Advanced;
}

CustomViewSets sets_of(const json *part)
{
    CustomViewSets sets;
    if (part == nullptr)
        return sets;
    sets.hidden_pages = strings(member(*part, "hidden_pages"));
    if (const json *sections = member(*part, "sections"); sections != nullptr && sections->is_object())
        for (const auto &[page, section] : sections->items())
            if (Strings hidden = strings(member(section, "hidden")); !hidden.empty())
                sets.hidden_sections.emplace(page, std::move(hidden));
    sets.hidden_keys = present_keys(strings(member(*part, "hidden_keys")));
    sets.shown_keys  = present_keys(strings(member(*part, "shown_keys")));
    // Hidden wins, as in line_show().
    for (const std::string &key : sets.hidden_keys)
        sets.shown_keys.erase(key);
    sets.frequent = frequent_of(member(*part, "frequent"), member(*part, "frequent_sections"));
    return sets;
}

std::string active_name(const json &document)
{
    const json *active = member(document, "active");
    const json *all    = member(document, "layouts");
    if (active != nullptr && active->is_string() && all != nullptr && member(*all, active->get_ref<const std::string &>().c_str()) != nullptr)
        return active->get<std::string>();
    return "default";
}

// parent[name], made an object if it is not one.
json &object_at(json &parent, const std::string &name)
{
    json &value = parent[name];
    if (!value.is_object())
        value = json::object();
    return value;
}

void put_list(json &object, const char *name, const Strings &values)
{
    if (values.empty())
        object.erase(name);
    else
        object[name] = values;
}

// Writes the members that change; the others keep what they hold, understood or not.
void put_sets(json &layout, const char *name, const CustomViewSets &sets)
{
    const CustomViewSets before = sets_of(member(layout, name));
    if (sets == before)
        return;
    json &part = object_at(layout, name);
    if (sets.hidden_pages != before.hidden_pages)
        put_list(part, "hidden_pages", sets.hidden_pages);
    if (sets.hidden_sections != before.hidden_sections) {
        json   &sections = object_at(part, "sections");
        Strings pages;
        for (const auto &entry : before.hidden_sections)
            pages.insert(entry.first);
        for (const auto &entry : sets.hidden_sections)
            pages.insert(entry.first);
        for (const std::string &page : pages) {
            const auto it   = sets.hidden_sections.find(page);
            json      &here = object_at(sections, page);
            put_list(here, "hidden", it == sets.hidden_sections.end() ? Strings() : it->second);
            if (here.empty())
                sections.erase(page);
        }
        if (sections.empty())
            part.erase("sections");
    }
    if (sets.hidden_keys != before.hidden_keys)
        put_list(part, "hidden_keys", sets.hidden_keys);
    if (sets.shown_keys != before.shown_keys)
        put_list(part, "shown_keys", sets.shown_keys);
    if (sets.frequent != before.frequent) {
        part.erase("frequent");
        json sections = sets.frequent ? sections_json(*sets.frequent, member(part, "frequent_sections")) : json::array();
        part.erase("frequent_sections");
        if (sets.frequent)
            part["frequent"] = sets.frequent->front().keys;
        if (!sections.empty())
            part["frequent_sections"] = std::move(sections);
    }
}

// A discarded value when the text is no layout file.
json document_of(const std::string &text)
{
    if (text.size() > max_size)
        return json(json::value_t::discarded);
    json document = json::parse(text, nullptr, false);
    const json *layouts = document.is_discarded() ? nullptr : member(document, "layouts");
    return layouts != nullptr && layouts->is_object() ? document : json(json::value_t::discarded);
}

} // namespace

std::string present_key(const std::string &key)
{
    if (print_config_def.has(key))
        return key;
    // The table presets and projects are read with knows every rename. It also converts the value, which a layout does
    // not have: only its answer for the name counts, and only where that is a setting of this version.
    std::string name = key, value;
    try {
        PrintConfigDef::handle_legacy(name, value);
    } catch (const std::exception &) {
        return key;
    }
    return !name.empty() && print_config_def.has(name) ? name : key;
}

Content parse(const std::string &text)
{
    Content    out;
    const json document = document_of(text);
    if (document.is_discarded())
        return out;
    out.ok = true;
    if (const json *number = member(document, "version"); number != nullptr && number->is_number_integer()) {
        const auto value = number->get<std::int64_t>();
        out.version = value < 0 ? 0 : value > std::numeric_limits<int>::max() ? std::numeric_limits<int>::max() : int(value);
    }
    if (const json *layout = member(document["layouts"], active_name(document).c_str())) {
        out.present         = layout->is_object();
        out.layout.base     = base_of(member(*layout, "base"));
        out.layout.process  = sets_of(member(*layout, "process"));
        out.layout.filament = sets_of(member(*layout, "filament"));
        out.layout.printer  = sets_of(member(*layout, "printer"));
    }
    return out;
}

ImportError import_file(const std::string &path, Content &content)
{
    content = {};
    std::string text;
    try {
        if (boost::filesystem::file_size(path) > max_size)
            return ImportError::NoLayout;
        load_string_file(path, text);
    } catch (const std::exception &e) {
        BOOST_LOG_TRIVIAL(error) << "Custom settings view: the file to import cannot be read: " << e.what();
        return ImportError::Unreadable;
    }
    content = parse(text);
    return content.ok && content.present ? ImportError::None : ImportError::NoLayout;
}

bool export_file(const std::string &path, const CustomViewLayout &layout, std::string *error)
{
    return write_file_atomically(path, serialize(layout, std::string()), error, true);
}

std::string serialize(const CustomViewLayout &layout, const std::string &previous)
{
    json document = document_of(previous);
    if (document.is_discarded())
        document = json::object();
    const json *number = member(document, "version");
    if (number == nullptr || !number->is_number_integer() || number->get<std::int64_t>() < version)
        document["version"] = version;
    const std::string name = active_name(document);
    document["active"]     = name;
    json &target           = object_at(object_at(document, "layouts"), name);
    // A base this version does not know stays until another one is chosen.
    if (const json *base = member(target, "base"); base == nullptr || base_of(base) != layout.base)
        target["base"] = base_name(layout.base);
    put_sets(target, "process", layout.process);
    put_sets(target, "filament", layout.filament);
    put_sets(target, "printer", layout.printer);
    return document.dump(2, ' ', false, json::error_handler_t::replace) + "\n";
}

} // namespace CustomViewFile

void CustomViewStore::open(const std::string &path)
{
    m_path    = path;
    m_changed = false;
    read();
}

void CustomViewStore::read()
{
    m_text.clear();
    m_layout     = {};
    m_version    = 0;
    m_has_layout = false;
    boost::system::error_code ec;
    if (!boost::filesystem::exists(m_path, ec)) {
        m_state = ec && ec != boost::system::errc::no_such_file_or_directory ? State::Unreadable : State::Missing;
        return;
    }
    try {
        // One that is far too large is no layout; it is not loaded to find out.
        if (boost::filesystem::file_size(m_path) > CustomViewFile::max_size) {
            m_state = State::Damaged;
            return;
        }
        load_string_file(m_path, m_text);
    } catch (const std::exception &e) {
        BOOST_LOG_TRIVIAL(error) << "Custom settings view: the layout file cannot be read: " << e.what();
        m_text.clear();
        m_state = State::Unreadable;
        return;
    }
    const CustomViewFile::Content content = CustomViewFile::parse(m_text);
    m_state      = content.ok ? State::Read : State::Damaged;
    m_layout     = content.layout;
    m_version    = content.version;
    m_has_layout = content.ok;
    if (!content.ok)
        BOOST_LOG_TRIVIAL(error) << "Custom settings view: the layout file is damaged (" << m_text.size() << " bytes)";
}

bool CustomViewStore::refresh()
{
    if (m_path.empty())
        return false;
    const CustomViewLayout before = m_layout;
    const std::string      text   = m_text;
    const bool             had    = m_has_layout;
    read();
    if (m_changed || (had && m_state != State::Read)) {
        m_layout     = before;
        m_has_layout = had;
        if (m_state != State::Read)
            m_text = text;
        return false;
    }
    return m_layout != before;
}

std::string CustomViewStore::beside(const std::string &suffix) const
{
    boost::filesystem::path path(m_path);
    path.replace_extension(suffix);
    return path.string();
}

std::string CustomViewStore::backup_path() const { return beside(".bak.json"); }

bool CustomViewStore::put_damaged_aside(std::string &error)
{
    const std::string to = m_path + ".bad";
    if (const std::error_code ec = rename_file(m_path, to)) {
        error = ec.message();
        return false;
    }
    m_damaged_copy = to;
    m_state        = State::Missing;
    return true;
}

bool CustomViewStore::update(const std::function<void(CustomViewLayout &)> &change, std::string *error, bool backup)
{
    refresh();
    change(m_layout);
    if (m_layout.base == ViewChoice::Custom)
        m_layout.base = ViewChoice::Advanced;
    m_has_layout = true;
    m_changed    = true;
    std::string why;
    if (m_state == State::Unreadable || (m_state == State::Damaged && !put_damaged_aside(why))) {
        if (error != nullptr)
            *error = why.empty() ? "the file cannot be read" : why;
        return false;
    }
    const std::string text = CustomViewFile::serialize(m_layout, m_text);
    if (m_state != State::Read || text != m_text) {
        if (m_state == State::Read) {
            const std::string newer = m_version > CustomViewFile::version ? beside(".v" + std::to_string(m_version) + ".json") : std::string();
            boost::system::error_code ec;
            // The copies are a help, not a condition: the change is written without them too.
            if (!newer.empty() && !boost::filesystem::exists(newer, ec) && !write_file_atomically(newer, m_text, &why, true))
                BOOST_LOG_TRIVIAL(error) << "Custom settings view: no copy of the newer version's file: " << why;
            if (backup && !write_file_atomically(backup_path(), m_text, &why, true))
                BOOST_LOG_TRIVIAL(error) << "Custom settings view: no backup of the layout file: " << why;
            why.clear();
        }
        if (!write_file_atomically(m_path, text, &why, true)) {
            BOOST_LOG_TRIVIAL(error) << "Custom settings view: the layout file was not written: " << why;
            if (error != nullptr)
                *error = why;
            return false;
        }
        m_text = text;
    }
    m_state   = State::Read;
    m_version = CustomViewFile::parse(m_text).version;
    m_changed = false;
    return true;
}

} // namespace Slic3r
