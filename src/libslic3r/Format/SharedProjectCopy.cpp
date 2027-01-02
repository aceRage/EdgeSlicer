#include "SharedProjectCopy.hpp"

#include "../AppConfig.hpp"
#include "../Model.hpp"
#include "../Preset.hpp"
#include "../Utils.hpp"
#include "../miniz_extension.hpp"

#include <algorithm>
#include <cstring>
#include <memory>
#include <set>

#include <boost/algorithm/string.hpp>
#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/convert.hpp>
#include <nlohmann/json.hpp>

namespace Slic3r { namespace SharedProjectCopy {

namespace {

constexpr const char *k_removed = "removed";
constexpr const char *k_home    = "~";

inline unsigned char shared_lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c - 'A' + 'a') : static_cast<unsigned char>(c);
}
inline bool shared_digit(char c) { return c >= '0' && c <= '9'; }
inline bool shared_letter(char c)
{
    const unsigned char l = shared_lower(c);
    return l >= 'a' && l <= 'z';
}
inline bool shared_hex(char c)
{
    const unsigned char l = shared_lower(c);
    return shared_digit(c) || (l >= 'a' && l <= 'f');
}
// Part of a word: a letter, a digit or any byte of a character outside ASCII.
inline bool shared_word(char c) { return shared_digit(c) || shared_letter(c) || static_cast<unsigned char>(c) >= 0x80; }

// The character before pos ends an escape ("\n" in JSON, "%20" in a URL): the letter in it is not part of a word.
bool after_escape(const std::string &text, size_t pos)
{
    if (pos >= 2 && text[pos - 2] == '\\' && std::strchr("nrtbf", text[pos - 1]) != nullptr && text[pos - 1] != 0)
        return true;
    return pos >= 3 && text[pos - 3] == '%' && shared_hex(text[pos - 2]) && shared_hex(text[pos - 1]);
}

std::string json_spelling(const std::string &text)
{
    const std::string quoted = nlohmann::json(text).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    return quoted.substr(1, quoted.size() - 2);
}

std::string url_spelling(const std::string &text, bool keep_slash)
{
    static const char *digits = "0123456789abcdef";
    std::string        out;
    for (char c : text) {
        if (shared_digit(c) || shared_letter(c) || std::strchr("-_.~", c) != nullptr || (keep_slash && (c == '/' || c == ':')))
            out += c;
        else {
            out += '%';
            out += digits[static_cast<unsigned char>(c) >> 4];
            out += digits[static_cast<unsigned char>(c) & 15];
        }
    }
    return out;
}

bool is_loopback(const std::string &value)
{
    const std::string lower = boost::algorithm::to_lower_copy(value);
    return lower == "localhost" || boost::starts_with(lower, "127.") || lower == "0.0.0.0" || lower == "::1" ||
           boost::starts_with(lower, "255.255.");
}

// Four numbers from 0 to 255 without leading zeros; "02.09.01.70" is a version.
bool is_ip4(const std::string &value)
{
    std::vector<std::string> parts;
    boost::algorithm::split(parts, value, [](char c) { return c == '.'; });
    return parts.size() == 4 && std::all_of(parts.begin(), parts.end(), [](const std::string &part) {
        return !part.empty() && part.size() <= 3 && std::all_of(part.begin(), part.end(), shared_digit) &&
               (part.size() == 1 || part[0] != '0') && std::stoi(part) <= 255;
    });
}

// "2027-01-01 ...": the writer puts dates into every project.
bool starts_with_date(const std::string &value)
{
    if (value.size() < 10 || value[4] != '-' || value[7] != '-')
        return false;
    for (size_t i : {0, 1, 2, 3, 5, 6, 8, 9})
        if (!shared_digit(value[i]))
            return false;
    return true;
}

boost::filesystem::path path_from_utf8(const std::string &path)
{
#ifdef _WIN32
    return boost::filesystem::path(boost::nowide::widen(path));
#else
    return boost::filesystem::path(path);
#endif
}

// A run of / and \ (also written %2F and %5C) from pos; its end.
size_t separators_end(const std::string &text, size_t pos)
{
    while (pos < text.size()) {
        if (text[pos] == '/' || text[pos] == '\\')
            ++pos;
        else if (pos + 2 < text.size() && text[pos] == '%' &&
                 ((text[pos + 1] == '2' && shared_lower(text[pos + 2]) == 'f') || (text[pos + 1] == '5' && shared_lower(text[pos + 2]) == 'c')))
            pos += 3;
        else
            break;
    }
    return pos;
}

// Length of a home folder ("C:\Users\name", "/home/name", "/Users/name") that starts at pos, 0 for none.
size_t match_any_home(const std::string &text, size_t pos)
{
    const char first = text[pos];
    size_t     at    = pos;
    if (shared_letter(first)) {
        if (pos + 2 >= text.size() || text[pos + 1] != ':' || (pos > 0 && shared_word(text[pos - 1]) && !after_escape(text, pos)))
            return 0;
        at = pos + 2;
    } else if (first == '/' || first == '\\' || first == '%') {
        if (pos > 0 && !after_escape(text, pos)) {
            const char before = text[pos - 1];
            if (shared_word(before) || std::strchr(".-_~\\", before) != nullptr)
                return 0;
            // "//home/..." is the host of a URL, the third slash of "file:///home/..." starts a path.
            if (before == '/' && !(pos >= 3 && text[pos - 2] == '/' && text[pos - 3] == ':'))
                return 0;
            if (before == ':' && first == '/' && pos + 1 < text.size() && text[pos + 1] == '/')
                return 0;
        }
    } else
        return 0;

    const size_t folder = separators_end(text, at);
    if (folder == at)
        return 0;
    size_t after = 0;
    for (const char *name : {"users", "home", "documents and settings"}) {
        const size_t len = std::strlen(name);
        if (folder + len < text.size()) {
            size_t i = 0;
            while (i < len && shared_lower(text[folder + i]) == static_cast<unsigned char>(name[i]))
                ++i;
            if (i == len) {
                after = folder + len;
                break;
            }
        }
    }
    if (after == 0)
        return 0;
    const size_t name = separators_end(text, after);
    if (name == after)
        return 0;
    // The name goes to the next separator; without one, to the first blank.
    size_t blank = 0;
    size_t end   = name;
    for (; end < text.size() && end - name < 96; ++end) {
        const char c = text[end];
        if (separators_end(text, end) != end)
            return end > name ? end - pos : 0;
        if (static_cast<unsigned char>(c) < 0x20 || std::strchr("\"'<>|:;*?&,()[]{}=", c) != nullptr)
            break;
        if (c == ' ' && blank == 0)
            blank = end;
    }
    if (blank != 0)
        end = blank;
    return end > name ? end - pos : 0;
}

bool names_something_private(const std::string &name)
{
    const std::string lower = boost::algorithm::to_lower_copy(name);
    for (const char *part : {"access_code", "token", "password", "passwd", "secret", "api_key", "apikey", "serial", "dev_id", "dev_ip",
                             "device_id", "user_id", "userid", "account", "cookie", "email", "credential",
                             "preset_folder" /* named after the account */})
        if (lower.find(part) != std::string::npos)
            return true;
    return false;
}

void add_json(PrivateValues &values, const nlohmann::json &node, bool is_private, int depth)
{
    if (depth > 8)
        return;
    if (node.is_object()) {
        for (auto it = node.begin(); it != node.end(); ++it)
            add_json(values, it.value(), is_private || names_something_private(it.key()), depth + 1);
    } else if (node.is_array()) {
        for (const nlohmann::json &item : node)
            add_json(values, item, is_private, depth + 1);
    } else if (is_private && node.is_string())
        values.add_address(node.get<std::string>());
    else if (is_private && node.is_number_integer())
        values.add(node.dump());
}

std::string file_name_only(const std::string &path)
{
    const size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

uint32_t big_endian32(const std::string &data, size_t pos)
{
    return (uint32_t(uint8_t(data[pos])) << 24) | (uint32_t(uint8_t(data[pos + 1])) << 16) | (uint32_t(uint8_t(data[pos + 2])) << 8) |
           uint32_t(uint8_t(data[pos + 3]));
}

void scrub_model_config(ModelConfigObject &config, const PrivateValues &values)
{
    DynamicPrintConfig copy = config.get();
    scrub_config(copy, values);
    config.assign_config(std::move(copy));
}

void scrub_volume(ModelVolume &volume, const PrivateValues &values, int &svg_count)
{
    values.redact(volume.name);
    volume.source.input_file.clear();
    scrub_model_config(volume.config, values);

    if (volume.text_configuration.has_value()) {
        TextConfiguration &text = *volume.text_configuration;
        values.redact(text.text);
        values.redact(text.style.name);
        if (text.style.type == EmbossStyle::Type::file_path)
            text.style.path = file_name_only(text.style.path);
        values.redact(text.style.path);
        for (InlineShape &shape : text.inline_shapes) {
            values.redact(shape.id);
            if (shape.svg_data != nullptr) {
                std::string svg = *shape.svg_data;
                if (values.redact(svg)) {
                    shape.svg_data = std::make_shared<const std::string>(std::move(svg));
                    shape.path_in_3mf.clear(); // named after the content
                }
            }
        }
    }

    if (volume.emboss_shape.has_value() && volume.emboss_shape->svg_file.has_value()) {
        EmbossShape::SvgFile &svg = *volume.emboss_shape->svg_file;
        svg.path.clear();
        // The name in the 3MF is made from the name of the user's file. Without data there is nothing to write.
        svg.path_in_3mf.clear();
        if (svg.file_data != nullptr) {
            svg.path_in_3mf  = "3D/shape_" + std::to_string(++svg_count) + ".svg";
            std::string data = *svg.file_data;
            if (values.redact(data))
                svg.file_data = std::make_shared<std::string>(std::move(data)); // the open project keeps its own
        }
    }

    for (TextureDisplacementLayer &layer : volume.texture_displacement_layers) {
        values.redact(layer.name);
        layer.path = file_name_only(layer.path); // the writer takes the type of the picture from it
        values.redact(layer.path);
        layer.path_in_3mf.clear();
        if (layer.image_data != nullptr) {
            const std::string image(layer.image_data->begin(), layer.image_data->end());
            const std::string plain = strip_image_texts(image);
            if (plain.size() != image.size())
                layer.image_data = std::make_shared<std::vector<unsigned char>>(plain.begin(), plain.end());
        }
    }
}

} // namespace

// ---- PrivateValues -----------------------------------------------------------------------------

void PrivateValues::add_pattern(const std::string &text, Kind kind)
{
    if (text.size() < 4 || text.size() > 64 * 1024)
        return;
    Pattern pattern{std::string(), kind, -1};
    pattern.text.reserve(text.size());
    for (char c : text)
        pattern.text += static_cast<char>(shared_lower(c));
    for (const Pattern &known : m_patterns)
        if (known.text == pattern.text)
            return;
    if (m_first.empty())
        m_first.assign(65536, -1);
    const size_t slot = (size_t(uint8_t(pattern.text[0])) << 8) | uint8_t(pattern.text[1]);
    pattern.next      = m_first[slot];
    m_first[slot]     = int(m_patterns.size());
    m_longest         = std::max(m_longest, pattern.text.size());
    m_patterns.emplace_back(std::move(pattern));
}

void PrivateValues::add_spellings(const std::string &text, Kind kind)
{
    const std::string json = json_spelling(text);
    add_pattern(text, kind);
    add_pattern(json, kind);
    add_pattern(json_spelling(json), kind);
    add_pattern(xml_escape(text), kind);
    add_pattern(xml_escape_double_quotes_attribute_value(text), kind);
    add_pattern(url_spelling(text, false), kind);
    add_pattern(url_spelling(text, true), kind);
}

void PrivateValues::add(const std::string &raw)
{
    const std::string value = boost::algorithm::trim_copy(raw);
    if (value.size() < 6 || is_loopback(value) || starts_with_date(value))
        return;
    const size_t digits = size_t(std::count_if(value.begin(), value.end(), shared_digit));
    const size_t dots   = size_t(std::count(value.begin(), value.end(), '.'));
    if (digits == value.size()) {
        // "100000" is a speed or an acceleration before it is a code.
        if (std::set<char>(value.begin(), value.end()).size() >= 3)
            add_spellings(value, Kind::Digits);
    } else if (digits + dots == value.size()) {
        if (is_ip4(value))
            add_spellings(value, Kind::Address);
    } else if (digits > 0 || dots > 0 || value.find('@') != std::string::npos || value.size() >= 16)
        add_spellings(value, value.size() < 10 ? Kind::Word : Kind::Anywhere);
}

void PrivateValues::add_address(const std::string &raw)
{
    const std::string address = boost::algorithm::trim_copy(raw);
    std::string       host    = address;
    if (const size_t scheme = host.find("://"); scheme != std::string::npos)
        host = host.substr(scheme + 3);
    const bool is_url = host.size() != address.size();
    const size_t rest = host.find_first_of("/?#");
    const std::string path = rest == std::string::npos ? std::string() : host.substr(rest);
    host = host.substr(0, rest);
    if (const size_t at = host.rfind('@'); at != std::string::npos && (is_url || host.find(':') < at)) {
        const std::string login = host.substr(0, at);
        host                    = host.substr(at + 1);
        if (const size_t colon = login.find(':'); colon != std::string::npos)
            add(login.substr(colon + 1));
    }
    std::string name = host;
    if (!name.empty() && name.front() == '[')
        name = name.substr(1, name.find(']') - 1);
    else if (std::count(name.begin(), name.end(), ':') == 1)
        name = name.substr(0, name.find(':'));
    if (is_loopback(name) && path.size() < 2)
        return;
    add(address);
    add(name);
}

void PrivateValues::add_home(const std::string &folder)
{
    std::string home = boost::algorithm::trim_copy(folder);
    while (!home.empty() && (home.back() == '/' || home.back() == '\\'))
        home.pop_back();
    // A root, or no folder at all, would take every path apart.
    if (home.size() < 4 || home.find_first_of("/\\") == std::string::npos || file_name_only(home).empty())
        return;
    add_spellings(home, Kind::Home);
    add_spellings(boost::algorithm::replace_all_copy(home, "\\", "/"), Kind::Home);
    if (home.size() > 1 && home[1] == ':')
        add_spellings(boost::algorithm::replace_all_copy(home, "/", "\\"), Kind::Home);
}

void PrivateValues::add_config(const DynamicPrintConfig &config)
{
    for (const std::string &key : config.keys()) {
        // The port names nobody; a user name is most often "admin" or "bblp"; the certificate file is a path.
        if (!is_secret_config_key(key) || key == "printhost_port" || key == "printhost_cafile")
            continue;
        std::vector<std::string> texts;
        if (const auto *text = dynamic_cast<const ConfigOptionString*>(config.option(key)))
            texts.push_back(text->value);
        else if (const auto *list = dynamic_cast<const ConfigOptionStrings*>(config.option(key)))
            texts = list->values;
        for (const std::string &text : texts)
            if (key != "printhost_user" || text.find('@') != std::string::npos)
                add_address(text);
    }
}

void PrivateValues::add_app_config(const AppConfig &config)
{
    for (const auto &[section, entries] : config.sections()) {
        const bool private_section = names_something_private(section);
        for (const auto &[key, value] : entries) {
            // The sections of access codes are filed under the serial numbers of the printers.
            if (private_section)
                add(key);
            const bool        is_private = private_section || names_something_private(key);
            const std::string text       = boost::algorithm::trim_copy(value);
            if (!text.empty() && (text.front() == '{' || text.front() == '[')) {
                const nlohmann::json node = nlohmann::json::parse(text, nullptr, false);
                if (!node.is_discarded()) {
                    add_json(*this, node, is_private, 0);
                    continue;
                }
            }
            if (is_private)
                add_address(text);
        }
    }
    for (const auto &[id, machine] : config.get_local_machines()) {
        add(id);
        add(machine.dev_id);
        add_address(machine.dev_ip);
    }
}

size_t PrivateValues::match(const std::string &text, size_t pos) const
{
    if (m_first.empty() || pos + 2 > text.size())
        return 0;
    size_t best = 0;
    for (int i = m_first[(size_t(shared_lower(text[pos])) << 8) | shared_lower(text[pos + 1])]; i >= 0; i = m_patterns[i].next) {
        const Pattern &pattern = m_patterns[i];
        const size_t   len     = pattern.text.size();
        if (len <= best || pos + len > text.size())
            continue;
        size_t k = 2;
        while (k < len && shared_lower(text[pos + k]) == static_cast<unsigned char>(pattern.text[k]))
            ++k;
        if (k != len)
            continue;
        const size_t end      = pos + len;
        const bool   escaped  = after_escape(text, pos);
        const char   before   = pos > 0 ? text[pos - 1] : ' ';
        const char   after    = end < text.size() ? text[end] : ' ';
        const bool   dot_more = after == '.' && end + 1 < text.size() && shared_digit(text[end + 1]);
        bool         ok       = true;
        switch (pattern.kind) {
        case Kind::Anywhere: break;
        case Kind::Home: ok = !shared_word(after); break;
        case Kind::Word: ok = (escaped || !shared_word(before)) && !shared_word(after); break;
        // Not the decimals of a number, and not a part of one.
        case Kind::Digits: ok = (escaped || (!shared_word(before) && before != '.')) && !shared_word(after) && !dot_more; break;
        case Kind::Address:
            ok = (escaped || (!shared_digit(before) && !(before == '.' && pos >= 2 && shared_digit(text[pos - 2])))) && !shared_digit(after) &&
                 !dot_more;
            break;
        }
        if (ok)
            best = len;
    }
    return best;
}

bool PrivateValues::redact(std::string &text) const
{
    std::string out;
    size_t      kept = 0; // text before this is in out
    for (size_t pos = 0; pos < text.size();) {
        size_t      len  = match(text, pos);
        const char *with = k_removed;
        if (len > 0) {
            // A home folder is replaced as a path, so the text around it still reads as one.
            if (separators_end(text, pos) != pos || (pos + 1 < text.size() && text[pos + 1] == ':' && separators_end(text, pos + 2) != pos + 2))
                with = k_home;
        } else if ((len = match_any_home(text, pos)) > 0)
            with = k_home;
        if (len == 0) {
            ++pos;
            continue;
        }
        out.append(text, kept, pos - kept);
        out += with;
        pos += len;
        kept = pos;
    }
    if (kept == 0)
        return false;
    out.append(text, kept, std::string::npos);
    text = std::move(out);
    return true;
}

bool PrivateValues::found_in(const std::string &text) const
{
    for (size_t pos = 0; pos < text.size(); ++pos)
        if (match(text, pos) > 0)
            return true;
    return false;
}

// ---- pictures ------------------------------------------------------------------------------------

std::string strip_image_texts(const std::string &image)
{
    static const std::string png_start("\x89PNG\r\n\x1a\n", 8);
    std::string              out;
    if (boost::starts_with(image, png_start)) {
        out = png_start;
        for (size_t pos = png_start.size(); pos < image.size();) {
            if (image.size() - pos < 12)
                return out; // data after the last whole chunk is no picture
            const size_t size = size_t(big_endian32(image, pos)) + 12;
            if (size > image.size() - pos)
                return image; // a cut picture: leave it to the reader
            const std::string type = image.substr(pos + 4, 4);
            if (type != "tEXt" && type != "zTXt" && type != "iTXt" && type != "eXIf" && type != "tIME")
                out.append(image, pos, size);
            pos += size;
            if (type == "IEND")
                break;
        }
        return out;
    }
    if (image.size() > 4 && uint8_t(image[0]) == 0xFF && uint8_t(image[1]) == 0xD8) {
        out.append(image, 0, 2);
        for (size_t pos = 2; pos + 4 <= image.size();) {
            const uint8_t marker = uint8_t(image[pos + 1]);
            if (uint8_t(image[pos]) != 0xFF)
                return image;
            if (marker == 0xFF) { // a fill byte
                ++pos;
                continue;
            }
            if (marker == 0xDA) { // the picture itself, to the end
                out.append(image, pos, std::string::npos);
                return out;
            }
            const size_t size = ((size_t(uint8_t(image[pos + 2])) << 8) | uint8_t(image[pos + 3])) + 2;
            if (size < 4 || size > image.size() - pos)
                return image;
            // APP0 (JFIF), APP2 (colour profile) and APP14 (Adobe colours) say how to show it; a comment and the others do not.
            const bool app  = marker >= 0xE0 && marker <= 0xEF;
            const bool keep = marker != 0xFE && (!app || marker == 0xE0 || marker == 0xE2 || marker == 0xEE);
            if (keep)
                out.append(image, pos, size);
            pos += size;
        }
        return image;
    }
    return image;
}

// ---- the parts of a project ------------------------------------------------------------------------

void scrub_config(DynamicPrintConfig &config, const PrivateValues &values)
{
    for (const std::string &key : config.keys()) {
        if (is_shared_copy_excluded_key(key)) {
            config.erase(key);
            continue;
        }
        ConfigOption *option = config.option(key);
        if (auto *text = dynamic_cast<ConfigOptionString*>(option))
            values.redact(text->value);
        else if (auto *list = dynamic_cast<ConfigOptionStrings*>(option))
            for (std::string &item : list->values)
                values.redact(item);
    }
}

void scrub_model(Model &model, const PrivateValues &values)
{
    for (auto &[id, material] : model.materials) {
        for (auto &[name, value] : material->attributes)
            values.redact(value);
        scrub_model_config(material->config, values);
    }

    int svg_count = 0;
    for (ModelObject *object : model.objects) {
        values.redact(object->name);
        values.redact(object->module_name);
        object->input_file.clear();
        object->layerling_design.clear();
        scrub_model_config(object->config, values);
        for (auto &[range, config] : object->layer_config_ranges) {
            DynamicPrintConfig copy = config.get();
            scrub_config(copy, values);
            config.assign_config(std::move(copy));
        }
        ImageObjectRecipe &recipe = object->image_object_recipe;
        values.redact(recipe.image_name);
        values.redact(recipe.settings);
        recipe.source_png = strip_image_texts(recipe.source_png);
        for (ModelVolume *volume : object->volumes)
            scrub_volume(*volume, values, svg_count);
    }

    for (auto &[plate, info] : model.plates_custom_gcodes)
        for (CustomGCode::Item &item : info.gcodes) {
            values.redact(item.extra);
            values.redact(item.color); // the message of a pause
        }

    // Shared with the open project: new ones, never a change in place.
    if (model.design_info != nullptr) {
        auto info = std::make_shared<ModelDesignInfo>(*model.design_info);
        info->DesignerUserId.clear();
        values.redact(info->DesignId);
        values.redact(info->Designer);
        model.design_info = std::move(info);
    }
    if (model.model_info != nullptr) {
        auto info = std::make_shared<ModelInfo>(*model.model_info);
        info->cover_file.clear(); // one of the attached files
        for (std::string *text : {&info->license, &info->description, &info->copyright, &info->model_name, &info->origin})
            values.redact(*text);
        // Whatever else a loaded file carried is not known here, so only the names of the 3MF standard stay.
        static const std::set<std::string> known{"Title", "Description", "Copyright", "LicenseTerms", "License", "Rating", "Origin",
                                                 "CreationDate", "ModificationDate"};
        for (auto it = info->metadata_items.begin(); it != info->metadata_items.end();) {
            if (known.count(it->first) == 0)
                it = info->metadata_items.erase(it);
            else {
                values.redact(it->second);
                ++it;
            }
        }
        model.model_info = std::move(info);
    }
    model.profile_info.reset();
    model.pricing  = {};
    model.showcase = {};
    model.mk_name.clear();
    model.mk_version.clear();
    model.md_name.clear();
    model.md_value.clear();
    model.texture_mesh.reset();
}

void scrub_plate(PlateData &plate, const PrivateValues &values)
{
    values.redact(plate.plate_name);
    scrub_config(plate.config, values);
    plate.dual_nozzle_confirm.clear();
    plate.print_history.clear();
    for (std::string *text : {&plate.gcode_file, &plate.gcode_file_md5, &plate.thumbnail_file, &plate.no_light_thumbnail_file, &plate.top_file,
                              &plate.pick_file, &plate.pattern_bbox_file})
        text->clear();
    plate.is_sliced_valid = false;
    plate.warnings.clear();
}

// ---- reading the finished file -----------------------------------------------------------------------

// Looks through one entry of the archive piece by piece, so a large mesh is never in memory as text.
class EntryScanner
{
public:
    EntryScanner(const PrivateValues &values, bool is_model) : m_values(values), m_is_model(is_model) {}

    void feed(const char *data, size_t size)
    {
        if (m_found)
            return;
        m_text.append(data, size);
        scan(false);
    }
    bool finish()
    {
        if (!m_found)
            scan(true);
        return m_found;
    }

private:
    static constexpr size_t context = 4; // characters match() looks at before and after a value

    void scan(bool last)
    {
        for (;;) {
            if (m_in_mesh) {
                // Between these tags the writer puts coordinates, indices and paint, no text.
                const size_t close = m_text.find("</mesh>");
                if (close == std::string::npos) {
                    if (m_text.size() > 6)
                        m_text.erase(0, m_text.size() - 6);
                    return;
                }
                m_text.erase(0, close);
                m_pos     = 0;
                m_in_mesh = false;
            }
            const size_t open  = m_is_model ? m_text.find("<mesh>", m_pos) : std::string::npos;
            const size_t ahead = m_values.m_longest + context;
            size_t       end   = m_text.size();
            if (open != std::string::npos)
                end = open;
            else if (!last)
                end = m_text.size() > ahead ? m_text.size() - ahead : 0;
            for (; m_pos < end; ++m_pos)
                if (m_values.match(m_text, m_pos) > 0) {
                    m_found = true;
                    return;
                }
            if (open == std::string::npos) {
                if (m_pos > context) {
                    m_text.erase(0, m_pos - context);
                    m_pos = context;
                }
                return;
            }
            m_text.erase(0, open + 6);
            m_pos     = 0;
            m_in_mesh = true;
        }
    }

    const PrivateValues &m_values;
    const bool           m_is_model;
    std::string          m_text;
    size_t               m_pos     = 0;
    bool                 m_in_mesh = false;
    bool                 m_found   = false;
};

bool verify(const std::string &path, const PrivateValues &values)
{
    MZ_Archive archive;
    if (!archive.open_reader(path))
        return false;
    const mz_uint count = mz_zip_reader_get_num_files(&archive.arch);
    if (count == 0)
        return false;
    for (mz_uint i = 0; i < count; ++i) {
        mz_zip_archive_file_stat stat;
        if (!mz_zip_reader_file_stat(&archive.arch, i, &stat))
            return false;
        const std::string name(stat.m_filename);
        if (values.found_in(name))
            return false;
        if (stat.m_is_directory)
            continue;
        EntryScanner scanner(values, boost::algorithm::iends_with(name, ".model"));
        const auto   sink = [](void *opaque, mz_uint64, const void *data, size_t size) -> size_t {
            static_cast<EntryScanner*>(opaque)->feed(static_cast<const char*>(data), size);
            return size;
        };
        if (!mz_zip_reader_extract_to_callback(&archive.arch, i, sink, &scanner, 0) || scanner.finish())
            return false;
    }
    return true;
}

// ---- the file ------------------------------------------------------------------------------------------

bool store(const Params &params, const PrivateValues &values, std::string &error)
{
    namespace fs = boost::filesystem;
    error.clear();
    if (params.model == nullptr || params.config == nullptr || params.path.empty() || params.work_folder.empty()) {
        error = "nothing to write";
        return false;
    }
    const fs::path            target(path_from_utf8(params.path));
    const fs::path            work(path_from_utf8(params.work_folder));
    boost::system::error_code ec;
    if (fs::symlink_status(work, ec).type() != fs::file_not_found) {
        error = "the folder for intermediate files is in use";
        return false;
    }

    bool ok = false;
    try {
        // The copy has the ids of the open project's model. Its own backup folder comes first: without one the writer would
        // make one up from that id, which can be the folder of the open project.
        Model copy(*params.model);
        copy.set_backup_path(params.work_folder);
        struct Detach
        {
            Model &model;
            ~Detach() { model.set_backup_path("detach"); } // or its destructor queues a removal for the id of the open project
        } detach{copy};

        scrub_model(copy, values);
        DynamicPrintConfig config = *params.config;
        scrub_config(config, values);
        std::vector<std::unique_ptr<Preset>> presets;
        for (const Preset *preset : params.project_presets) {
            if (preset == nullptr)
                continue;
            presets.emplace_back(std::make_unique<Preset>(*preset));
            Preset &own = *presets.back();
            scrub_config(own.config, values);
            values.redact(own.name);
            values.redact(own.description);
            own.user_id.clear();
            own.sync_info.clear();
            own.ini_str.clear();
        }
        const auto picture = [](const std::vector<ThumbnailData*> &list, size_t i) -> ThumbnailData* {
            return i < list.size() && list[i] != nullptr && list[i]->is_valid() ? list[i] : nullptr;
        };
        for (size_t i = 0; i < params.plates.size(); ++i) {
            PlateData *plate = params.plates[i];
            if (plate == nullptr)
                continue;
            scrub_plate(*plate, values);
            // The writer names a plate's pictures in the settings of the model when these say that there is one.
            plate->plate_thumbnail.reset();
            if (ThumbnailData *own = picture(params.thumbnails, i))
                plate->plate_thumbnail.load_from(*own);
            plate->no_light_thumbnail_file = picture(params.no_light_thumbnails, i) != nullptr ? "valid_no_light" : "";
            plate->top_file                = picture(params.top_thumbnails, i) != nullptr ? "valid_top" : "";
            plate->pick_file               = picture(params.pick_thumbnails, i) != nullptr ? "valid_pick" : "";
        }

        StoreParams to_store;
        to_store.path                    = params.path;
        to_store.model                   = &copy;
        to_store.plate_data_list         = params.plates;
        to_store.config                  = &config;
        to_store.thumbnail_data          = params.thumbnails;
        to_store.no_light_thumbnail_data = params.no_light_thumbnails;
        to_store.top_thumbnail_data      = params.top_thumbnails;
        to_store.pick_thumbnail_data     = params.pick_thumbnails;
        // No project (ids of the account it was published from), no G-code, no attached files.
        to_store.strategy = SaveStrategy::SplitModel | SaveStrategy::ShareMesh | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary |
                            SaveStrategy::Zip64;
        for (const std::unique_ptr<Preset> &preset : presets)
            to_store.project_presets.push_back(preset.get());

        ok = store_bbs_3mf(to_store);
        if (!ok)
            error = "the 3MF could not be written";
    } catch (const std::exception &e) {
        BOOST_LOG_TRIVIAL(error) << "project copy: " << e.what();
        error = "the 3MF could not be written";
        ok    = false;
    }
    if (ok && !verify(params.path, values)) {
        // Neither the value nor the entry: this text reaches the log and the plugin.
        BOOST_LOG_TRIVIAL(error) << "project copy: the finished file did not pass the check for private values";
        error = "the copy did not pass the check for private values";
        ok    = false;
    }
    if (!ok) {
        fs::remove(target, ec);
        fs::remove(path_from_utf8(params.path + ".tmp"), ec); // the writer's name until it is done
    }
    fs::remove_all(work, ec);
    return ok;
}

}} // namespace Slic3r::SharedProjectCopy
