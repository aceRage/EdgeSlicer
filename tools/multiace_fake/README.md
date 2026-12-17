# Fake multiACE server

A stand-in for multiACE+ on a Snapmaker U1, so the multiACE features of EdgeSlicer can be tried without the printer
or the ACE units: **Send to multiACE**, **Read from multiACE**, the Device tab's **multiACE** and **multiACE preflight**
tabs, and the error messages.

- Development tool only. It is not part of any EdgeSlicer installer.
- It listens on this PC only (a `127.x.x.x` or `::1` address) and never contacts a printer.
- Python 3.8 or newer, standard library only. `multiace_fake.py --help` lists every option.
- The answers follow multiACE's published interface documents (`LOADOUT_API.md`, `SEND_TO_MULTIACE.md` and
  `ENGINE_API.md` in [github.com/decay71/multiACE](https://github.com/decay71/multiACE)). multiACE is separate
  software with its own licence (GPL-3.0); this tool contains none of its code, and its sample spools and texts are
  made up.
- It is built from the same documents as EdgeSlicer's own multiACE code. When something works against the fake, that
  shows EdgeSlicer follows the documents. It does not show it works with a real printer: check on the hardware too.

## Start it

```
python tools/multiace_fake/multiace_fake.py
```

It prints the address to give EdgeSlicer, `127.0.0.1:8765` by default, and logs every request. Ctrl+C stops it.

To use the bare address with no port, give it a loopback address of its own on port 80 (as the printer emulator in
`tools/printer_emulator` does):

```
python tools/multiace_fake/multiace_fake.py --host 127.0.0.41 --port 80
```

The printer address is then `127.0.0.41`.

## Point EdgeSlicer at it

1. Select the printer **Snapmaker U1 (0.4 nozzle) multiACE**.
2. Type the address the fake printed (`127.0.0.1:8765`) in any of the multiACE address boxes: **Send to multiACE**,
   **Read from multiACE** (the sync button on the Filaments row) or the Device tab's **multiACE** tab (press Enter).
   EdgeSlicer remembers the address with its port, and the three places share it.
   A U1 from the printer list or a print host is offered without a port, as multiACE is served on the printer's own
   web port: only an address you typed keeps its port.

## What it serves

| Request | Answer |
|---|---|
| `GET /multiace/api/version` | `{"version": "1.97b-fake"}` |
| `GET /multiace/api/preflight/livedata` | the spools whose identity is known (RFID or set by hand) and the head wiring (`head_ctx`) |
| `GET /multiace/api/state` | every unit and slot: state, how the spool is known (`rfid`, `override`, `derived`), material, colour, brand; humidity on the even units; the toolheads |
| `GET /multiace/api/preflight/inbox` | `{pending, name, size, ts}` |
| `POST /multiace/api/preflight/inbox` | multipart field `file`. 200 accepted (one slot, the newest wins); 400 for a name not ending in `.gcode`/`.gco`/`.g`, an empty file or no `file` field; 409 for a file whose header carries `; multiACE processed:` or `; multiACE auto-load:`; 413 over the size limit |
| `DELETE /multiace/api/preflight/inbox` | empties the inbox |
| `GET /multiace/` | the "preflight" page: shows the waiting file and picks it up (the inbox is empty afterwards, as on the printer), with its tools, colours and the `ACE_SET_PURGE` lines it carries. *Start print (fake)* prints nothing |

`POST /_fake/quit` stops the server (for tests; not a multiACE endpoint).

## Scenarios

| Option | What the fake printer does |
|---|---|
| `--mode multi` / `head` / `normal` | multiACE's mode. `head`: one unit per head while units last, the other heads on the side feeder. `normal`: Read from multiACE says it feeds no head |
| `--units 1..4` | number of changer units (default 2) |
| `--slots mixed` | default: per unit a tagged spool, one set by hand, a hint from an earlier print, an empty slot |
| `--slots rfid` / `hint` / `empty` | every slot tagged, every slot a hint, every slot empty |
| `--unit-off N` | unit N (1-4) is switched off (repeatable) |
| `--manual-head N` | multi mode: head N (1-4) is fed by hand |
| `--feeder-head N` | head mode: head N (1-4) uses the side feeder |
| `--drying N` | unit N is drying |
| `--no-state` | `/api/state` answers 404: Read from multiACE works without brands and hints |
| `--old` | a multiACE too old for slicers: only `/api/version` answers, inbox and loadout 404 |
| `--not-installed` | no multiACE: every `/multiace` path answers 404 |
| `--printing` | the printer is printing: the page shows the waiting file and does not pick it up |
| `--delay S` | every answer S seconds late |
| `--no-reply` | takes the connection and never answers (time-outs) |
| `--max-mb N` | inbox size limit in MB (default 256, as multiACE's) |
| `--save-dir DIR` | keeps a copy of every file the page picks up, to read the G-code EdgeSlicer sent |
| `--port 0 --port-file F` | a free port, written to F (for tests) |
| `--exit-after S` | stops by itself after S seconds |

## Checks

- `python tools/multiace_fake/multiace_fake.py --self-test` starts it on a free port and checks every endpoint and
  scenario over HTTP.
- `slic3rutils_tests "multiACE fake server*"` (tagged `[slow]`) sends and reads with EdgeSlicer's own HTTP code against
  it. Without Python on the PATH the case warns and passes.

## Flush lengths

With the printer option *Send flushing volumes to multiACE* on (Printer settings, Multimaterial), the G-code carries
`ACE_SET_PURGE LENGTH=<mm>` before each tool change that swaps a head's filament and `ACE_SET_PURGE RESET=1` after it.
The page lists them for the file it picked up (`--save-dir` keeps the file).
