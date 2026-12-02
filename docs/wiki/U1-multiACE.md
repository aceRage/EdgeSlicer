# Snapmaker U1 with multiACE

## What it is

[multiACE+](https://github.com/decay71/multiACE) is a community add-on for the Snapmaker U1 that runs on the printer. It drives up to four filament changers (Anycubic ACE Pro, ACE 2 Pro, Creality CFS Nano) and swaps the filament on a toolhead during the print, so the U1 can print with more than its 4 filaments: multiACE counts up to 16 changer slots (four changers of four slots).

EdgeSlicer ships a printer profile for it: **Snapmaker U1 (0.4 nozzle) multiACE**. It is the U1 0.4 profile with 20 tools:

| Tools | What they are |
|---|---|
| T0 - T3 | the four toolheads, as on the stock U1 |
| T4 - T7 | changer (MMU) 1, slots 1 - 4 |
| T8 - T11 | changer 2, slots 1 - 4 |
| T12 - T15 | changer 3, slots 1 - 4 |
| T16 - T19 | changer 4, slots 1 - 4 |

Filament 5 in the slicer is tool T4, filament 6 is T5, and so on. This is the same numbering multiACE's own Orca profile uses (filaments 5 to 20 stand for the changer slots), so a file sliced in EdgeSlicer reads the same on the printer.

EdgeSlicer is not tested or supported by the multiACE author. multiACE is separate software with its own licence; EdgeSlicer only writes G-code for it and contains none of its code.

## Where to find it

- **Add/Remove printers:** the printer model *Snapmaker U1 multiACE* (Snapmaker, its own row next to the Snapmaker U1, 4 toolheads, 0.4 nozzle). Tick it to add the printer *Snapmaker U1 (0.4 nozzle) multiACE* to your printer list. It is a separate model, so the plain U1 profiles stay as they are.
- The U1 0.4 processes and filaments work with it unchanged.

## How to use it

1. **Install multiACE on the printer** by following its own instructions: [github.com/decay71/multiACE](https://github.com/decay71/multiACE). It needs root (SSH) access to the U1 and a supported firmware. EdgeSlicer does not install anything on the printer.
2. **Pick the profile:** in *Add/Remove printers* tick *Snapmaker U1 multiACE*, then select *Snapmaker U1 (0.4 nozzle) multiACE* as the printer.
3. **Add filaments:** add one filament per colour you want. With one changer that is up to 8 filaments (T0 - T7), with two up to 12, with four up to 20 (the profile numbers 20 tools; how many of them multiACE can serve in one print depends on its mode and wiring, see its own guide). Give each filament the colour and material of the spool you plan to use; multiACE matches them to the loaded spools.
   Or let EdgeSlicer read them from the printer: see *Read the loaded spools from multiACE* below.
4. **Paint or assign** the filaments as on any multi-colour printer, then slice. The preview and the prime tower work as usual; tools T4 and up appear as ordinary tool changes.
5. **Send the file:** press *Print* (or *Send*). For this profile EdgeSlicer opens **Send to multiACE**:
   - **Printer address**: the printer's IP address or host name. EdgeSlicer fills in the address you used last time, the U1 the Device tab is connected to, or a U1 from the printer list; pick another one from the list or type it. A cloud address is refused (multiACE is reached on your network only). No password or key is sent.
   - **File name**: always a `.gcode` name.
   - **Send to multiACE** puts the plate's G-code, as sliced, in multiACE's inbox on the printer. When it is accepted EdgeSlicer **switches to the Device tab and opens multiACE's preflight there** (the *multiACE preflight* tab, the page `http://<printer address>/multiace/`), and shows a notice whose link **Open multiACE preflight** brings you back to it. In the preflight multiACE matches the filaments to the loaded spools, plans the swaps and starts the print once you confirm it. Nothing prints before that. See *The multiACE tabs in the Device tab* below.
   - multiACE keeps **one file waiting** at a time: the newest upload replaces any file that is still waiting (the dialog says so in one line). If you close the preflight without printing, send the plate again.
   - **Send all plates** sends the current plate only, for the same reason.
   - **Snapmaker print dialog** opens the normal Snapmaker send instead. It maps filaments to the four toolheads only and skips multiACE's preflight, so use it for plates that use T0 - T3 only, or a U1 without multiACE.
   - Without EdgeSlicer's send you can still **Export G-code** and upload the file in the multiACE web page yourself. Always use the file as EdgeSlicer exported it, not a file multiACE has already processed.

## The multiACE tabs in the Device tab

With *Snapmaker U1 (0.4 nozzle) multiACE* selected, the Device tab has two more tabs in the bar above the printer's page, next to *Printer page* and *Storage*:

### multiACE

What multiACE on the printer reports, read only (EdgeSlicer sends only read requests; nothing on the printer changes):

- **Printer address**: the same address *Send to multiACE* and *Read from multiACE* use (the last one you used comes first). Pick another one or type it and press Enter.
- **Inbox line**: *Waiting for the preflight: <file>* when a sent file waits in multiACE's inbox, *No file is waiting* otherwise. **Open preflight** opens the next tab.
- **Heads**: each head with its nozzle size and what feeds it: *slot N of any unit* (multi mode), *unit N* (head mode), *side feeder* or *fed by hand* with its colour, and the slot it holds now when the printer says so.
- **Units**: one card per changer unit (up to 4): connected or not, humidity (ACE 2 units), and its four slots with colour swatch, material, brand, how the spool is known (*RFID tag*, *set on the printer*, or *from an earlier print (not checked)*, shown with a light frame) and the printer's status word. Each slot also names its tool in the profile (unit 1 slot 1 = T4 ... unit 4 slot 4 = T19).
- Numbers are shown as the printer's own screen shows them (multiACE's display setting, usually starting at 1).
- The tab reads the printer when you open it and every 10 seconds while it is on screen; **Refresh** reads at once. Nothing is read while the tab is not on screen.

### multiACE preflight

multiACE's own preflight page (`http://<printer address>/multiace/`), shown inside EdgeSlicer. There multiACE matches the filaments to the loaded spools, plans the swaps and starts the print once you confirm it. EdgeSlicer never starts a print itself.

- **After a successful Send to multiACE, EdgeSlicer switches to the Device tab and opens the preflight here by itself.** The notice *Open multiACE preflight* brings you back to it.
- Opening the preflight takes the waiting file out of multiACE's inbox (multiACE delivers it once). EdgeSlicer therefore loads the page only after a send, on *Open preflight* and on **Reload**; switching tabs does not reload it.
- **Open in browser** opens the same page in your web browser.
- To stop the preflight opening by itself, close EdgeSlicer and add `"open_preflight_after_send": "0"` to the `"multiace"` section of EdgeSlicer's settings file (EdgeSlicer.conf, the section that also holds the remembered `"host"`). The notice link and the tabs still work.
- The page is multiACE's own and comes from the printer; EdgeSlicer gives it no access to the app.

## Read the loaded spools from multiACE

The **sync button** on the *Filaments* row of the sidebar (the one that syncs the AMS or the U1's own filaments on other printers) reads, for this profile, what is loaded on multiACE: its tooltip says *Read from multiACE*.

1. Press it. The dialog fills in the address you used last time (or a U1 from the Device tab or the printer list) and reads the printer at once; type another address and press **Read** to read again.
2. The table shows every tool, T0 - T19:

   | Column | What it shows |
   |---|---|
   | Tool / Where | T0 - T3 are heads 1 - 4, T4 - T19 are MMU 1 - 4, slots 1 - 4 (numbered as multiACE shows them) |
   | Colour, Filament | the spool's colour, brand and material as multiACE knows them |
   | Status / preset | **RFID tag** or **set on the printer** (reliable), **hand-fed head**, **hint: earlier print** (a label multiACE kept from an earlier print, not read from the spool), **empty**, or *kept as in the project*; then the filament preset the tool will get |

3. Ticked rows are used. Reliable rows start ticked, **hints start unticked**: tick one to use it anyway. Untick a row to leave that filament as it is.
4. **Use these filaments** sets, for every ticked tool, the filament's colour and preset. Nothing changes before you press it, and **nothing changes on the printer**: EdgeSlicer only reads from multiACE (GET requests), and multiACE still decides at print time which spool serves which tool.

| Rule | What happens |
|---|---|
| Heads T0 - T3 | Only a head with a spool of its own shows one: a hand-fed head (multi mode) or a side-feeder head (head mode). Any other head is fed by multiACE from the changers, so its filament stays as in the project. |
| Number of filaments | Becomes the highest ticked tool + 1 (for example 12 when MMU 2 slot 4, T11, is the last loaded slot). A plate with objects never loses filaments: the count only grows. On an empty plate the count is set exactly, so filaments above the highest ticked tool are removed. |
| Rows not ticked, empty or unknown | Keep their filament. Filaments the count adds (for example T0 - T3) get the usual new-filament defaults. |
| Mixed filaments | A project with mixed filaments keeps its number of filaments: tick only tools it already has (or remove the mixed filaments first). |
| Preset | The preset named like the spool (*Anycubic PLA Silk*), else the closest colour among your presets of that brand and material, else *Generic* of the material. With no match the filament keeps its preset. EdgeSlicer creates no presets here. |

| Message | What it means |
|---|---|
| There is no multiACE at ... | Nothing answered as multiACE at that address. |
| multiACE at ... is too old to report its spools | multiACE is there but has no loadout interface yet: update multiACE on the printer. |
| multiACE is in normal mode | multiACE feeds no head in normal mode; switch it to multi or head mode in its web page. |
| multiACE did not send its full state | The loaded spools are read, but without brands and hints. |
| Could not reach multiACE at ... | No answer from that address: check that the printer is on and on the same network. |

### When the send does not go through

| Message | What it means |
|---|---|
| There is no multiACE slicer inbox at ... | The printer answered, but not with multiACE's inbox: multiACE is not installed, or its version is too old to take files from a slicer. Install or update multiACE (see its own guide), or export the G-code and upload it by hand. EdgeSlicer asks the printer first, so the file is not uploaded in this case. |
| multiACE refused the file ... | The name, its extension or the file is not valid (for example an empty file). Slice again and send. |
| multiACE has already processed this file ... | The file came from multiACE, not from EdgeSlicer. Slice the plate and send it again. The printer's own explanation is shown under the message. |
| The file is too large for the multiACE inbox | The size limit is a multiACE setting on the printer (see multiACE's guide). The printer's explanation is shown under the message. |
| Could not reach multiACE at ... | No answer from that address: check that the printer is on, the address is right and the computer is on the same network. |

## Flush lengths for multiACE

The printer option **Send flushing volumes to multiACE** (*Printer settings > Multimaterial*, shown for this profile only) writes multiACE's documented command `ACE_SET_PURGE` around the tool changes, so each swap flushes by EdgeSlicer's *Flushing volumes* instead of multiACE's own length. **It is off by default.**

- Before a tool change that swaps the filament on a head: `ACE_SET_PURGE LENGTH=<mm>`. After the change: `ACE_SET_PURGE RESET=1`, so the length never carries over to a later swap or another print.
- The pair is the head's: tool T prints on the head the profile gives it (T0, T4, T8, T12, T16 on head 1, and so on), and the length is the flushing volume from the tool that head printed last to T.
- The length is the volume (times the *Flushing volume multiplier*) over the cross-section of the incoming filament, in whole millimetres: 100 mm3 of 1.75 mm filament is 42 mm. multiACE takes 1 - 200 mm, so a larger volume is sent as 200 mm (about 481 mm3 of 1.75 mm filament).
- Nothing is written for a head's first tool in the print (EdgeSlicer does not know what multiACE loaded before), for a change to the tool the head already holds, or for a zero flushing volume: multiACE then uses its own length. EdgeSlicer never sends `LENGTH=0`, which multiACE reads as its stock 80 mm.
- multiACE uses these lengths only when its own **purge matrix** setting is on (set in multiACE on the printer). EdgeSlicer never changes that setting.
- **Multi mode only.** The pair follows this profile's wiring, multi mode (slot N of every changer feeds head N). In head mode the tools of one changer all go to one head, so the pairs would be wrong: leave the option off there.
- Why off by default: multiACE's guide says it already purges per colour pair from the slicer's flush matrix (with its own scaling), and its documents do not say what it does with `ACE_SET_PURGE` lines that are already in an uploaded file. Turn the option on when the printer prints the file as EdgeSlicer wrote it, or once you have checked it with the preflight.
- The stock U1 profiles never get these lines.

## Testing without a printer

`tools/multiace_fake` in the EdgeSlicer source is a fake multiACE server for this PC only (Python, development use, not installed with EdgeSlicer). Start it and type the address it prints, for example `127.0.0.1:8765`, in the multiACE address box: an address you type keeps its port. Its README lists the scenarios (modes, units, empty slots, a unit switched off, an old or missing multiACE, slow answers).

## Limits / notes

| Situation | What happens |
|---|---|
| More than 20 filaments | Slicing stops with a message: the profile has 20 tools (T0 - T19). |
| Different nozzle sizes on the heads | Slicing stops with a message. Tools T4 and up can land on any head, so every head needs the same nozzle size (0.4 for this profile). |
| Head temperatures | EdgeSlicer leaves them to the printer: no standby, "last use" or early preheat lines for the tools, because several tools share one head and multiACE picks the head at print time. Each tool change still heats the incoming tool (`M109 ... T<n>` in the U1 tool change G-code). Heads stay at temperature until they are needed again or the print ends. |
| Purging | The prime tower primes every tool change as on the stock U1. The colour purge for a filament swap on a head is done by multiACE on the printer, by its own settings (multiACE's guide says it can purge per colour pair from the slicer's flush matrix). To send the slicer's flushing volumes with every swap, see *Flush lengths for multiACE* below. |
| Head mapping in the slicer | Each filament prints with the head the project puts it on (per-tool assignment, as on the stock U1). It does not decide where the printer loads the spool. |
| Inserting a single swap by hand | Without this profile you can still put `ACE_SWAP_HEAD HEAD=<0-3> ACE=<0-3> SLOT=<0-3>` in *Insert custom G-code* at a layer, as multiACE's own guide describes. |
| TPU and other flexible filaments | Follow multiACE's own notes; flexible filaments need a head without a changer. |
