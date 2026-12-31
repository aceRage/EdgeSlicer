#!/usr/bin/env bash
# UltraNet - EdgeSlicer's private, clean-room Bambu network plug-in - for the Flatpak. Used by the
# "Flatpak" job in .github/workflows/build_all.yml, before and after flatpak-builder.
#
#   scripts/flatpak/ultranet.sh build  <ultranet_checkout> <out_dir>
#       Build the plug-in with the manifest's own SDK (not with the compiler of the machine or
#       container this runs on) and put the two libraries and the marker in <out_dir>.
#   scripts/flatpak/ultranet.sh check  <dir>
#       Load both libraries inside the manifest's Platform runtime, the one users have, with every
#       symbol resolved at once. Fails when the runtime lacks a library or a symbol they need.
#   scripts/flatpak/ultranet.sh verify <bundle.flatpak> <staged_dir>
#       Take the plug-in out of the finished bundle, compare it byte for byte with <staged_dir>
#       (what "build" produced), then "check" that copy.
#
# The plug-in's source is private and this repository, its CI logs and its Actions cache are
# public. flatpak-builder's state folder goes into that cache, so the source must never be a
# flatpak-builder source nor lie in the workspace while flatpak-builder runs: "build" refuses a
# checkout inside this repository, works in a temporary folder and deletes it on exit, and nothing
# but the compiled files and the marker is copied out. It compiles in a sandbox with no network,
# and prints neither compiler output nor the names of source files.
#
# Needs flatpak, the SDK and Platform named in the manifest, and for "verify" ostree.
set -euo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)
MANIFEST="$HERE/io.github.acerage.EdgeSlicer.yml"
FILES=(libbambu_networking.so libBambuSource.so ultranet.txt)

say() { printf '[flatpak-ultranet] %s\n' "$*"; }
die() { say "$*"; [ -z "${GITHUB_ACTIONS:-}" ] || printf '::error::%s\n' "$*"; exit 1; }

manifest_value() { sed -n "s/^$1:[[:space:]]*//p" "$MANIFEST" | tr -d "\"'\r" | sed 's/[[:space:]]*$//' | head -1; }
APP_ID=$(manifest_value app-id)
RUNTIME=$(manifest_value runtime)
RUNTIME_VERSION=$(manifest_value runtime-version)
SDK=$(manifest_value sdk)
[ -n "$APP_ID" ] && [ -n "$RUNTIME" ] && [ -n "$RUNTIME_VERSION" ] && [ -n "$SDK" ] || die "could not read the runtime from $MANIFEST"

TMP=$(mktemp -d "${RUNNER_TEMP:-${TMPDIR:-/tmp}}/flatpak-ultranet.XXXXXX")
trap 'rm -rf "$TMP"' EXIT

new_sandbox() { flatpak build-init "$1" "$APP_ID.NetworkPlugin" "$SDK" "$RUNTIME" "$RUNTIME_VERSION"; }

cmd_build() {
    local src out box="$TMP/box" work="$TMP/work" log="$TMP/private.log" rc=0 f
    src=$(cd "${1:?usage: ultranet.sh build <ultranet_checkout> <out_dir>}" && pwd)
    out=${2:?usage: ultranet.sh build <ultranet_checkout> <out_dir>}
    case "$src/" in "$REPO"/*) die "the plug-in's checkout must not be inside this repository" ;; esac
    mkdir -p "$out" "$work/openssl" "$work/out" "$work/tmp"
    out=$(cd "$out" && pwd)
    new_sandbox "$box"

    # The static OpenSSL the other packages' plug-in links, from the same pinned recipe
    # (deps/OpenSSL). The Flatpak's own deps take the runtime's shared OpenSSL, so there is no
    # deps prefix to borrow it from. Public source: this is the only step with a network, and the
    # plug-in's source is not visible to it.
    say "building the pinned static OpenSSL with $SDK//$RUNTIME_VERSION"
    if ! flatpak build --share=network \
            --bind-mount=/run/edgeslicer="$REPO" \
            --bind-mount=/run/openssl="$work/openssl" \
            --env=CMAKE_POLICY_VERSION_MINIMUM=3.5 \
            "$box" bash -c 'set -e
                cmake -S /run/edgeslicer/deps -B /run/openssl/build -G Ninja \
                      -DDESTDIR=/run/openssl/destdir -DDEP_DOWNLOAD_DIR=/run/openssl/dl
                cmake --build /run/openssl/build --target dep_OpenSSL' > "$TMP/openssl.log" 2>&1; then
        tail -n 60 "$TMP/openssl.log"
        die "the static OpenSSL for the network plug-in did not build"
    fi

    say "building the network plug-in with $SDK//$RUNTIME_VERSION ($(uname -m))"
    flatpak build \
        --bind-mount=/run/edgeslicer="$REPO" \
        --bind-mount=/run/openssl="$work/openssl" \
        --bind-mount=/run/ultranet/src="$src" \
        --bind-mount=/run/ultranet/out="$work/out" \
        --bind-mount=/run/ultranet/tmp="$work/tmp" \
        --env=TMPDIR=/run/ultranet/tmp \
        --env=ULTRANET_DEPS_PREFIX=/run/openssl/destdir/usr/local \
        --env=EDGESLICER_VERSION="${EDGESLICER_VERSION:-}" \
        --env=CMAKE_POLICY_VERSION_MINIMUM=3.5 \
        --env=GIT_CONFIG_COUNT=1 --env=GIT_CONFIG_KEY_0=safe.directory --env='GIT_CONFIG_VALUE_0=*' \
        "$box" bash /run/edgeslicer/scripts/build_ultranet_posix.sh /run/ultranet/src /run/ultranet/out \
        > "$log" 2>&1 || rc=$?
    # On a failure the script names the source files the errors are in; those lines stay here, and
    # so does anything it did not write itself.
    grep -E '^(\[ultranet\]|error:|bwrap:|bash:) ' "$log" | grep -vE '\.(c|cc|cpp|cxx|h|hh|hpp|hxx|inc|cmake)\b|CMakeLists' || true
    [ "$rc" = 0 ] || die "the network plug-in did not build (compiler output is private and not shown)"

    for f in "${FILES[@]}"; do
        [ -s "$work/out/$f" ] || die "the network plug-in's build produced no $f"
    done
    for f in "${FILES[@]}"; do install -m 644 "$work/out/$f" "$out/$f"; done
}

cmd_check() {
    local dir box="$TMP/platform" f
    dir=$(cd "${1:?usage: ultranet.sh check <dir>}" && pwd)
    new_sandbox "$box"
    mkdir -p "$box/files/bin/ultranet"
    for f in "${FILES[@]}"; do cp "$dir/$f" "$box/files/bin/ultranet/"; done
    # --runtime: the Platform, not the SDK, which has libraries users do not have.
    flatpak build --runtime "$box" python3 -c '
import ctypes, os, sys
ok = True
for name, symbols in (
        ("libbambu_networking.so", ("bambu_network_check_debug_consistent", "bambu_network_get_version", "bambu_network_create_agent")),
        ("libBambuSource.so", ("Bambu_Create", "Bambu_Open"))):
    try:
        lib = ctypes.CDLL("/app/bin/ultranet/" + name, mode=os.RTLD_NOW | os.RTLD_LOCAL)
        for s in symbols:
            getattr(lib, s)
        print("[flatpak-ultranet] loads in the runtime:", name)
    except (OSError, AttributeError) as e:
        print("[flatpak-ultranet] does NOT load in the runtime:", name, "-", e)
        ok = False
sys.exit(0 if ok else 1)' || die "the network plug-in does not load in $RUNTIME//$RUNTIME_VERSION"
}

cmd_verify() {
    local bundle=${1:?usage: ultranet.sh verify <bundle.flatpak> <staged_dir>}
    local staged=${2:?usage: ultranet.sh verify <bundle.flatpak> <staged_dir>}
    local ref f
    [ -f "$bundle" ] || die "no bundle at $bundle"
    ostree --repo="$TMP/repo" init --mode=bare-user-only
    flatpak build-import-bundle --no-update-summary "$TMP/repo" "$bundle" > /dev/null
    ref=$(ostree --repo="$TMP/repo" refs | grep "^app/$APP_ID/" | head -1) || die "no $APP_ID in $bundle"
    # The app looks for its plug-in in "ultranet" beside the executable (PluginGuard.cpp).
    ostree --repo="$TMP/repo" ls "$ref" /files/bin/EdgeSlicer > /dev/null || die "no bin/EdgeSlicer in the Flatpak"
    ostree --repo="$TMP/repo" checkout -U --subpath=/files/bin/ultranet "$ref" "$TMP/shipped" \
        || die "the network plug-in was built but the Flatpak has no bin/ultranet"
    for f in "${FILES[@]}"; do
        [ -f "$TMP/shipped/$f" ] || die "the network plug-in was built but $f is missing from the Flatpak"
        cmp -s "$staged/$f" "$TMP/shipped/$f" || die "the Flatpak's $f is not the one this job built"
        say "in the bundle: $f $(stat -c %s "$TMP/shipped/$f") bytes sha256=$(sha256sum "$TMP/shipped/$f" | cut -d' ' -f1)"
    done
    cmd_check "$TMP/shipped"
    say "bundled ($ref): $(sed -n 2p "$TMP/shipped/ultranet.txt")"
}

case "${1:-}" in
    build|check|verify) c=$1; shift; "cmd_$c" "$@" ;;
    *) die "usage: ultranet.sh build|check|verify ..." ;;
esac
