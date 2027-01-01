#include "CustomView.hpp"

#include "PrintConfig.hpp"
#include "Utils.hpp"

#include <nlohmann/json.hpp>

#include <boost/filesystem/operations.hpp>
#include <boost/log/trivial.hpp>

#include <algorithm>
#include <limits>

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

const std::vector<std::string> &CustomViewSets::default_frequent()
{
    static const std::vector<std::string> keys{ "layer_height", "sparse_infill_density", "wall_loops", "enable_support" };
    return keys;
}

bool CustomViewSets::on_frequent(const std::string &key) const
{
    const std::vector<std::string> &keys = frequent_keys();
    return std::find(keys.begin(), keys.end(), key) != keys.end();
}

void CustomViewSets::set_frequent(const std::string &key, bool on)
{
    if (on_frequent(key) == on)
        return;
    std::vector<std::string> keys = frequent_keys();
    if (on)
        keys.push_back(key);
    else
        keys.erase(std::find(keys.begin(), keys.end(), key));
    frequent = std::move(keys);
}

void CustomViewSets::swap_frequent(const std::string &a, const std::string &b)
{
    std::vector<std::string> keys = frequent_keys();
    const auto               at_a = std::find(keys.begin(), keys.end(), a), at_b = std::find(keys.begin(), keys.end(), b);
    if (at_a == keys.end() || at_b == keys.end() || at_a == at_b)
        return;
    std::iter_swap(at_a, at_b);
    frequent = std::move(keys);
}

std::vector<std::string> frequent_page_rows(const CustomViewSets *sets, bool items)
{
    if (sets != nullptr && sets->frequent)
        return *sets->frequent;
    return items ? CustomViewSets::default_frequent() : std::vector<std::string>();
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

// The user's own list, each setting once. A list with nothing readable in it is no list; an empty one is.
std::optional<std::vector<std::string>> frequent_of(const json *list)
{
    if (list == nullptr || !list->is_array())
        return std::nullopt;
    std::vector<std::string> out;
    for (const json &entry : *list)
        if (entry.is_string() && !entry.get_ref<const std::string &>().empty())
            if (std::string key = present_key(entry.get<std::string>()); std::find(out.begin(), out.end(), key) == out.end())
                out.push_back(std::move(key));
    if (out.empty() && !list->empty())
        return std::nullopt;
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
    sets.frequent = frequent_of(member(*part, "frequent"));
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
        if (sets.frequent)
            part["frequent"] = *sets.frequent;
        else
            part.erase("frequent");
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
