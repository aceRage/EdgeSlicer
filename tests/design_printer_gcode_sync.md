# Design: copied printers keep receiving official G-code updates

Date: 2026-11-30. Design only; nothing built. Code read on main f795f8c8d7.
Owner request: a copied printer ("Snapmaker U1 (0.4 nozzle) - Copy") must keep receiving the
G-code updates Edge ships for its source printer. This is a general gap, not a U1 one-off;
PR #1273 (the `bed_leveling_extruder` placeholder in the U1 start G-code) is the example.

## 1. Summary

- **Unedited G-code already follows the parent.** A copy that inherits from a system printer is
  saved as a diff, so a G-code field the user never touched is not in the file and is read from the
  parent on every start.
- **The real gap is the edited field.** One changed character makes the whole field a permanent
  override. Nothing records which parent text the edit started from, and nothing tells the user
  when the parent moves on.
- **Recommendation:** ship a history of every G-code text Edge has shipped (generated from git),
  and use it to (a) follow the parent silently when a stored field equals a past shipped text, and
  (b) offer a three-way merge for edited fields in a review dialog. Nothing edited changes without
  a click. Marked blocks (C) and an include macro (D) are not recommended.

## 2. How Edge stores a copied printer today (facts)

| Step | Where | What happens |
|---|---|---|
| Save / Save as | `PresetCollection::save_current_preset` (Preset.cpp:3226) calls `Preset::save(&parent->config)` | Only keys from `config.diff(parent)` are written, plus `inherits`. Comparison is exact, on the decoded value. |
| Load | `PresetCollection::load_presets` (Preset.cpp:1855-1905) | `preset.config = parent.config`, then the file's keys are applied on top. A key missing from the file takes the parent's current value. |
| Sidecar | `Preset::save_info` (Preset.cpp:754) | `.info` holds sync_info, user_id, setting_id, base_id, updated_time. No parent text, hash or vendor version. |
| 3MF project | `load_external_preset` (Preset.cpp:2795-2822) | Keys not listed in `different_settings_to_system` are refreshed from the current parent. Listed keys (an edited G-code) travel inside the project as they were. |

When a G-code field becomes a full override:

1. **Any edit.** The field differs from the parent, so the whole text is written. If the user
   reverts the edit, the next save drops the key again.
2. **Detached copies.** `save_current_preset(..., detach = true)` writes the full config with no
   `inherits`. Two callers: the Detach button (Tab.cpp:3390) and **Create Printer**
   (`CreatePresetsDialog.cpp:3012`). These printers have no source at all.
3. **Parent not found at save time.** `Preset::save(nullptr)` writes everything.
4. **"Merely on copy" was not reproduced by reading the code.** A plain Save as writes a diff.
   Opening the Edit G-code dialog and pressing OK returns the same bytes (`SetEOLMode(LF)`,
   `GetTextRaw`). Not tested in a running build.

The user file's `version` field looks like the parent's vendor profile version at the time the
copy was made (the six sampled values all have the shape of old Snapmaker/BBL vendor versions, and
a new copy is built from the parent preset object). It is a hint for "not older than this", not a
base pointer: the G-code edit can be made any time after the copy. Not confirmed in a running build.

One encoding detail matters for any comparison: the U1 0.4 profile stores its start G-code with
escaped newlines today and stored real newlines in April. Both decode to the same value. All
matching must be done on decoded values, never on file bytes.

### What the owner's own user folder shows (counts only, n = 6, one machine)

| Copies | State |
|---|---|
| 3 | No G-code key stored. They follow the parent today. |
| 1 | One stored field (start G-code): the parent's 2026-04-07 text plus **one added line**. The parent has had 12 further distinct texts since. |
| 2 | Three stored fields that share almost nothing with their own parent's text (similarity below 0.2), but are close to **another printer's** shipped text in the same vendor (best line similarity 0.91, 0.92 and 0.67). Edited copies of a different model's G-code, or of a text version the repo never shipped. |
| 0 | Stored fields equal to a current or past parent text ("stale but unedited"). |

Test on the one-line copy, run with `git merge-file`: base = the April parent text, theirs =
today's parent text, and again with the PR #1273 text. **Both merges are clean**, keep the user's
line, and the second one contains `bed_leveling_extruder`.

So in this sample: exact-match following fixes nothing; a three-way merge fixes the one edited
copy; the other two need a vendor-wide base search, will likely show conflicts, and are otherwise
only helped by a warning. No stored field matched any shipped text exactly, in its own parent's
history or vendor-wide (391 and 94 distinct texts with `--full-history`).

### Cost of a shipped history (measured)

Distinct `*_gcode` texts over the whole git history of the machine folder:

| Vendor | Distinct texts | Raw | zlib |
|---|---|---|---|
| Snapmaker | 94 | 241 KB | 13 KB |
| BBL | 390 | 4.2 MB | 176 KB |

The repo's history includes upstream Orca's, so texts shipped before the fork are covered.

## 3. What upstream does (facts)

- Bambu Studio (`C:/Dev/BambuStudio`, 23a337589) and OrcaSlicer (`orcaupstream/main`): the only
  related feature found is the warning on opening a 3MF with modified G-codes (Plater.cpp, "The 3mf
  has following modified G-codes in filament or printer presets", with a preference to silence it).
- No mechanism was found that updates, merges or flags a user printer's G-code after a profile
  update. Searched `src/slic3r/GUI` in both trees for "modified G-code", "customized G-code",
  "outdated", "gcode_changed". Both use the same diff-save and load-over-parent as Edge.
- Edge already has one feature-specific check of this kind: Tab.cpp:2765 warns when wipe tower
  Type 1 is chosen and the change-filament G-code has no `flush_length`.

## 4. Options

| | A. Follow on exact match | B. Three-way merge | C. Marked blocks | D. Include-parent macro |
|---|---|---|---|---|
| Idea | Stored text equals a past shipped text: use the parent's current text | Diff old parent to new parent, apply onto the user's text, show the result | Profiles carry `;=== EDGE BLOCK x BEGIN/END`; updates replace unedited blocks | User G-code holds `{parent_start_gcode}` or a named parent block |
| Helps existing copies | Only unedited stored ones (0 of 4 fields in the sample) | Yes, when the edit is small (1 of 4; the other 3 are custom) | No, only copies made after markers ship | No, the user must rewrite their G-code |
| Needs | History of shipped texts | History of shipped texts, a line diff3 (none in the repo), a review dialog | Editing every vendor's G-code | A parent lookup at slice time; the flattened config has no parent |
| Risk to printers | Low: the result is exactly a text Edge ships | Medium: a clean text merge can still be wrong G-code, so the user must see it | Medium: marker comments land in every G-code file and change every gate baseline | High: an old Edge, Orca or Bambu Studio that opens the project fails with "Variable does not exist" |
| Upstream merge cost | None (new files, one hook) | None (new files, one hook) | High: every profile sync conflicts in the start G-code, the most edited text there is | Medium: PlaceholderParser and full-config assembly |
| Translations | 1-2 strings | About 15 strings | Block names shown to users | 2-3 strings and documentation |
| Effort | Small | Medium | Large and permanent | Medium |

A and B share the history file, so A is nearly free once B's input exists. C and D are rejected:
neither helps a copy that exists today, C taxes every upstream profile merge, and D cannot express
the common case (the sample edit is one line in the middle of the text).

Neither A nor B can help a fully custom G-code. That case needs option **E: required-placeholder
warnings** (a table of setting, placeholder, G-code key; the Tab.cpp:2765 check made general).

## 5. Recommended design

### 5.1 Shipped history

- `scripts/gen_gcode_history.py` walks git history (`--full-history`, so merges do not hide texts)
  of `resources/profiles/<Vendor>/machine` and
  writes `resources/gcode_history/<Vendor>.json`: per system printer and G-code key, the ordered
  list of distinct texts (inheritance resolved, values decoded and normalised).
- It lives outside `resources/profiles` so the three profile validators never see it.
- Regenerated by the `profile-change` workflow whenever a machine G-code changes, and checked in CI
  (the newest entry must equal the current profile text).
- Normalisation for matching: decode, CRLF to LF, strip trailing spaces per line, strip trailing
  blank lines.

### 5.2 Classification (libslic3r, new `PresetGcodeSync.{hpp,cpp}`)

For each G-code key stored in a user printer, compared first with its parent's history and then
with every shipped text of the same key in the vendor (the sample shows copies whose text comes
from a different printer than their parent):

| State | Test | Action |
|---|---|---|
| Follows | Key not stored | Nothing (today's behaviour) |
| Stale, unedited | Equals a past shipped text | **Use the parent's current text in memory, no prompt.** The file is not rewritten; the next normal save drops the key. One log line. |
| Edited, update available | Closest past text has line similarity of 0.6 or more, and the printer that text belongs to has changed it since | Offer the three-way merge (5.3). The update comes from the printer the text was taken from; when that is not the parent, the dialog says so. |
| Edited, up to date | Closest past text is the parent's current text | Nothing |
| Custom | Similarity below 0.6 to every shipped text | Never merged. Only placeholder warnings (5.4). |

- Runs in the user-preset load path, so the GUI, the CLI and hub slices all get the same text.
- Printer keys covered: `machine_start_gcode`, `machine_end_gcode`, `before_layer_change_gcode`,
  `layer_change_gcode`, `time_lapse_gcode`, `change_filament_gcode`,
  `change_extrusion_role_gcode`, `printing_by_object_gcode`, `machine_pause_gcode`,
  `template_custom_gcode`, `file_start_gcode`.
- The base for a merge is the closest past text; the file's `version` breaks ties. Later (PR 2) the base's hash is recorded in
  `.info` when a field first becomes an override, which removes the guess. An older Edge that
  re-saves the preset drops the extra line; the similarity search is then the fallback.

### 5.3 Review dialog for edited fields

- One row per field with an update: printer, field, "N lines changed by Edge, your M edits kept",
  and a state: **Merges cleanly** or **Needs your choice**.
- Per field: a side-by-side view (yours / merged result; `FullCompareDialog` in
  UnsavedChangesDialog.cpp is the starting point) and three choices: Apply update, Keep mine,
  Use system G-code.
- A conflict is never resolved automatically. The field shows both versions and offers Keep mine
  or Use system only.
- **Apply puts the merged text into the printer as an unsaved edit.** The user saves or discards
  it like any other change, so there is an undo and no file is written behind the user's back.
- "Keep mine" is remembered per printer, field and parent text, so the prompt does not return
  until the parent changes again.

### 5.4 Required-placeholder warnings (option E)

- A small table: `bed_leveling_tool` not Auto needs `bed_leveling_extruder` in
  `machine_start_gcode`; wipe tower Type 1 needs `flush_length` in `change_filament_gcode`.
- Checked when the setting changes (message, as today) and at slice time (non-critical warning).
- Needs no history, so it also covers custom and detached printers. New features add one row.

### 5.5 Where it shows

| Place | What |
|---|---|
| After a profile update or app update | One notification: "Edge updated the G-code of N printers you customised. Review". Opens the dialog. Not shown when only silent follows happened. |
| Printer settings, Machine G-code tab | A status line under each field (Follows system / Edited, update available / Custom) with **Compare with system** and **Review update**. Reset to system already exists (the per-option revert arrow). |
| Feature prompts | The placeholder warning, with a button that opens the review dialog when an update would add the placeholder. |

## 6. Phased plan

| PR | Content | Risk |
|---|---|---|
| **PR 1** | History generator and files; `PresetGcodeSync` classification (vendor-wide), normalisation and line diff3 with unit tests; silent follow for stored fields that equal a past shipped text, for inherited copies; G-code tab status line, Compare with system and the review dialog (applies as an unsaved edit); startup notification. | No G-code changes without a click, except a stored text that is byte-for-byte an old Edge text. |
| **PR 2** | Placeholder warning table (moves the Tab.cpp:2765 check into it, adds #1273's row); base hash in `.info`; 3MF load: a G-code key in `different_settings_to_system` that equals a past shipped text follows the parent, an edited one gets the review prompt. | Touches the project load path; needs 3MF round-trip tests. |
| **PR 3** | Detached and Create Printer copies: find the source by matching their texts against the whole vendor history and offer to re-attach. Filament start/end G-code. Optional preference to apply clean merges without asking. | Re-attach changes how a preset is stored. |

PR 1 closes the most of the gap because it is the only step that reaches an edited field. Its
silent follow is nearly a no-op for inherited copies: they do not store unedited G-code in the
first place, so "unedited fields follow the parent with no user action" is already true today. The
stored-but-unedited cases are detached and Create Printer copies (PR 3) and 3MF projects (PR 2). PR 2's warning is the only help for custom copies and
is small enough to move into PR 1 if the owner prefers (D6).

## 7. Decisions for the owner

- **D1. History source.** Shipped history generated from git (recommended) / record the base only
  from now on (does nothing for existing copies) / both (plan: both, base hash in PR 2).
- **D2. Vendors in the history.** All vendors (a few MB raw, compressed in the installer) /
  only vendors Edge edits (Snapmaker, BBL and others named by the owner). Recommended: all.
- **D3. Clean merges of edited fields.** Always ask (recommended) / apply automatically with a
  notification and undo.
- **D4. Silent follow on exact match.** Yes (recommended; the result is a text Edge ships) / ask.
- **D5. Similarity threshold** below which a field counts as custom: 0.6 proposed.
- **D6. Placeholder warnings in PR 1 or PR 2.**
- **D7. 3MF projects** carrying an edited G-code: in scope in PR 2 (recommended) / leave as today.
- **D8. Detached and Create Printer copies:** offer re-attach in PR 3 / leave alone.
- **D9. Filament start/end G-code:** include in PR 3 / printers only.
- **D10. Over-the-air profile updates:** ship the history file with them, so a text updated between
  releases is known. Recommended yes if profile bundles are still delivered that way.
- **D11. C and D rejected.** Confirm.
- **D12. Text taken from another printer than the parent:** follow that printer's updates
  (recommended, with the source named in the dialog) / treat as custom.

## 8. Risks

- **A clean merge that is wrong G-code.** Text merging knows nothing about G-code order. Mitigation:
  never applied without the user seeing it (D3), applied as an unsaved edit, and the existing
  custom G-code validation runs on the result.
- **Wrong base picked** for a copy with no recorded base. Mitigation: the 0.6 threshold, the diff
  in the dialog, and the recorded hash from PR 2 on.
- **A user who wanted an old text.** A copy storing an exact old shipped text is silently moved to
  the new one. This is what an unedited copy does today anyway; it only arises through detach,
  import or a 3MF. Logged, and D4 can turn it into a prompt.
- **History out of date.** If a profile ships a text the history lacks, a later copy of it reads as
  custom after the next change. Mitigation: the CI check in 5.1.
- **Older Edge on the same user folder.** No new key goes into the preset JSON, so nothing is
  stripped or misread. The `.info` line is dropped by an old version and rebuilt by similarity.
- **Printers.** The feature only changes text; it never contacts a printer. No profile G-code is
  edited, so G-code identity gates are unaffected for system printers.

## 9. Test plan

- **Unit (libslic3r_tests):** normalisation (escaped and real newlines give one hash); diff3 clean,
  conflict, both-sides-same-change, empty base; classification of the five states; the April U1
  text plus one line merges cleanly onto today's text and onto the #1273 text.
- **Preset load:** a user printer storing an old shipped start G-code loads with the current text
  and saves without the key; one storing an edited text is untouched on disk until Apply and Save.
- **Generator:** run twice gives identical files; newest entry equals the current profile for every
  system printer (CI).
- **CLI and gate:** `gcode-gate` identical to the baseline for system printers; a CLI slice with a
  stale-unedited user printer equals the slice with its parent.
- **PR 2:** 3MF round trip with an edited G-code; warning shown and silenced by adding the
  placeholder.
- **Owner hand test:** copy the U1 0.4, add one line to the start G-code, install a build whose U1
  start G-code changed; expect the notification, a clean merge, and the added line kept after Apply.
  Then a fully custom start G-code with the bed leveling tool set: expect the placeholder warning.

## 10. Not verified

- "Merely on copy" was checked by reading code only, not in a running build.
- The inline multi-line G-code field (not the Edit dialog) was not checked for whitespace changes.
- The sample is six copies on one machine.
- Whether profile bundles are still delivered over the air in Edge (D10) was not confirmed.
- History sizes were measured for Snapmaker and BBL only.
- Whether the repo history holds every text shipped before the fork, and what `version` in a user
  file is updated by, were not confirmed.
- No merge was tried on the two copies whose text comes from another printer.
