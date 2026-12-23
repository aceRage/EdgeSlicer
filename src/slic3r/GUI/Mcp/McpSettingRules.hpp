#pragma once

#include <string>

namespace Slic3r { namespace GUI { namespace Mcp {

// Edge, the MCP port: the preset settings settings_set will not write and settings_get will not read.
// Not in OrcaSlicer (#17819), whose settings_set writes any key of a preset.
//
// settings_set changes the edited copy of the selected printer, process or filament preset, nothing else: it has
// no route to the app's own configuration (the Preferences keys), to the command line (agent test mode, the data
// folder, the endpoint) or to another preset. Of the preset keys themselves, three classes are refused:
//
//   connection  where and how the app reaches a printer: host_type, print_host, print_host_webui, bbl_use_printhost,
//               flashforge_serial_number, hub_token and every printhost_* key. A test printer comes from a preset that has one
//               (the launcher seeds it, at a reserved test address); no command points a preset at an address.
//   program     what runs or loads code: post_process and every post_process* key, and every key with "plugin" in
//               its name (plugins, slicing_pipeline_plugin, print_plugin_config_overrides).
//   file        a path the app opens by itself: bed_custom_model, bed_custom_texture. A path on another machine
//               there would make the app reach for it.
//
// The chokepoints of agent test mode still refuse the connection and the program whatever a preset says; this
// list keeps a command from setting them up in the first place.
//
// Reading: the keys that hold a secret (printhost_apikey, printhost_user, printhost_password, hub_token) are not
// read.

// The class ("connection", "program", "file") settings_set refuses `key` for, or "" when it may be written.
std::string refused_write_class(const std::string& key);
// The same for a setting field as widget_set and widget_click see it (review fix 2026-12-18, owner D3): `field_key`
// is the key a field's tooltip names ("parameter name: print_host", or "nozzle_diameter[1]" for one value of a
// list); the index is dropped before the check. "" for a field bound to no key.
std::string refused_write_class_of_field(const std::string& field_key);
// True when settings_get does not give `key`'s value.
bool refused_read(const std::string& key);
// True when settings_get does not give this value of `key`, which it gives otherwise: a printer address that
// carries a user name or password.
bool refused_read_value(const std::string& key, const std::string& value);
// What to tell the caller about a refused class.
std::string refused_class_reason(const std::string& cls);

}}} // namespace Slic3r::GUI::Mcp
