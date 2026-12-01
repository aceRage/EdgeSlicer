#!/usr/bin/env python3
"""Generate resources/gcode_history/<Vendor>.json.z from the git history of resources/profiles.

Every machine G-code text Edge (and the Orca / Snapmaker Orca history it was forked from) has
shipped, per system printer and G-code key, with inheritance resolved. PR 3: the same for the
filament G-code of system filaments (filament start / end / change extrusion role G-code). The slicer uses it to tell
whether a user printer's stored G-code is an old shipped text (follow the parent silently), an
edited one (offer a three-way merge) or a custom one (Compare only).
Design: tests/design_printer_gcode_sync.md, section 5.1.

Output, one file per vendor folder that exists today: zlib-compressed UTF-8 JSON
    {"format": 1, "vendor": "<Vendor>",
     "texts": ["<normalised text>", ...],
     "printers": {"<printer name>": {"<gcode key>": [text index, ...]}, ...},
     "filaments": {"<filament name>": {"<filament gcode key>": [text index, ...]}, ...}}
"filaments" is left out when empty. A filament key whose only text ever shipped is the one at HEAD
is left out too (about 8000 filaments): the slicer treats a missing history as "the current text
only", which gives the same result. Filament values are lists in the profiles; the first entry is
used (every system filament has one). Filaments of a vendor may inherit from OrcaFilamentLibrary.
Each printer's list is in shipping order (oldest first, distinct texts only); the last entry is
the text of the profile at HEAD. Values are decoded the way the slicer reads them
(unescape_string_cstyle) and normalised (CRLF to LF, trailing spaces and blank lines removed).

Run from the repo root:  python scripts/gen_gcode_history.py [--check] [--vendor NAME]
--check fails when a checked-in file does not end with the text the profile at HEAD has, for any
system printer and key of any vendor (CI / profile-change). It does not compare bytes: the order of
older entries may shift as the history grows.
The output is deterministic: running it twice gives identical files.
"""

import argparse
import json
import os
import subprocess
import sys
import zlib

GCODE_KEYS = (
    "file_start_gcode",
    "machine_start_gcode",
    "machine_end_gcode",
    "printing_by_object_gcode",
    "before_layer_change_gcode",
    "layer_change_gcode",
    "time_lapse_gcode",
    "change_filament_gcode",
    "change_extrusion_role_gcode",
    "machine_pause_gcode",
    "template_custom_gcode",
)
FILAMENT_KEYS = (
    "filament_start_gcode",
    "filament_end_gcode",
    "filament_change_extrusion_role_gcode",
)
LEGACY_KEYS = {"tool_change_gcode": "change_filament_gcode"}
LIBRARY = "OrcaFilamentLibrary"  # filaments of other vendors may inherit from its presets
PROFILES = "resources/profiles"
OUT_DIR = os.path.join("resources", "gcode_history")
FORMAT = 1  # "filaments" is an addition older readers ignore


def unescape_cstyle(s):
    """Mirror of Slic3r::unescape_string_cstyle (Config.cpp). None when it would fail."""
    out = []
    i, n = 0, len(s)
    while i < n:
        c = s[i]
        if c == "\\":
            i += 1
            if i == n:
                return None
            c = s[i]
            out.append("\r" if c == "r" else "\n" if c == "n" else c)
        else:
            out.append(c)
        i += 1
    return "".join(out)


def normalise(s):
    """Mirror of Slic3r::GcodeSync::normalise (PresetGcodeSync.cpp)."""
    s = s.replace("\r\n", "\n")
    lines = [l.rstrip(" \t\r") for l in s.split("\n")]
    while lines and lines[-1] == "":
        lines.pop()
    return "\n".join(lines)


class Git:
    def __init__(self):
        self.p = subprocess.Popen(["git", "cat-file", "--batch"], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        self.cache = {}

    def read(self, sha):
        if sha in self.cache:
            return self.cache[sha]
        self.p.stdin.write((sha + "\n").encode())
        self.p.stdin.flush()
        header = self.p.stdout.readline().decode().split()
        if len(header) < 3:
            raise RuntimeError("git cat-file failed for " + sha)
        size = int(header[2])
        data = self.p.stdout.read(size)
        self.p.stdout.read(1)
        self.cache[sha] = (header[1], data)
        return header[1], data

    def tree(self, sha):
        kind, data = self.read(sha)
        if kind != "tree":
            return {}
        entries = {}
        i = 0
        while i < len(data):
            sp = data.index(b" ", i)
            mode = data[i:sp]
            nul = data.index(b"\0", sp)
            name = data[sp + 1:nul].decode("utf-8", "surrogateescape")
            obj = data[nul + 1:nul + 21].hex()
            entries[name] = (mode, obj)
            i = nul + 21
        return entries

    def close(self):
        self.p.stdin.close()
        self.p.wait()


def subtree(git, tree_sha, path):
    for part in path.split("/"):
        e = git.tree(tree_sha).get(part)
        if e is None or e[0] not in (b"40000", b"040000"):
            return None
        tree_sha = e[1]
    return tree_sha


def json_blobs(git, tree_sha):
    """All *.json blobs under a tree, recursively, sorted by path."""
    out = []
    for name, (mode, sha) in sorted(git.tree(tree_sha).items()):
        if mode in (b"40000", b"040000"):
            out.extend(json_blobs(git, sha))
        elif name.lower().endswith(".json"):
            out.append(sha)
    return out


parsed_cache = {}


def parse_blob(git, sha):
    if sha in parsed_cache:
        return parsed_cache[sha]
    res = None
    try:
        _, data = git.read(sha)
        j = json.loads(data.decode("utf-8-sig"))
        if isinstance(j, dict) and isinstance(j.get("name"), str):
            vals = {}
            for k, v in j.items():
                k = LEGACY_KEYS.get(k, k)
                if k in FILAMENT_KEYS and isinstance(v, list):
                    # One entry per filament; a list of several is not followed (the slicer skips it too).
                    v = v[0] if len(v) == 1 else None
                if (k in GCODE_KEYS or k in FILAMENT_KEYS) and isinstance(v, str):
                    d = unescape_cstyle(v)
                    if d is not None:
                        vals[k] = normalise(d)
            inh = j.get("inherits") if isinstance(j.get("inherits"), str) else ""
            inst = str(j.get("instantiation", "true")).lower() != "false"
            res = (j["name"], inh, inst, vals)
    except Exception:
        res = None
    parsed_cache[sha] = res
    return res


resolved_cache = {}
names_cache = {}


def presets_by_name(git, tree_sha):
    """{name: parsed blob} for the presets of one folder (first file wins, as the slicer loads them)."""
    if tree_sha in names_cache:
        return names_cache[tree_sha]
    by_name = {}
    for b in json_blobs(git, tree_sha):
        p = parse_blob(git, b)
        if p is not None and p[0] not in by_name:
            by_name[p[0]] = p
    names_cache[tree_sha] = by_name
    return by_name


def resolve_tree(git, tree_sha, fallback_sha=None):
    """{preset name: {key: text}} for the instantiated presets of one machine or filament folder.
    fallback_sha: a folder whose presets a parent may be found in (OrcaFilamentLibrary's filaments)."""
    cache_key = (tree_sha, fallback_sha)
    if cache_key in resolved_cache:
        return resolved_cache[cache_key]
    by_name = presets_by_name(git, tree_sha)
    fallback = presets_by_name(git, fallback_sha) if fallback_sha else {}
    result = {}
    for name, (_, inh, inst, vals) in by_name.items():
        if not inst:
            continue
        merged = {}
        chain = [name]
        cur = by_name[name]
        while True:
            for k, v in cur[3].items():
                merged.setdefault(k, v)
            nxt = cur[1]
            if not nxt or nxt in chain:
                break
            if nxt in by_name:
                cur = by_name[nxt]
            elif nxt in fallback:
                cur = fallback[nxt]
            else:
                break
            chain.append(nxt)
        if merged:
            result[name] = merged
    resolved_cache[cache_key] = result
    return result


def resolve_machine_tree(git, machine_sha):
    """{printer name: {key: text}} for the instantiated printers of one machine folder."""
    return resolve_tree(git, machine_sha)


def add_texts(store, resolved):
    """Append each preset's texts to its lists in store (name -> key -> [texts in order])."""
    for name, vals in resolved.items():
        ph = store.setdefault(name, {})
        for k, t in vals.items():
            lst = ph.setdefault(k, [])
            if not lst or lst[-1] != t:
                if t in lst:
                    lst.remove(t)  # a text that came back: keep one entry, at its latest place
                lst.append(t)


def build(vendors_filter=None):
    log = subprocess.check_output(
        ["git", "log", "--format=%H %T", "--full-history", "--topo-order", "--reverse", "HEAD", "--",
         ":(glob)" + PROFILES + "/*/machine/**", ":(glob)" + PROFILES + "/*/filament/**"]).decode().split("\n")
    roots = [l.split()[1] for l in log if l.strip()]
    head_tree = subprocess.check_output(["git", "rev-parse", "HEAD^{tree}"]).decode().strip()
    roots.append(head_tree)  # the newest entry is always the profile at HEAD

    git = Git()
    head_profiles = subtree(git, head_tree, PROFILES)
    vendors = sorted(n for n, (m, _) in git.tree(head_profiles).items()
                     if m in (b"40000", b"040000") and (subtree(git, head_profiles, n + "/machine") or
                                                        subtree(git, head_profiles, n + "/filament")))
    if vendors_filter:
        vendors = [v for v in vendors if v in vendors_filter]

    def folders(prof):
        """vendor -> (machine tree, filament tree, library filament tree) of one profiles tree."""
        ptree = git.tree(prof)
        lib = ptree.get(LIBRARY)
        lib_fil = subtree(git, lib[1], "filament") if lib else None
        out = {}
        for v in vendors:
            e = ptree.get(v)
            if e is None:
                continue
            out[v] = (subtree(git, e[1], "machine"), subtree(git, e[1], "filament"), None if v == LIBRARY else lib_fil)
        return out

    # vendor -> preset -> key -> [texts in order]
    hist = {v: {} for v in vendors}
    fhist = {v: {} for v in vendors}
    last_machine = {}
    last_filament = {}
    for root in roots:
        prof = subtree(git, root, PROFILES)
        if prof is None:
            continue
        for v, (m, f, lib) in folders(prof).items():
            if m is not None and last_machine.get(v) != m:
                last_machine[v] = m
                add_texts(hist[v], resolve_machine_tree(git, m))
            if f is not None and last_filament.get(v) != (f, lib):
                last_filament[v] = (f, lib)
                add_texts(fhist[v], resolve_tree(git, f, lib))
    # Make sure the last entry is the HEAD text (topo order of a merge-heavy history may end elsewhere).
    head_filament = {}
    for v, (m, f, lib) in folders(head_profiles).items():
        stores = []
        if m is not None:
            stores.append((hist[v], resolve_machine_tree(git, m)))
        if f is not None:
            head_filament[v] = resolve_tree(git, f, lib)
            stores.append((fhist[v], head_filament[v]))
        for store, head_vals in stores:
            for name, vals in head_vals.items():
                ph = store.setdefault(name, {})
                for k, t in vals.items():
                    lst = ph.setdefault(k, [])
                    if t in lst:
                        lst.remove(t)
                    lst.append(t)
    git.close()

    out = {}
    for v in vendors:
        texts, index = [], {}

        def ids_of(lst):
            ids = []
            for t in lst:
                if t not in index:
                    index[t] = len(texts)
                    texts.append(t)
                ids.append(index[t])
            return ids

        printers = {}
        for printer in sorted(hist[v]):
            keys = {k: ids_of(hist[v][printer][k]) for k in GCODE_KEYS if hist[v][printer].get(k)}
            if keys:
                printers[printer] = keys
        filaments = {}
        live = head_filament.get(v, {})
        for name in sorted(fhist[v]):
            if name not in live:
                continue  # no longer shipped: a copy of it has no system parent to follow
            # Only the current text ever: the slicer needs no history for it.
            keys = {k: ids_of(fhist[v][name][k]) for k in FILAMENT_KEYS if len(fhist[v][name].get(k, [])) > 1}
            if keys:
                filaments[name] = keys
        if not printers and not filaments:
            continue
        doc = {"format": FORMAT, "vendor": v, "texts": texts, "printers": printers}
        if filaments:
            doc["filaments"] = filaments
        raw = json.dumps(doc, ensure_ascii=False, separators=(",", ":"), sort_keys=True).encode("utf-8")
        out[v] = (raw, zlib.compress(raw, 9))
    return out


def current_texts_match(old, new):
    """Every printer, filament and key of the fresh history ends with the same text in the checked-in one."""
    for section in ("printers", "filaments"):
        for name, keys in new.get(section, {}).items():
            for k, ids in keys.items():
                old_ids = old.get(section, {}).get(name, {}).get(k)
                if not old_ids or old["texts"][old_ids[-1]] != new["texts"][ids[-1]]:
                    return False
    return True


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--check", action="store_true", help="fail when the checked-in files differ")
    ap.add_argument("--vendor", action="append", help="only this vendor folder (repeatable)")
    args = ap.parse_args()
    if not os.path.isdir(PROFILES):
        sys.exit("run from the repository root")
    out = build(set(args.vendor) if args.vendor else None)
    total_raw = total_z = 0
    stale = []
    for v, (raw, z) in sorted(out.items()):
        total_raw += len(raw)
        total_z += len(z)
        path = os.path.join(OUT_DIR, v + ".json.z")
        if args.check:
            try:
                with open(path, "rb") as f:
                    old = json.loads(zlib.decompress(f.read()).decode("utf-8"))
            except (OSError, ValueError, zlib.error):
                old = None
            new = json.loads(raw.decode("utf-8"))
            if old is None or not current_texts_match(old, new):
                stale.append(v)
        else:
            os.makedirs(OUT_DIR, exist_ok=True)
            with open(path, "wb") as f:
                f.write(z)
    if not args.check and not args.vendor:
        # Vendors that lost their machine folder.
        for name in os.listdir(OUT_DIR):
            if name.endswith(".json.z") and name[:-7] not in out:
                os.remove(os.path.join(OUT_DIR, name))
    print("%d vendors, %d KB raw, %d KB zlib" % (len(out), total_raw // 1024, total_z // 1024))
    if stale:
        print("out of date: " + ", ".join(stale))
        print("run: python scripts/gen_gcode_history.py")
        sys.exit(1)


if __name__ == "__main__":
    main()
