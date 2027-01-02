#!/usr/bin/env bash
# End-to-end checks that --load-filaments writes each filament's name and id, slices one and
# several filaments, and (when the binary is ASan-built) does not leak the ConfigOptionString
# values CLI::run used to heap-allocate. Manual, not wired into ctest: it needs an installed
# EdgeSlicer binary, like tests/cli/test_cli_malformed_input.sh.
#
# usage: test_cli_load_filaments.sh <EdgeSlicer binary> [python3] [resources dir]
# The optional resources dir is the tree that holds profiles/ (next to a packaged binary).
# When it is present the script also runs a multi-material Snapmaker U1 slice.
set -u

BIN="${1:-}"
PY="${2:-python3}"
HERE="$(cd "$(dirname "$0")" && pwd)"
RESOURCES="${3:-}"
if [ -z "$RESOURCES" ]; then
    if [ -d "$(dirname "$BIN")/resources/profiles" ]; then
        RESOURCES="$(dirname "$BIN")/resources"
    elif [ -d "$HERE/../../resources/profiles" ]; then
        RESOURCES="$HERE/../../resources"
    fi
fi
# 77 is the test's SKIP_RETURN_CODE.
[ -x "$BIN" ] || { echo "SKIP: EdgeSlicer binary not found: $BIN"; exit 77; }

CLI_SUCCESS=0

WORK="$(mktemp -d "${TMPDIR:-/tmp}/edge-cli-load-filaments.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT
mkdir -p "$WORK/datadir"
w() { if command -v cygpath >/dev/null 2>&1; then cygpath -w "$1"; else echo "$1"; fi; }

fails=0
fail() { echo "FAIL: $*"; fails=$((fails + 1)); }

# Standalone presets: without "inherits" the CLI loads them as-is, with no preset bundle.
# compatible_*_condition hits the empty-default resize that used to leak.
write_filament() {
    local path="$1" name="$2" id="$3"
    cat > "$path" <<EOF
{
    "type": "filament",
    "from": "User",
    "name": "$name",
    "filament_id": "$id",
    "compatible_printers_condition": "",
    "compatible_prints_condition": ""
}
EOF
}

cat > "$WORK/machine.json" <<'EOF'
{
    "type": "machine",
    "from": "User",
    "name": "CLI load filaments test printer",
    "printable_area": ["0x0", "200x0", "200x200", "0x200"],
    "printable_height": "100",
    "layer_change_gcode": "G92 E0"
}
EOF
cat > "$WORK/process.json" <<'EOF'
{
    "type": "process",
    "from": "User",
    "name": "CLI load filaments test process"
}
EOF
write_filament "$WORK/fila_a.json" "CLI leak filament A" "EDGE_FILA_A"
write_filament "$WORK/fila_b.json" "CLI leak filament B" "EDGE_FILA_B"
write_filament "$WORK/fila_c.json" "CLI leak filament C" "EDGE_FILA_C"

"$PY" - "$(w "$WORK/cube.stl")" <<'EOF'
import sys

v = [(x, y, z) for z in (0, 10) for y in (0, 10) for x in (0, 10)]
with open(sys.argv[1], "w") as f:
    f.write("solid cube\n")
    for a, b, c, d in ((0, 2, 3, 1), (4, 5, 7, 6), (0, 1, 5, 4), (2, 6, 7, 3), (0, 4, 6, 2), (1, 3, 7, 5)):
        for tri in ((a, b, c), (a, c, d)):
            f.write("facet normal 0 0 0\nouter loop\n")
            for i in tri:
                f.write("vertex %g %g %g\n" % v[i])
            f.write("endloop\nendfacet\n")
    f.write("endsolid cube\n")
EOF

asan_binary=0
if command -v ldd >/dev/null 2>&1 && ldd "$BIN" 2>/dev/null | grep -q 'libasan\|libclang_rt.asan'; then
    asan_binary=1
elif command -v llvm-nm >/dev/null 2>&1 && llvm-nm "$BIN" 2>/dev/null | grep -q '__asan_'; then
    asan_binary=1
elif command -v nm >/dev/null 2>&1 && nm "$BIN" 2>/dev/null | grep -q '__asan_'; then
    asan_binary=1
fi

# run <tag> [option...]: run into $WORK/<tag>, keeping the log and the shell status there.
run() {
    local out="$WORK/$1"; shift
    mkdir -p "$out"
    local -a cmd=("$BIN" --datadir "$(w "$WORK/datadir")" --outputdir "$(w "$out")" --no-thumbnails --allow-newer-file "$@")
    if [ "$asan_binary" -eq 1 ]; then
        export ASAN_OPTIONS="${ASAN_OPTIONS:+$ASAN_OPTIONS:}detect_leaks=1:halt_on_error=0"
        export LSAN_OPTIONS="${LSAN_OPTIONS:+$LSAN_OPTIONS:}print_stats=0"
    fi
    if command -v timeout >/dev/null 2>&1; then
        timeout 300 "${cmd[@]}" > "$out/log" 2>&1
    else
        "${cmd[@]}" > "$out/log" 2>&1
    fi
    echo $? > "$out/status"
}

expect_status() {
    local got; got="$(cat "$WORK/$1/status")"
    [ "$got" -eq $(( $2 & 255 )) ] || fail "$1: shell status $got, want $(( $2 & 255 )) (code $2)"
}

expect_gcode() {
    compgen -G "$WORK/$1/*.gcode" > /dev/null || fail "$1: no G-code was exported"
}

# Fail when LeakSanitizer reports a leak whose stack is the CLI filament-option allocations.
expect_no_filament_option_leak() {
    local tag="$1"
    if [ "$asan_binary" -ne 1 ]; then
        echo "SKIP LSan for $tag: binary is not ASan-built"
        return
    fi
    if grep -E -q 'LeakSanitizer|detected memory leaks' "$WORK/$tag/log"; then
        if grep -E -q 'filament_name_setting|filament_id_setting|empty_string_option|ConfigOptionString' "$WORK/$tag/log" \
            && grep -E -q 'Snapmaker_Orca.cpp|CLI::run' "$WORK/$tag/log"; then
            fail "$tag: LeakSanitizer reported a CLI filament-option leak"
            grep -E 'Direct leak|filament_name_setting|filament_id_setting|empty_string_option|Snapmaker_Orca.cpp|CLI::run' "$WORK/$tag/log" | head -n 40
        else
            echo "NOTE: $tag: LeakSanitizer reported leaks outside the CLI filament-option allocations"
        fi
    fi
}

# expect_export <tag> <3mf> <names json> <ids json>
expect_export() {
    "$PY" - "$(w "$WORK/$1/$2")" "$3" "$4" <<'EOF' || fail "$1: exported names or ids"
import json, sys, zipfile

path, want_names, want_ids = sys.argv[1], json.loads(sys.argv[2]), json.loads(sys.argv[3])
try:
    with zipfile.ZipFile(path) as zf:
        cfg = json.loads(zf.read("Metadata/project_settings.config"))
except (OSError, KeyError, ValueError) as e:
    sys.exit("cannot read %s: %s" % (path, e))

def as_list(value):
    if value is None:
        return []
    if isinstance(value, list):
        return [str(v) for v in value]
    return [str(value)]

got_names = as_list(cfg.get("filament_settings_id"))
got_ids = as_list(cfg.get("filament_ids"))
# A project may pad unused slots; the loaded filaments occupy the leading entries.
if got_names[:len(want_names)] != want_names:
    sys.exit("filament_settings_id %r, want prefix %r" % (got_names, want_names))
if got_ids[:len(want_ids)] != want_ids:
    sys.exit("filament_ids %r, want prefix %r" % (got_ids, want_ids))
EOF
}

echo "== --load-filaments with one filament exports that name and id"
run one --load-settings "$(w "$WORK/machine.json");$(w "$WORK/process.json")" \
    --load-filaments "$(w "$WORK/fila_a.json")" --slice 0 --export-3mf one.3mf "$(w "$WORK/cube.stl")"
expect_status one $CLI_SUCCESS
expect_gcode one
[ -f "$WORK/one/one.3mf" ] || fail "one: project export missing"
expect_export one one.3mf '["CLI leak filament A"]' '["EDGE_FILA_A"]'
expect_no_filament_option_leak one

echo "== --load-filaments with several filaments exports each name and id"
run several --load-settings "$(w "$WORK/machine.json");$(w "$WORK/process.json")" \
    --load-filaments "$(w "$WORK/fila_a.json");$(w "$WORK/fila_b.json");$(w "$WORK/fila_c.json")" \
    --load-filament-ids "1,2" --arrange 1 --slice 0 --export-3mf several.3mf \
    "$(w "$WORK/cube.stl")" "$(w "$WORK/cube.stl")"
expect_status several $CLI_SUCCESS
expect_gcode several
[ -f "$WORK/several/several.3mf" ] || fail "several: project export missing"
expect_export several several.3mf \
    '["CLI leak filament A", "CLI leak filament B", "CLI leak filament C"]' \
    '["EDGE_FILA_A", "EDGE_FILA_B", "EDGE_FILA_C"]'
expect_no_filament_option_leak several

if [ -n "$RESOURCES" ] && [ -d "$RESOURCES/profiles" ]; then
    echo "== multi-material Snapmaker U1 CLI slice"
    # Named presets flatten into the same --load-filaments path.
    run u1_mm --printer-preset "Snapmaker U1 (0.4 nozzle)" \
        --process-preset "0.20mm Standard @Snapmaker U1 (0.4 nozzle)" \
        --filament-presets "Snapmaker PLA Matte @U1;Snapmaker PLA @U1" \
        --load-filament-ids "1,2" --arrange 1 --slice 0 \
        "$(w "$WORK/cube.stl")" "$(w "$WORK/cube.stl")"
    expect_status u1_mm $CLI_SUCCESS
    expect_gcode u1_mm
    expect_no_filament_option_leak u1_mm
else
    echo "SKIP: U1 multi-material slice (resources/profiles not found)"
fi

if [ "$fails" -ne 0 ]; then
    for log in "$WORK"/*/log; do
        echo "--- $log"
        tail -n 40 "$log"
    done
    exit 1
fi
echo "PASS"
