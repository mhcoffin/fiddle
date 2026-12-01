# Bridge maps: section profiles, installation and project history

**Workflow (2026-10-20).** Fiddle has one bridge map per section:
strings r6, woodwinds r4, brass r4, pitched percussion r3, unpitched
percussion r5 and fretted instruments r2 (all wire schema 2,
with Dorico's note durations, dynamics curve, articulation deltas, and beat
stress pinned; see [What reaches instruments](#what-reaches-instruments)).
**Chairs → Install Playback Template** chooses the map for every chair from its
Dorico instrument (`BridgeSections.h`), writes the maps into the Fiddle playback
template, and pins the section revisions with the project's branch/version. Every
other chair keeps the universal Fiddle map. Users do not assign ports, channels
or maps. A branch keeps the revisions it pinned even when the app ships newer
built-ins; editing a map is future editor work.
**Chairs** shows a unified **Dorico playback template** card at the top of the panel (with a collapsible **Bridge maps** drawer tucked into its footer) and each chair's bridge map and live status in its row. When
a current setup's pinned map is older than the app's built-in one (after an app upgrade), the card offers
**Update Bridge Maps** (and the expanded drawer offers per-section **Update to rN** and **Export…**):
one undoable change that repins the section and moves every channel that used
the old map. Then reinstall the playback template with Dorico closed and
reapply it in open projects. Until then a project that still has the old
revision plays with it, since Fiddle decodes any revision it installed before
([older revisions](orchestral-bridge-maps.md#older-revisions-2026-11-20)); only
a copy matching no installed revision is withheld. The separate Technique
Catalog window was removed on 2026-10-19.

Chair Manager words the status for musicians: the beacon is the map's
"version ID", and withheld notes are "not played". A chair's line reads, for
example, "Orchestral strings map · ✓ Verified · 2 notes not
played (outside the instrument's range)". The other states are "Checks on
playback" (calm neutral tone before playback starts), "Not receiving from
Dorico · reapply template" (amber warning when other chairs reported during
playback: Dorico sends every channel in its template an Init at playback start,
used or not, so a silent one isn't in the project's template), "✓ Verified from
export" (attested), "✓ Playing Dorico's rN map" (info tone: the project has
another revision Fiddle installed before, which decodes the channel), "Wrong
map version in Dorico · muted" (error tone: a beacon matching no installed
revision, or several) and "Unverified · muted" (a schema-1 map without
attestation). Its tooltip explains the check, gives the received and expected
beacon and the fix, counts notes not played by reason, and lists the other
diagnostics.

Chair Manager and a quiet amber-light pill next to `CPU%` in the main mixer
toolbar also track whether Dorico's global playback template matches the
current chairs and prevent accidental downgrades. Installing records what was
installed, one line per chair (identity, MIDI destination and pinned map) plus
installed section revisions, in `installed-playback-template.json` in Fiddle's
app data folder. Dorico's template is global, so the record is too: checking
out another version compares against it. **Install Playback Template** stays
disabled when the template is already up to date, when an older project uses
its own saved copy of a previously installed template, or when installing would
downgrade Dorico's installed bridge-map revisions. For older projects, both the
toolbar popover and Chair Manager explain that doing nothing is fine for quick
tweaks or stem exports, and offer a guided switch to any Fiddle branch whose
head matches Dorico's installed template (auto-saving edits first and showing
the Dorico reapply checklist). New or changed chairs on a current setup note
"reinstall template" in place of their bridge-map status, and chairs on the
universal map show no status. Until the first install after this change, Fiddle
has no record and says so in the card. See `PlaybackTemplateRecord.h`.

Keeping Dorico in step takes three things: install the template when Fiddle's
chairs change (the status card), restart Dorico so it loads new or changed maps from
its library additions, and reapply the Fiddle template in each existing project,
which keeps the template it was given. Fiddle can't see the last two directly;
a skipped chair or a different version ID after playback starts shows them.
The compiler/decoder exists; production Dorico acceptance is still pending.

The manual workspace described below (starting-map buttons, per-port
assignment, advanced XML publishing, export verification, bundle import) was
removed from the UI on 2026-10-19. `BridgeMapCommands` keeps the publish,
import and verify operations for tests and a future editor.

## Source and revisions

The stored Dorico expression-map XML is authoritative. Publishing validates it
and derives a decoder from its actual On/Off actions, canonical PT IDs, explicit
length conditions, dynamics policy and musical range. Mutex groups affect
Dorico's selection/cancellation rules; they do not define decoder dimensions.
The decoder groups commands by CC or keyswitch conduit. In particular, it does
not infer length from CC102 modulo five.

Edit the selected map under **Advanced XML draft**, then **Publish new revision**.
Publication creates new Dorico map and mutex-group IDs and increments the revision. Existing
revisions and assignments remain intact. Assign the new revision explicitly
when ready. Undo/Redo includes publication and assignments. Draft text is not
saved until published. A structured technique/dimension editor is future work.

Each assigned input supports **one Dorico voice per port/channel**. Port numbers
in this UI are 1–16; internal ports are 0–15. Channels are 1–16 throughout.
Port 1/channel 1 is reserved for the metronome. Assignments precede layer fan-out,
so every layer listening to that input receives the same decoded intent.

## Cooperating with Dorico

1. Select **Chairs → Install Playback Template**. The installer assigns each
   section chair its map, writes the pinned maps, and references them in both
   Dorico's endpoint configuration and preset library.
   Restart Dorico and apply the **Fiddle** playback template. Updating library files does not
   update a map already embedded in a Dorico project.
2. Start playback so Dorico sends the map's Init and current commands. For a
   schema-2 map, Init includes the **revision beacon** (KS126/KS127). If it
   matches the assigned revision, the input is verified for that playback; the
   chair's status in Chair Manager shows **✓ Verified**. If it
   matches another revision Fiddle installed before, Fiddle decodes the input
   with that revision. Otherwise Dorico is playing a different map: notes on
   that input are withheld and the row shows the received and expected beacon. This is evidence from the live MIDI stream,
   not from the exported file.
3. Optionally, or for schema-1 maps, export the assigned map from Dorico and
   select **Verify assigned map**. The comparison uses the map's *semantic*
   fingerprint, so Dorico reordering rows or renaming the map does not fail it.
   You attest that the export is the assigned map. A beacon mismatch overrides
   this attestation.

Stopping clears received state, including the beacon; the next playback must
reconstruct it. Attestation is session-only: opening a score, checking out a
version, or changing the bridge registry clears it, and a mismatching export
revokes it. A note plays once its input is verified and the base articulation
has arrived. Add-on dimensions Dorico has not sent count as unspecified, which
is what Init sends. Unknown command values invalidate their dimension rather
than falling back to Natural. Command-note releases are consumed as physical
releases and do not clear a sticky articulation. Unassigned inputs retain
legacy decoding. Bridge maps reports, per input, the last reason a note was
withheld and counts of withheld notes by reason, invalid commands, stale Offs
ignored and early Offs suppressed. Consumed commands also appear in the debug MIDI feed,
flagged `bridgeCommand`.

Stop playback and release auditioned notes before editing, assigning or
verifying. Keep Auto mutual exclusion and Apply Stage Template Settings off in
the bridge map, with Init enabled and explicit mutex groups. The compiler checks
these map settings. Project-wide playback options, generated trills/ornaments,
and downstream instrument behavior are separate concerns; this workspace does
not certify them or change Dorico preferences. Use explicit successor techniques
where the score requires a return after a temporary technique; automatic returns
still need host acceptance within the supported one-voice scope.

## Template smoke test

The template installer is now connected to project bridge assignments. The
following is the first host smoke test, not a claim that it has already passed.

1. Save work and reopen the rebuilt Fiddle app. Use a separate test branch/project
   with three chairs: violin, flute and horn. Use Solo players for flute and horn;
   use the same solo/section violin choice when creating the Dorico score. Assign
   a working sound layer and instrument expression map to each chair. A chair
   without a sound layer will not produce audio.
2. Nothing to assign: the installer derives each chair's map from its instrument.
3. With Dorico closed, select **Chairs → Install Playback Template**. Installation
   stages a complete package, retains older immutable bridge files, and restores
   replaced files if publication fails. Changing a pin marks the template as
   needing reinstallation. The older ensemble/library rebuild commands direct
   projects with bridge documents to Chairs rather than reallocating inputs.
4. Open Dorico and create a small score with the three matching players. Apply
   the **Fiddle** playback template. Check that violin uses Strings, flute uses
   Woodwinds and horn uses Brass at the expected destinations. Use the normal
   Fiddle plugin and one voice per channel. Keep the current Fiddle test branch
   selected so the new score connects to that setup.
5. Start playback once and check that each chair in Chair Manager reports
   **✓ Verified** (its beacon matches). A successful installation does not perform this check.
   If a beacon mismatches, Dorico is playing another map on that input: export
   it from Dorico, keep the file for inspection, and use **Verify assigned map**
   to compare it rather than bypassing the check.
6. Write four bars of repeated notes in a comfortable register. Use ordinary
   quarter notes, short staccato notes, a half note and a whole note; keep one
   voice in each part. Play from the beginning, stop/restart, and start at bar 3.
   Check audio, note lengths and the incoming/selected techniques in Fiddle.
7. Once the base test works, try violin non-vibrato → con vibrato and horn muted
   → open, with explicit successor markings. Choose articulations supported by
   the sound layer when judging audio. Compare decoded PTs separately from
   whether the particular library implements the requested sound. Natural is
   not a blanket add-on reset.
8. Save the score and Fiddle version, reopen, verify the maps again, then replay.
   The pinned source/revision should restore without referring to an external
   candidate file. Record failures by input, bar/note, received commands and
   decoded PTs, including whether starting from the beginning changes the result.

No acceptance evidence is implied by the automated installer tests: Dorico's
initialization, export normalization and playback behavior remain to be observed.

## Playback options an expression map can override

Dorico 6's expression-map editor offers these overrides (checked 2026-10-29);
anything else in Playback Options, such as **Maximum duration for staccato
playback technique** (default a quarter note, stored as `8`), applies from the
project and can't be pinned:

| Group | Overrides |
| --- | --- |
| Durations | default, staccato, staccatissimo, tenuto, marcato and legato note durations *(pinned at 100%)* |
| Repeated notes | shorten note if followed by abutting note of same pitch *(pinned off)*; additionally enforce a gap between repeated notes, minimum and maximum gap |
| Switches | expression map switches before notes *(pinned at 10 ticks)* |
| Timing | humanize start positions; humanize end positions; default unmeasured tremolo length; consider tempo changes in tremolos; in trills |
| Dynamic curve | curve power, minimum and maximum level *(pinned linear, −8..8)* |
| Humanize and stress | humanize written dynamic (pitched, unpitched); reset level for short consecutive gradual dynamics of the same direction; first-beat and other-beat increases (pitched, unpitched) *(pinned at 0 since strings r6 / woodwinds r4 / brass r4 / pitched percussion r3 / unpitched percussion r5 / fretted r2 / keyboards r1)* |
| Articulation dynamics | accents, marcato, tenuto, ghost notes *(pinned at 0)* |
| Pitch contour | use pitch contour emphasis; scale of its effect; maximum effect on dynamics |
| Voice balancing | use polyphonic instrument voice balancing; percentage of its effect |

The bridge maps pin only the rows marked; humanization, contour and voice
balancing are left to the project (they act on the level, which Fiddle carries
through), while beat stress is pinned to 0 in current revisions so Fiddle owns
it (older 15-override revisions still leave beat stress in Dorico).

## Supported compiler schemas 1 and 2

The compiler accepts one flattened map with independent CC102–119 and positive
velocity-coded keyswitch actions outside the declared musical range. The base
writes CC102 and has one explicit note-length condition per code; add-ons own
one conduit each, with consistent reset values. Init must set Natural and clear
every add-on conduit. Ambiguous codes, duplicate switch IDs, conflicting map
identities, unsupported fields/actions, inheritance, pitch/velocity filters,
non-neutral timing/length/velocity modifiers, monophonic behavior and playback
overrides are rejected, except two override policies (or none): the 15-override
base policy — all six note-duration options
(`timingOptions.note/staccato/staccatissimo/legato/tenuto/marcatoDurationPercent`)
at `int: 100`, `timingOptions.alwaysTruncateAbuttingNotesOfSamePitch` at
`bool: false`, `timingOptions.numTicksBeforeForSwitches` at `int: 10`
(Dorico's default), and linear dynamics (`dynamicsOptions.dynamicCurveParams` at
`string: "0.500000,1.000000,1.000000"`, `min/maxProfileLevelForPlayback` at
`int: -8`/`int: 8`, and the accent, marcato, tenuto and ghost-note deltas at
`double: 0`) — and the 19-override policy that adds all four beat-stress deltas
(`dynamicsOptions.primaryBeatStressDelta`, `beatStressDelta`,
`unpitchedPercussionPrimaryBeatStressDelta`, `unpitchedPercussionBeatStressDelta`)
at `double: 0` (all four or none). Both policies mark the map's notes
`dorico_pinned_playback`; the 19-override policy also marks them
`dorico_pinned_beat_stress` (and unpitched percussion maps mark them
`dorico_unpitched`), and both are part of the semantic fingerprint. CC1 or
velocity dynamics and note-velocity attack are supported. The observed base
flags 0/1 are preserved as Dorico selection metadata. Rejection leaves the
existing published project unchanged.

**Schema 2** is declared by Init actions on KS126 and KS127 (both or neither).
Their velocities must equal the beacon derived from `entityID:version`
(SHA-256, first four bytes, mod 127², encoded as two velocities 1–127).
Publishing through Fiddle restamps the beacon whenever it rewrites the identity,
and also when an imported or edited map's beacon is stale. It refuses a revision
whose beacon matches another revision of the same family, installed or in the
project, since Fiddle decodes an older project's revision by its beacon
([older revisions](orchestral-bridge-maps.md#older-revisions-2026-11-20)). In schema 2 every
add-on Off must equal On + 64 (On values below 64); the reset is CC 0 or KS
velocity 1, written by Init. No add-on may use KS126/127, and the musical range
must end below 126.

The content fingerprint includes all selected-map fields, attributes and
ordering, decoder schema, and declared range; format-only whitespace is
normalized. It identifies a stored revision (project keys, installed file
names), and schema-1 fingerprints are unchanged from before. A separate
**semantic fingerprint** covers only what Dorico or the decoder act on: identity
and version, base rows (techniques, length, flags, dynamics, action), add-on
techniques and actions, mutex groups and Init. It ignores display text,
formatting and row order, and is what **Verify assigned map** compares. Neither
proves audible playback; the beacon is the live check.

## Percussion maps (unpitched sections)

Dorico plays an unpitched instrument only through a **percussion map**
(`DrumKitNoteMapDefinition`: instrument + technique set → pitch) paired with
the expression map on the endpoint. The unpitched section's `.doricolib`
therefore holds both entities, and one document compiles both: the content
fingerprint appends the percussion map (existing pitched fingerprints are
unchanged), the semantic fingerprint adds the map's identity, entries and
instruments, and the installer writes the map's `drumkitNoteMapID` into the
endpoint configuration and a `<DrumKitNoteMap>` beside each `<ExpressionMap>`
in the template presets. Publishing renames and reversions the percussion
entity in lockstep with the expression map.

The percussion map carries no technique the expression map does not. The
host run in [`experiments/unpitched-percussion-bridge/results-01.md`](../experiments/unpitched-percussion-bridge/results-01.md)
showed that Dorico gives the expression map every technique regardless of
the percussion map, falls back to the Natural entry for a technique the map
lacks, and sustains a roll only when the entry it picked carries the roll.
So every instrument gets the same small table, Natural and the roll kinds,
all on one pitch (36 in r2): the pitch names nothing, the chair names the
instrument, and strokes, surfaces, rolls, modifiers and dynamics arrive
through the bridge's dimensions exactly as for a pitched section. The
decoder withholds a note on a pitch the map never sends (`UnmappedPitch`).

The compiler requires: exactly one percussion map in the library, with its
own entity ID, no parent (`inheritanceMask` 0), `applyStageTemplateSettings`
false and the expression map's version; entries with only
`instrumentEntityID`, `techniqueIDs`, `pitch` and `name` (an entry's own
`keyswitches` and `variant` are rejected); pitches inside the musical range;
no instrument with the same technique set twice; the same table for every
instrument; and an entry that is exactly `pt.natural`. Several entries may
share a pitch. The r2 generator (`profiles.py`, `PERCUSSION`) produces this
shape from `PITCH` and `ENTRIES`.

## What reaches instruments

Besides notes and bridge commands, the plug-in maps every CC 0–119 plus channel
pressure and pitch bend through VST3 MIDI mapping. Channel-mode messages
120–127 are excluded. The 21 original controllers keep their parameter IDs and
remain automatable; the added ones are hidden parameters, a choice still to be
checked in Dorico. Non-bridge CCs pass to every layer. Pitch bend and pressure
take the annotator path: a layer map whose `pitchBendRange` differs from the
bridge's ±2 semitones gets bend rescaled. Live CC1 dynamics are re-expressed on
the controller(s) the current base switch's `volumeType` names, while notes
sound, when that base uses CC dynamics.

Each layer then plays its own (library) expression map the way Dorico would
play that map directly:

- **Switch choice.** Dorico's resolution order (exact base, base + add-ons,
  two of three, technique priority, fallback, Natural) runs on the decoded
  techniques. A base switch only applies to notes inside its `velocityRange` and
  `pitchRange`, judged on Dorico's velocity and pitch before the switch's
  velocity factor or transpose. The priority tier knows Dorico's canonical
  harmonic, pizzicato and mute IDs (`pt.naturalHarmonic1`, `pt.cupMute`,
  `pt.harmonMuteStemIn`, …) as well as the older lowercase spellings.
- **On and Off actions.** A switch's On actions are sent when the selected
  switch (base or add-on set) changes, not for repeated notes. Its Off actions
  are sent at that change, before the new switch's On actions, for each base or
  add-on that is no longer selected. A note ending never sends Off actions, so an
  overlapped note ending cannot undo its successor's switch. Keyswitches go at
  the note's time, ahead of it in send order; there is no extra fixed lead.
- **Channel switches.** A `kChannelSwitch` action sends no message of its own.
  It moves the note, the switch's other actions, its dynamics and live
  controllers to that channel; the note-off follows its note-on there. Fiddle
  reads `param1` as an absolute 1-based MIDI channel. A switch without a channel
  action plays on the layer's input channel.
- **Timing.** `millisecondsBefore` plays the note and its switch actions that
  much earlier; with several switches selected the largest lead wins. The
  note-off moves too only with `applyMillisecondsBeforeToEndOffsets`, and live
  controllers only with `applyMillisecondsBeforeToControllers`. Switch actions
  also go ahead of their note by Dorico's **Expression map switches before
  notes**: the bridge maps pin Dorico's to its default 10 ticks, so the
  decoder always sees the same timing, and each layer applies its map's own
  `timingOptions.numTicksBeforeForSwitches` override, else the project value
  in the **Settings…** window's **Dorico playback options** group (default 10).
  A switch's own `ticksBefore`, when set, replaces both (an assumption; the
  precedence is unverified). Ticks convert at the live tempo assuming 480 per
  quarter note. Fiddle's playback delay supplies the lookahead.
- **Durations.** The section bridge maps override Dorico's six note-duration
  playback options (note, staccato, staccatissimo, legato, tenuto, marcato) to
  100%, so Dorico sends written lengths and the decoder marks each note
  `dorico_pinned_playback`. Each layer then applies, per category, its own
  expression map's override if it has one, else the project's Dorico options,
  which Fiddle cannot read: copy them from Dorico's **Library ▸ Playback
  Options ▸ Timing** into the **Settings…** window's **Dorico playback options** group (saved with the project,
  undoable; defaults 90, 50, 25, 105, 100 and 75%). Layers without an
  expression map apply the project values too. The switch's `lengthFactor`
  then applies as usual. Older bridge revisions and the universal map send
  durations Dorico already scaled with the project's options; there only a
  layer override changes a duration, by override ÷ the project value.
- **Repeated pitches.** The bridge maps also turn off Dorico's **Shorten note
  if followed by abutting note of same pitch**, so Dorico sends each note's
  full written length. Each layer then makes sure a note never overlaps the
  next note of the same channel and pitch: the earlier note ends 1 ms before
  the later one starts, whichever arrives first. Hosted instruments get no
  note IDs, so without this a lengthened note's note-off (legato 105%, or a
  later note's `millisecondsBefore`) would silence the following note. This
  covers what the Dorico option does; the keyboard-only repeated-note gap
  options are left to Dorico.
- **Dynamics.** Measured in [experiments/dynamics-curve](../experiments/dynamics-curve/results-01.md):
  Dorico gives each dynamic a level (p −1, pp −2 …, mp −0.5, mf +0.5, f 1 …),
  bends it with an S-curve between the minimum and maximum level, and sends
  `round(1 + 126 × curve)` on CC1 or velocity; accent, marcato and tenuto add
  to the note's level, ghost notes subtract. The bridge maps pin a linear curve
  over −8..8 with no articulation deltas, so Fiddle reads each note's level back
  from CC1 or velocity. Each layer then re-expresses it with its expression
  map's own dynamics overrides, else the project's values (curve power, minimum
  and maximum level, and the four adjustments in the **Dorico playback
  timing** group; defaults 2.5, −6, 6, 0.5, 0.8, 0 and 2.5), on the switch's
  `volumeType` controller(s) and/or velocity. A switch that takes dynamics only
  on controllers gets velocity 100, as Dorico sends. Live CC1 changes are
  re-expressed the same way; layers without an expression map use the project
  curve on CC1 and velocity. One bridge step is about 0.13 level, so a value can
  land one MIDI step from what Dorico would send where the layer's curve is
  steep. Dorico sends a new dynamic's CC1 up to 7 ms after its note-on, so a
  pinned note with CC1 dynamics is held (up to 10 ms of Dorico's time, at its
  original trigger time) until that CC1 arrives. Current bridge revisions also
  pin Dorico's four beat-stress deltas (`primaryBeatStressDelta`,
  `beatStressDelta`, `unpitchedPercussionPrimaryBeatStressDelta`,
  `unpitchedPercussionBeatStressDelta`) to 0 so Fiddle applies beat stress itself (from
  Project Settings, per-layer expression-map overrides, or Lua MIDI FX via
  `note.beat_stress`); this requires Dorico's metronome click routed to Fiddle
  port 1, channel 1 and enabled for playback (`docs/clicks.md`), otherwise every
  note arrives as off-beat and receives no beat stress. Older 15-override
  revisions still leave beat stress in Dorico and receive no extra beat stress
  from Fiddle. Humanisation, pitch
  contour and voice balancing stay in Dorico; they act on the level, so they
  survive the re-expression.
  Dorico's other timing options (humanisation, repeated-note truncation,
  maximum staccato duration) still apply in Dorico and are not emulated.
  Confirmed in Dorico by score test `basic-rhythm-20261029-180214` (Strings
  r5): written lengths arrive within 1 ms, and an mf note's CC1 is 68
  (level 0.5 on the pinned linear −8..8 curve) on every note.
- **Initialization.** When Dorico's transport starts, each layer sends its
  map's enabled `initSwitchData` actions on its input channel and forgets the
  switch state left from the previous playback, so the first note sends its
  switch again.
- **Not emulated.** `monophonic` (Dorico's monophonic legato) is parsed and
  shown but not applied: overlapping notes reach the instrument exactly as
  Dorico sent them through the bridge.

## Persistence and portability

Project settings store the complete source XML, schema, fingerprints, ranges and
endpoint assignments. These settings participate in content hashes, commits,
checkout, SQLite persistence and the existing full-state blob format. Older
projects without bridge documents retain their existing settings serialization
and hashes. Divergent changes to bridge settings on both branches require manual
reconciliation before merging; the version store does not choose a decoder.

**Export project bundle** saves a portable `.fiddlebridge` containing bridge
documents and assignments. Import explicitly replaces the project's bridge
registry and is undoable. It does not include mixer state, plugins or history.
Import recompiles sources and checks fingerprints before changing live state.

The native plugin's Dorico state still identifies the exact Fiddle branch/version;
it does not embed a complete portable Fiddle snapshot. Reopening a Dorico project
on the same installation restores the pinned revision from Fiddle's version
database. A `.dorico` alone is not yet a self-contained Fiddle backup: retain the
Fiddle database and export bridge bundles when transferring projects. Embedding
a recoverable full project snapshot in host state remains future work.

The legacy audit tools were removed on 2026-10-19. A coverage check of chair
library maps against their section map is future work. Template installation
uses project pins; production host acceptance remains separate work.
