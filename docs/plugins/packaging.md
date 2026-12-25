# Packaging the Python plugin runtime (EDGE_PYTHON_PLUGINS=ON)

Status 2026-12-05: an ON package can be built and tested on Windows. **Every release build stays
OFF** (`option(EDGE_PYTHON_PLUGINS ... OFF)`, CMakeLists.txt). Nothing here turns it on, and an OFF
build gets the same binaries, the same install tree and the same NSIS script as before: every
change below is either compiled only with the flag or guarded by `if (EDGE_PYTHON_PLUGINS)`. The
one exception is the signature verifier's `-AllowPythonRuntimeFiles` switch, which the workflow
and CPack staging check now always pass; it only matches files under `python\DLLs`, so on an OFF
tree its output is identical (checked 2026-12-05).

## What an ON package ships (Windows)

| Path in the install folder | What | From |
|---|---|---|
| `edge-plugin-host.exe` | the plugin helper (runs every plugin inside an AppContainer) | `install(TARGETS edge-plugin-host)` |
| `python312.dll` | loaded by `EdgeSlicer.dll` at start (load-time import) | `install(FILES python3*.dll)` |
| `python\` | CPython 3.12.13: `python.exe`, `pythonw.exe`, `python312.dll`, `DLLs\*.pyd`, OpenSSL / libffi / sqlite DLLs, the VC runtime, `Lib\` (stdlib), `LICENSE.txt` (about 32 MB) | `install(DIRECTORY <deps>/libpython/ DESTINATION python)` |
| `resources\tools\uv\uv.exe` | uv 0.11.21 (hash-pinned), installs plugin dependencies into the data folder | `install(PROGRAMS ${ORCA_BUNDLED_UV_EXECUTABLE})` |
| `resources\python_plugins\` | `trust_keys.json` (empty until the owner's key exists), `THIRD_PARTY_NOTICES.txt` (CPython, OpenSSL, libffi, bzip2, xz, SQLite, zlib, Expat, pybind11, uv incl. the uv MIT text) | resources |
| `resources\web\dialog\PluginsInspector`, `PluginsConfig` | the plugin pages | resources |

OFF packages leave every one of these out (the resource excludes in CMakeLists.txt and the
flag-guarded install rules). The portable zip is the install tree itself, and the NSIS installer is
built from the same tree, so both carry the same files.

Nothing in the layout assumes the sandbox: Python, uv and the helper are all found relative to the
executable (`find_bundled_python_home`, `bundled_uv_path`, `helper_path`), and `EdgeSlicer.dll`
loads `python312.dll` itself. A later "run plugins without the sandbox" option (separate design)
can use the same package unchanged.

`bundled_uv_path()` now prefers the shipped `uv.exe` over the path configured at build time
(`ORCA_BUNDLED_UV_EXECUTABLE`, e.g. `C:/Dev/tools/uv-0.11.21/uv.exe`): an installed package must
not run a build machine's path that another account on the user's PC could create. The configured
path stays as the last fallback for unit tests. `find_bundled_python_home()` has the same shape
(`<exe>\python` first, configured path and `CMAKE_PREFIX_PATH` later); in a correct package the
first candidate always exists.

## Building an ON package

Release CI (`build_windows_selfhosted.yml`) builds OFF and is not changed to build ON. To make an
ON test package locally:

```
sh /c/Dev/edgebuild/edgebuild submit --tag <tag> --worktree <wt> --deps python \
   --cmake-define EDGE_PYTHON_PLUGINS=ON \
   --cmake-define ORCA_BUNDLED_UV_EXECUTABLE:FILEPATH=C:/Dev/tools/uv-0.11.21/uv.exe \
   --install C:/Dev/EdgeSlicerTest/<name> --builder local
```

`--install` is `cmake --install`, i.e. the portable layout. edgebuild has no package target; for
the installer, run `cpack -G NSIS` in that job's build folder (`<wt>/build_ninja_python_d<hash>`)
after the build: it re-installs into `_CPack_Packages` and runs makensis, it compiles nothing.

## Signing

Covered by the existing pipeline with no file list to maintain: `windows_sign.ps1` signs every
unsigned PE file in the tree (by extension, `.pyd` included), and the verifiers fail any unsigned
one. New for ON packages: three DLLs in `python\DLLs` (libcrypto-3, libssl-3, libffi-8) already
carry the Python Software Foundation's signature, which we keep (never re-sign). The new
`windows_verify_signatures.ps1 -AllowPythonRuntimeFiles` preset accepts that signer for those three
paths only; the workflow and the CPack staging check pass it. **The release publisher script (not in
this repository) must pass it as well before it publishes an ON package.** See
`docs/windows-signing.md`. The app already refuses an unsigned `edge-plugin-host.exe` next to a
signed `EdgeSlicer.exe` (plugins do not run).

## AppContainer access to the install tree

Every plugin helper token carries the custom capability `edgeSlicerPluginRuntime` (#1335). The
install folder, `python\` and `resources\` need one read-only, inheritable ACE for it, unless ALL
APPLICATION PACKAGES can already read them. `{data_dir}\python\packages\<abi>` and the certificates in the
data folder have one for a capability of that data folder instead (`edgeSlicerPluginData.<hash>`); only the
app writes it.

| Install | Who can fix the ACL | What happens |
|---|---|---|
| Installer, Program Files (default) | admin only | ALL APPLICATION PACKAGES already has RX there (inherited from Program Files). Nothing is written, by the installer or the app. |
| Installer, another folder (e.g. `D:\Apps\EdgeSlicer`) | admin only (the elevated installer created it) | **The installer writes the ACE** (`edge-plugin-host.exe --runtime-acl install`, elevated, after the files). Without it the app could not, and plugins would not start. |
| Portable zip, unpacked by the user | the user | The app writes the ACE at the first plugin start (one walk of the tree, logged), as since #1335. |
| Portable on a FAT32 / exFAT drive | nobody (no ACLs) | **Fail-closed:** the helper does not start when the data folder, the helper's folder or the bundled Python is on a volume without file permissions (`volume_keeps_file_permissions`). On FAT an AppContainer could write those files, including `python312.dll`, which EdgeSlicer itself loads. The user sees "Plugin sandbox unavailable ... move EdgeSlicer and its data folder to an NTFS drive". |
| Unpacked by an admin into a folder the user cannot re-permission | admin only | The app cannot write the ACE, falls back to the per-plugin grant, which also fails: plugins do not start (fail-closed). Fix: `edge-plugin-host.exe --runtime-acl install` once, elevated. |

Upgrade and repair: the installer runs `--runtime-acl install` on every install, so an upgrade
(which uninstalls the old copy first) or a repair install puts it back; the running app checks the
same ACE at every helper start anyway. The command acts on the helper's own folder only and takes
no path, so an elevated caller cannot point it elsewhere.

Uninstall (NSIS, after the hub closer, before the files are deleted):
- `--remove-plugin-profiles`: deletes this user's `EdgeSlicer.ph.*` / `EdgeSlicer.t.*` AppContainer
  profiles, with today's names and those of earlier versions (registry mapping + `%LOCALAPPDATA%\Packages\<name>`). Skipped on a silent uninstall,
  which is what an upgrade runs, so the new version keeps them. Other Windows users' profiles stay
  (each user's own hive); they are harmless and recreated on demand.
- `--runtime-acl remove`: drops the explicit ACE, in case the folder outlives the uninstall.
- Left alone on purpose: the data folder (plugins, their storage, `python\packages`, the ACL
  journal). The data folder is never deleted by the uninstaller; the app's own journal sweep keeps
  per-plugin ACEs tidy while it runs.

To check by hand: `icacls "<install folder>"` shows `*S-1-15-3-1024-...:(OI)(CI)(RX)` for the
capability (custom folder) or `ALL APPLICATION PACKAGES:(I)(OI)(CI)(RX)` (Program Files).

## macOS and Linux (plan; not implemented here)

Neither platform's ON package is offered; the flag stays off there as everywhere. What exists:

- **Linux:** Landlock (filesystem, ABI 4 TCP, ABI 6 scopes) + seccomp-bpf, applied in the child
  after CPython starts (`PluginSandboxLinux.cpp`); optional bwrap for native packages, never inside
  Flatpak. Needs kernel 5.13+ (Landlock ABI 1); older kernels report `applied=false` and the app
  refuses the workload unless the user stored the per-plugin "Run anyway" override. AppImage
  (`build_linux_image.sh.in`) already copies the helper and `python/`; Flatpak stages CPython and uv
  (`scripts/flatpak/io.github.acerage.EdgeSlicer.yml`, flag from `EDGE_PYTHON_PLUGINS`).
- **macOS:** App Sandbox through a signed helper with `scripts/edge-plugin-host.entitlements`. Not
  yet verified on a Developer ID-signed, notarised build. Gaps: one static entitlement set for every
  plugin, so `orca_plugins/plugin_data/` is read-write for all plugins (no per-plugin storage
  isolation, unlike Windows and Linux); no `network.client`, so network plugins cannot work; an
  unsigned / ad-hoc helper is not containerised and the app refuses the workload (fail-closed,
  except a stored "Run anyway").

Plan, in order:
1. Mac: verify the signed-helper containment on a Developer ID build (the Mac session): the
   entitlement path fix (f215eff287), `sandbox_check`, plugin dir readable, peer storage, network.
2. Mac: per-plugin isolation. Options: per-plugin `sandbox_init` SBPL profile inside the signed
   helper (deprecated API, but what Chromium does), or a per-plugin security-scoped bookmark
   model. Needs a design decision; until then Mac stays OFF.
3. Mac: a `network.client` helper variant (or a second signed helper) chosen per plugin grant.
4. Linux: confirm Landlock ABI on the supported distros (Ubuntu 22.04 = 5.15 ABI 1-2 with no TCP
   rules, 24.04 = ABI 4); decide whether ABI < 4 (no network rules) counts as "unavailable" for
   plugins that did not ask for network; package checks for AppImage and Flatpak.
5. Only then an ON package for either platform; until then the runtime stays fail-closed (no
   prompt-less fallback), so a mistaken ON build does not run plugins unsandboxed.

No configure-time block was added for non-Windows ON builds: the Mac session and CI build ON for
tests, and the runtime is already fail-closed.

## Isolation re-check on an installed tree

Run 2026-12-05 on a copy of an installed ON tree (`cmake --install` layout, 1.1 GB, python home
32 MB). The `[packaging]` probe plugin opens files with `CreateFileW` from inside the AppContainer:

| Probe | Result |
|---|---|
| Write in its own plugin_data | allowed |
| Read `python\Lib` | allowed |
| Write `python\Lib`, `python\DLLs`, the install folder | denied (5) |
| Read another plugin's storage | denied (5) |
| Read the data-folder root | denied (5) |

The same result held in three ACL states: the installer's ACE already present (no runtime grant
written), ALL APPLICATION PACKAGES RX present (the helper reports nothing to add), and a plain
portable copy (the runtime adds the ACE once, about 1.5 s). The `[PluginSandbox]` suite run from
the installed copy passed 69 of 70; the miss is the handshake timing case, whose hand-built spec
grants the whole tree instead of the shared runtime paths.

Not tested here (needs admin): a real Program Files install by the installer, and the elevated
custom-folder case.
