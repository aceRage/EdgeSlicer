import os
import json
import re
import argparse
from pathlib import Path

OBSOLETE_KEYS = {
    "acceleration", "scale", "rotate", "duplicate", "duplicate_grid",
    "bed_size", "print_center", "g0", "wipe_tower_per_color_wipe",
    "support_sharp_tails", "support_remove_small_overhangs", "support_with_sheath",
    "tree_support_collision_resolution", "tree_support_with_infill",
    "max_volumetric_speed", "max_print_speed", "support_closing_radius",
    "remove_freq_sweep", "remove_bed_leveling", "remove_extrusion_calibration",
    "support_transition_line_width", "support_transition_speed", "bed_temperature",
    "bed_temperature_initial_layer", "can_switch_nozzle_type", "can_add_auxiliary_fan",
    "extra_flush_volume", "spaghetti_detector", "adaptive_layer_height",
    "z_hop_type", "z_lift_type", "bed_temperature_difference", "long_retraction_when_cut",
    "retraction_distance_when_cut", "extruder_type", "internal_bridge_support_thickness",
    "extruder_clearance_max_radius", "top_area_threshold", "reduce_wall_solid_infill",
    "filament_load_time", "filament_unload_time", "smooth_coefficient",
    "overhang_totally_speed", "silent_mode", "overhang_speed_classic"
}

# Utility functions for printing messages in different colors.
def print_error(msg):
    print(f"\033[91m[ERROR]\033[0m {msg}")  # Red

def print_warning(msg):
    print(f"\033[93m[WARNING]\033[0m {msg}")  # Yellow

def print_info(msg):
    print(f"\033[94m[INFO]\033[0m {msg}")  # Blue

def print_success(msg):
    print(f"\033[92m[SUCCESS]\033[0m {msg}")  # Green


# Add helper function for duplicate key detection.
def no_duplicates_object_pairs_hook(pairs):
    seen = {}
    for key, value in pairs:
        if key in seen:
            raise ValueError(f"Duplicate key detected: {key}")
        seen[key] = value
    return seen

# NOTE: currently Orca expects compatible_printers to be a defined in every instantiation profile, inheritation is not supported in Profile page
def check_filament_compatible_printers(vendor_folder):
    """
    Checks JSON files in the vendor folder for missing or empty 'compatible_printers'
    when 'instantiation' is flagged as true.

    Parameters:
        vendor_folder (str or Path): The directory to search for JSON profile files.

    Returns:
        int: The number of profiles with missing or empty 'compatible_printers'.
    """
    error = 0
    vendor_path = Path(vendor_folder)
    if not vendor_path.exists():
        return 0
    
    profiles = {}

    # Use rglob to recursively find .json files.
    for file_path in vendor_path.rglob("*.json"):
        try:
            with open(file_path, 'r', encoding='UTF-8') as fp:
                # Use custom hook to detect duplicates.
                data = json.load(fp, object_pairs_hook=no_duplicates_object_pairs_hook)
        except ValueError as ve:
            print_error(f"Duplicate key error in {file_path}: {ve}")
            error += 1
            continue
        except Exception as e:
            print_error(f"Error processing {file_path}: {e}")
            error += 1
            continue

        # Vendor folders also hold data files that are not presets (Snapmaker's filament colour /
        # compatibility / hot-bed tables): no "name", nothing to check.
        if not isinstance(data, dict) or 'name' not in data:
            continue
        profile_name = data['name']
        if profile_name in profiles:
            print_error(f"Duplicated profile {profile_name}: {file_path}")
            error += 1
            continue

        profiles[profile_name] = {
            'file_path': file_path,
            'content': data,
        }
    
    def get_property(profile, key):
        content = profile['content']
        if key in content:
            return content[key]
        return None

    def get_inherit_property(profile, key):
        content = profile['content']
        if key in content:
            return content[key]

        if 'inherits' in content:
            inherits = content['inherits']
            if inherits not in profiles:
                raise ValueError(f"Parent profile not found: {inherits}, referrenced in {profile['file_path']}")
            
            return get_inherit_property(profiles[inherits], key)
        
        return None

    for profile in profiles.values():
        instantiation = str(profile['content'].get("instantiation", "")).lower() == "true"
        if instantiation:
            try:
                compatible_printers = get_property(profile, "compatible_printers")
                if not compatible_printers or (isinstance(compatible_printers, list) and not compatible_printers):
                    print_error(f"'compatible_printers' missing in {profile['file_path']}")
                    error += 1
            except ValueError as ve:
                print_error(f"Unable to parse {profile['file_path']}: {ve}")
                error += 1
                continue

    return error

def load_available_filament_profiles(profiles_dir, vendor_name):
    """
    Load all available filament profiles from a vendor's directory.
    
    Parameters:
        profiles_dir (Path): The directory containing vendor profile directories
        vendor_name (str): The name of the vendor directory
        
    Returns:
        set: A set of filament profile names
    """
    profiles = set()
    vendor_path = profiles_dir / vendor_name / "filament"
    
    if not vendor_path.exists():
        return profiles
    
    for file_path in vendor_path.rglob("*.json"):
        try:
            with open(file_path, 'r', encoding='UTF-8') as fp:
                data = json.load(fp)
                if "name" in data:
                    profiles.add(data["name"])
        except Exception as e:
            print_error(f"Error loading filament profile {file_path}: {e}")
    
    return profiles

def check_machine_default_materials(profiles_dir, vendor_name):
    """
    Checks if default materials referenced in machine profiles exist in 
    the vendor's filament library or in the global OrcaFilamentLibrary.
    
    Parameters:
        profiles_dir (Path): The base profiles directory
        vendor_name (str): The vendor name to check
        
    Returns:
        int: Number of missing filament references found
        int: the number of warnings found (0 or 1)
    """
    error_count = 0
    machine_dir = profiles_dir / vendor_name / "machine"
    
    if not machine_dir.exists():
        print_warning(f"No machine profiles found for vendor: {vendor_name}")
        return 0, 1
        
    # Load available filament profiles
    vendor_filaments = load_available_filament_profiles(profiles_dir, vendor_name)
    global_filaments = load_available_filament_profiles(profiles_dir, "OrcaFilamentLibrary")
    all_available_filaments = vendor_filaments.union(global_filaments)
    
    # Check each machine profile
    for file_path in machine_dir.rglob("*.json"):
        try:
            with open(file_path, 'r', encoding='UTF-8') as fp:
                data = json.load(fp)
                
            default_materials = None
            if "default_materials" in data:
                default_materials = data["default_materials"]
            elif "default_filament_profile" in data:
                default_materials = data["default_filament_profile"]
                
            if default_materials:
                if isinstance(default_materials, list):
                    for material in default_materials:
                        if material not in all_available_filaments:
                            print_error(f"Missing filament profile: '{material}' referenced in {file_path.relative_to(profiles_dir)}")
                            error_count += 1
                else:
                    # Handle semicolon-separated list of materials in a string
                    if ";" in default_materials:
                        for material in default_materials.split(";"):
                            material = material.strip()
                            if material and material not in all_available_filaments:
                                print_error(f"Missing filament profile: '{material}' referenced in {file_path.relative_to(profiles_dir)}")
                                error_count += 1
                    else:
                        # Single material in a string
                        if default_materials not in all_available_filaments:
                            print_error(f"Missing filament profile: '{default_materials}' referenced in {file_path.relative_to(profiles_dir)}")
                            error_count += 1
                        
        except Exception as e:
            print_error(f"Error processing machine profile {file_path}: {e}")
            error_count += 1
            
    return error_count, 0

def check_name_consistency(profiles_dir, vendor_name):
    """
    Make sure filament profile names match in both vendor json and subpath files.
    Filament profiles work only if the name in <vendor>.json matches the name in sub_path file,
    or if it's one of the sub_path file's `renamed_from`.

    Parameters:
        profiles_dir (Path): Base profiles directory
        vendor_name (str): Vendor name

    Returns:
        int: Number of errors found
        int: Number of warnings found (0 or 1)
    """
    error_count = 0
    vendor_dir = profiles_dir / vendor_name
    vendor_file = profiles_dir / (vendor_name + ".json")
    
    if not vendor_file.exists():
        print_warning(f"No profiles found for vendor: {vendor_name} at {vendor_file}")
        return 0, 1
    
    try:
        with open(vendor_file, 'r', encoding='UTF-8') as fp:
            data = json.load(fp)
    except Exception as e:
        print_error(f"Error loading vendor profile {vendor_file}: {e}")
        return 1, 0

    for section in ['filament_list', 'machine_model_list', 'machine_list', 'process_list']:
        if section not in data:
            continue
        
        for child in data[section]:
            name_in_vendor = child['name']
            sub_path = child['sub_path']
            sub_file = vendor_dir / sub_path

            if not sub_file.exists():
                print_error(f"Missing sub profile: '{sub_path}' declared in {vendor_file.relative_to(profiles_dir)}")
                error_count += 1
                continue

            try:
                with open(sub_file, 'r', encoding='UTF-8') as fp:
                    sub_data = json.load(fp)
            except Exception as e:
                print_error(f"Error loading profile {sub_file}: {e}")
                error_count += 1
                continue

            name_in_sub = sub_data['name']

            if name_in_sub == name_in_vendor:
                continue

            # if 'renamed_from' in sub_data:
            #     renamed_from = [n.strip() for n in sub_data['renamed_from'].split(';')]
            #     if name_in_vendor in renamed_from:
            #         continue

            print_error(f"{section} name mismatch: required '{name_in_vendor}' in {vendor_file.relative_to(profiles_dir)} but found '{name_in_sub}' in {sub_file.relative_to(profiles_dir)}")
            error_count += 1
    
    return error_count, 0

def check_filament_id(vendor, vendor_folder):
    """
    Make sure filament_id is not longer than 8 characters, otherwise AMS won't work properly
    """
    if vendor not in ('BBL', 'OrcaFilamentLibrary'):
        return 0
    
    error = 0
    vendor_path = Path(vendor_folder)
    if not vendor_path.exists():
        return 0

    # Use rglob to recursively find .json files.
    for file_path in vendor_path.rglob("*.json"):
        try:
            with open(file_path, 'r', encoding='UTF-8') as fp:
                # Use custom hook to detect duplicates.
                data = json.load(fp, object_pairs_hook=no_duplicates_object_pairs_hook)
        except ValueError as ve:
            print_error(f"Duplicate key error in {file_path}: {ve}")
            error += 1
            continue
        except Exception as e:
            print_error(f"Error processing {file_path}: {e}")
            error += 1
            continue
        if not isinstance(data, dict) or 'name' not in data:
            continue  # data file, not a preset

        if 'filament_id' not in data:
            continue
            
        filament_id = data['filament_id']

        if len(filament_id) > 8:
            error += 1
            print_error(f"Filament id too long \"{filament_id}\": {file_path}")
    
    return error

def check_obsolete_keys(profiles_dir, vendor_name):
    """
    Check for obsolete keys in all filament profiles for a vendor.

    Parameters:
        profiles_dir (Path): Base profiles directory
        vendor_name (str): Vendor name
        obsolete_keys (set): Set of obsolete key names to check

    Returns:
        int: Number of obsolete keys found
    """
    error_count = 0
    vendor_path = profiles_dir / vendor_name / "filament"

    if not vendor_path.exists():
        return 0

    for file_path in vendor_path.rglob("*.json"):
        try:
            with open(file_path, "r", encoding="UTF-8") as fp:
                data = json.load(fp)
        except Exception as e:
            print_warning(f"Error reading profile {file_path.relative_to(profiles_dir)}: {e}")
            error_count += 1
            continue

        for key in data.keys():
            if key in OBSOLETE_KEYS:
                print_warning(f"Obsolete key: '{key}' found in {file_path.relative_to(profiles_dir)}")
                error_count += 1

    return error_count


# EdgeSlicer: every non-Bambu printer slices with the Type 2 wipe tower unless its owner picks Type 1
# (Orca #12781, owner decision 2026-10-28). Upstream profile syncs (Qidi, Flashforge Creator 5) set
# "wipe_tower_type": "type1", which would silently change those printers' G-code. Machine profiles
# allowed to ship Type 1 go here, as "<vendor>/<file name>"; empty for now.
WIPE_TOWER_TYPE1_ALLOW = set()


def check_wipe_tower_type(profiles_dir, vendor_name):
    """Error for a non-BBL machine profile that sets wipe_tower_type to type1 (not allow-listed)."""
    if vendor_name == "BBL":
        return 0
    machine_dir = profiles_dir / vendor_name / "machine"
    if not machine_dir.exists():
        return 0
    error_count = 0
    for file_path in machine_dir.rglob("*.json"):
        try:
            with open(file_path, "r", encoding="UTF-8") as fp:
                data = json.load(fp)
        except Exception:
            continue  # unreadable JSON is reported by the other checks
        if not isinstance(data, dict) or data.get("wipe_tower_type") != "type1":
            continue
        if f"{vendor_name}/{file_path.name}" in WIPE_TOWER_TYPE1_ALLOW:
            continue
        print_error(f"wipe_tower_type is type1 in a non-Bambu machine profile (EdgeSlicer keeps these on Type 2; "
                    f"drop the key or add it to WIPE_TOWER_TYPE1_ALLOW): {file_path.relative_to(profiles_dir)}")
        error_count += 1
    return error_count


def _case_exact_is_file(base_dir, rel_path):
    """
    True only if rel_path exists under base_dir with EXACTLY this spelling.

    Path.is_file() asks the filesystem, and NTFS (Windows) and APFS (macOS) answer
    case-insensitively: 'biqu_b1_...stl' happily resolves to 'BIQU_B1_...stl'. CI runs
    on ext4, which does not, so a mis-cased reference passed every local run and failed
    every CI run -- exactly the class of bug that kept this gate red. Compare each path
    component against an actual directory listing instead, so the answer is the same
    on every platform and a mis-cased reference is an error everywhere.
    """
    current = Path(base_dir)
    if not current.is_dir():
        return False
    parts = [part for part in str(rel_path).replace("\\", "/").split("/") if part and part != "."]
    if not parts:
        return False
    for index, part in enumerate(parts):
        try:
            entries = os.listdir(current)
        except OSError:
            return False
        if part not in entries:
            return False
        current = current / part
        if index < len(parts) - 1 and not current.is_dir():
            return False
    return current.is_file()


def _build_name_index(vendor_dir, subdir):
    """
    Index every json under vendor_dir/subdir by its own "name" field.

    This mirrors PresetCollection::find_preset() in Preset.cpp, which resolves an
    "inherits" value against the preset *name* wherever it lives in the vendor tree --
    not against a sibling file called "<inherits>.json". A path-based check produces
    hundreds of false positives, because a parent often lives in a different directory
    than the child that inherits it.
    """
    index = {}
    base = vendor_dir / subdir
    if not base.is_dir():
        return index

    for file_path in base.rglob("*.json"):
        try:
            with open(file_path, "r", encoding="UTF-8") as fp:
                data = json.load(fp)
        except Exception:
            continue
        name = data.get("name")
        if name and name not in index:
            index[name] = data

    return index


def check_asset_files(profiles_dir, vendor_name):
    """
    Verify that every file a profile *names* actually exists on disk.

    check_name_consistency() only proves a `sub_path` file exists; it says nothing
    about the bed model/texture, the printer-picker cover image, or the parent preset
    an "inherits" key points at. Each of those fails silently at runtime -- every load
    site gates on exists() or swallows the exception -- so a missing one degrades the
    bed or the printer picker with no log line, and nothing in CI catches it today.

    Checks: bed_model / bed_texture named by each machine json; the
    "<model>_cover.png" Plater.cpp derives for each machine_model_list entry; and
    that every "inherits" resolves to a preset of the same type.

    Parameters:
        profiles_dir (Path): Base profiles directory
        vendor_name (str): Vendor name

    Returns:
        int: Number of errors found
        int: Number of warnings found
    """
    error_count = 0
    warning_count = 0
    vendor_dir = profiles_dir / vendor_name
    vendor_file = profiles_dir / (vendor_name + ".json")

    if not vendor_file.exists() or not vendor_dir.is_dir():
        return 0, 0

    try:
        with open(vendor_file, "r", encoding="UTF-8") as fp:
            data = json.load(fp)
    except Exception as e:
        print_error(f"Error loading vendor profile {vendor_file}: {e}")
        return 1, 0

    indexes = {kind: _build_name_index(vendor_dir, kind)
               for kind in ("machine", "filament", "process")}

    # Filament presets may inherit from the shared OrcaFilamentLibrary, which
    # PresetBundle loads from disk into the same pool as the vendor's own presets
    # (PresetBundle.cpp, ORCA_FILAMENT_LIBRARY). Those parents are resolvable at
    # runtime even though they live outside this vendor's folder, so index them too.
    if vendor_name != "OrcaFilamentLibrary":
        shared = _build_name_index(profiles_dir / "OrcaFilamentLibrary", "filament")
        for name, preset in shared.items():
            indexes["filament"].setdefault(name, preset)

    def check_inherits(preset, kind, origin):
        """Walk the inherits chain, reporting a missing parent or a cycle once."""
        nonlocal error_count
        seen = {preset.get("name")}
        parent = preset.get("inherits")
        while parent:
            if parent in seen:
                print_error(f"Inherits cycle: '{parent}' reached again from {origin}")
                error_count += 1
                return
            seen.add(parent)
            target = indexes[kind].get(parent)
            if target is None:
                print_error(f"Missing {kind} parent: '{parent}' inherited by {origin}")
                error_count += 1
                return
            parent = target.get("inherits")

    def load_sub(sub_path):
        """Load a sub profile, or None if check_name_consistency already reported it."""
        sub_file = vendor_dir / sub_path
        if not sub_file.exists():
            return None, None
        try:
            with open(sub_file, "r", encoding="UTF-8") as fp:
                return json.load(fp), sub_file
        except Exception:
            return None, None

    # Machine presets: bed_model / bed_texture files, plus the inherits chain.
    for section in ("machine_model_list", "machine_list"):
        for child in data.get(section, []):
            sub_path = child.get("sub_path")
            if not sub_path:
                continue
            preset, sub_file = load_sub(sub_path)
            if preset is None:
                continue

            origin = sub_file.relative_to(profiles_dir)
            check_inherits(preset, "machine", origin)

            for key in ("bed_model", "bed_texture"):
                value = preset.get(key, "")
                if isinstance(value, list):
                    value = value[0] if value else ""
                if not value:
                    continue
                if not _case_exact_is_file(vendor_dir, value):
                    print_error(f"Missing {key}: '{value}' referenced in {origin}")
                    error_count += 1

    # The cover image Plater.cpp derives from the model name at runtime.
    for child in data.get("machine_model_list", []):
        model_name = child.get("name")
        if not model_name:
            continue
        if not _case_exact_is_file(vendor_dir, f"{model_name}_cover.png"):
            print_error(f"Missing cover image: '{model_name}_cover.png' for machine model "
                        f"'{model_name}' in {vendor_file.relative_to(profiles_dir)}")
            error_count += 1
        # ConfigWizard.cpp's legacy tile; a miss only downgrades to a placeholder icon.
        if not _case_exact_is_file(vendor_dir, f"{model_name}_thumbnail.png"):
            warning_count += 1

    # Filament / process presets: the inherits chain.
    for section, kind in (("filament_list", "filament"), ("process_list", "process")):
        for child in data.get(section, []):
            sub_path = child.get("sub_path")
            if not sub_path:
                continue
            preset, sub_file = load_sub(sub_path)
            if preset is None:
                continue
            check_inherits(preset, kind, sub_file.relative_to(profiles_dir))

    return error_count, warning_count


# The preset lists translate a stock process preset's description, which works only while its text is, letter for
# letter, a source string of ProfileDescription.hpp that the translation files know (between April 2025 and
# December 2026 none was). These vendors' descriptions are ours to translate, all of them. Another vendor may
# write texts of its own, shown as they are; but the standard sentences it shares with Bambu must match too.
DESCRIPTION_VENDORS = {"BBL", "Snapmaker"}
STANDARD_DESCRIPTION = re.compile(r"Compared with the default profile of |It has (a|the) ")


def load_description_sources(repo_dir):
    """The source strings of ProfileDescription.hpp"""
    text = (repo_dir / "src" / "slic3r" / "Utils" / "ProfileDescription.hpp").read_text(encoding="utf-8")
    return set(re.findall(r'^\s*L\("(.+)"\),\s*$', text, re.MULTILINE))


def check_description_catalogs(repo_dir, sources):
    """Every source string has to be in the .pot and in every .po file, translated or not. Returns the errors."""
    if not sources:
        print_error("ProfileDescription.hpp: no source strings found")
        return 1
    errors = 0
    i18n_dir = repo_dir / "localization" / "i18n"
    for path in sorted(i18n_dir.glob("*.pot")) + sorted(i18n_dir.glob("*/*.po")):
        # read_text() gives "\n" line ends; a wrapped string is joined again before the search.
        text = path.read_text(encoding="utf-8").replace('"\n"', "")
        for source in sorted(sources):
            if f'\nmsgid "{source}"\n' not in text:
                print_error(f"{path.name} does not have the preset description \"{source}\"")
                errors += 1
    return errors


def check_process_descriptions(profiles_dir, vendor_name, sources):
    """
    Check that the descriptions of a vendor's process presets can be translated.

    Returns:
        int: Number of errors found
        int: Number of warnings found
    """
    errors = 0
    warnings = 0
    for path in sorted((profiles_dir / vendor_name / "process").rglob("*.json")):
        try:
            description = json.loads(path.read_text(encoding="utf-8-sig")).get("description", "").strip()
        except ValueError:
            continue  # the other checks report a broken file
        if not description or description in sources:
            continue
        message = f"{vendor_name}: the description of {path.name} is not in src/slic3r/Utils/ProfileDescription.hpp: \"{description}\""
        if vendor_name in DESCRIPTION_VENDORS or STANDARD_DESCRIPTION.match(description):
            print_error(message)
            errors += 1
        else:
            print_warning(message)
            warnings += 1
    return errors, warnings


def main():
    parser = argparse.ArgumentParser(
        description="Check 3D printer profiles for common issues",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter
    )
    parser.add_argument("--vendor", type=str, help="Specify a single vendor to check")
    parser.add_argument("--check-filaments", action="store_true", help="Check 'compatible_printers' in filament profiles")
    parser.add_argument("--check-materials", action="store_true", help="Check default materials in machine profiles")
    parser.add_argument("--check-obsolete-keys", action="store_true", help="Warn if obsolete keys are found in filament profiles")
    parser.add_argument("--check-assets", dest="check_assets", action="store_true", default=True,
                        help="Check that bed models/textures, cover images and 'inherits' parents all resolve")
    parser.add_argument("--no-check-assets", dest="check_assets", action="store_false",
                        help="Skip the asset/inherits existence check")
    args = parser.parse_args()

    print_info("Checking profiles ...")

    script_dir = Path(__file__).resolve().parent
    profiles_dir = script_dir.parent / "resources" / "profiles"
    checked_vendor_count = 0
    errors_found = 0
    warnings_found = 0

    description_sources = load_description_sources(script_dir.parent)
    errors_found += check_description_catalogs(script_dir.parent, description_sources)

    def run_checks(vendor_name):
        nonlocal errors_found, warnings_found, checked_vendor_count
        vendor_path = profiles_dir / vendor_name

        if args.check_filaments or not (args.check_materials and not args.check_filaments):
            errors_found += check_filament_compatible_printers(vendor_path / "filament")

        if args.check_materials:
            new_errors, new_warnings = check_machine_default_materials(profiles_dir, vendor_name)
            errors_found += new_errors
            warnings_found += new_warnings

        if args.check_obsolete_keys:
            warnings_found += check_obsolete_keys(profiles_dir, vendor_name)

        if args.check_assets:
            new_errors, new_warnings = check_asset_files(profiles_dir, vendor_name)
            errors_found += new_errors
            warnings_found += new_warnings

        new_errors, new_warnings = check_name_consistency(profiles_dir, vendor_name)
        errors_found += new_errors
        warnings_found += new_warnings

        errors_found += check_filament_id(vendor_name, vendor_path / "filament")
        errors_found += check_wipe_tower_type(profiles_dir, vendor_name)

        new_errors, new_warnings = check_process_descriptions(profiles_dir, vendor_name, description_sources)
        errors_found += new_errors
        warnings_found += new_warnings
        checked_vendor_count += 1

    if args.vendor:
        run_checks(args.vendor)
    else:
        for vendor_dir in profiles_dir.iterdir():
            if not vendor_dir.is_dir() or vendor_dir.name == "OrcaFilamentLibrary":
                continue
            run_checks(vendor_dir.name)

    # ✨ Output finale in stile "compilatore"
    print("\n==================== SUMMARY ====================")
    print_info(f"Checked vendors     : {checked_vendor_count}")
    if errors_found > 0:
        print_error(f"Files with errors   : {errors_found}")
    else:
        print_success("Files with errors   : 0")
    if warnings_found > 0:
        print_warning(f"Files with warnings : {warnings_found}")
    else:
        print_success("Files with warnings : 0")
    print("=================================================")

    exit(-1 if errors_found > 0 else 0)


if __name__ == "__main__":
    main()
