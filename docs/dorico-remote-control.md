# Dorico Remote Control API — Findings & Planning Guide

Dorico 6 exposes a local WebSocket server (`ws://127.0.0.1:4560`) that lets a local client inspect Dorico state, run Dorico commands, and open/play/close projects. This document records what was verified live against **Dorico Pro 6.2.40** (with FiddleServer running) and how future Fiddle features should account for it.

The first consumer is Fiddle's automated score-test runner ([`tests/score/dorico_rc.mjs`](../tests/score/dorico_rc.mjs) + [`tests/score/run_dorico.mjs`](../tests/score/run_dorico.mjs)). `FiddleServer` itself does not yet embed an RC client.

---

## 1. Protocol & Handshake

- **Transport:** Plain WebSocket to `ws://127.0.0.1:4560` (configurable port in Dorico preferences, default `4560`), UTF-8 JSON frames.
- **First-time pairing:**
  1. Client sends `{ "message": "connect", "clientName": "<name>", "handshakeVersion": "1.0" }`.
  2. Dorico pops a modal **"Allow Remote Client"** dialog and registers approved clients in `~/Library/Application Support/Steinberg/Dorico 6/remoteclients.xml`.
  3. On approval, Dorico replies `{ "message": "sessiontoken", "sessionToken": "<token>" }`.
  4. Client replies `{ "message": "acceptsessiontoken", "sessionToken": "<token>" }` and Dorico confirms `{ "message": "response", "code": "kConnected" }`.
- **Subsequent connections:** Send `{ "message": "connect", "clientName": "<name>", "handshakeVersion": "1.0", "sessionToken": "<saved>" }`. Dorico replies `kConnected` with no dialog. If the token is invalid or forgotten, Dorico drops the socket immediately.
- **Critical warning — do not abandon an unanswered approval dialog:** Closing the WebSocket while Dorico's modal "Allow Remote Client" prompt is still open can leave Dorico wedged. Always give the user a generous timeout (e.g. 120 s) and wait for their response.

---

## 2. Live-Verified Protocol Quirks

Every quirk below was hit live on Dorico Pro 6.2.40:

1. **`status` pushes are incremental deltas, not full snapshots.**
   - Clients must merge pushed `status` messages into a local object.
   - `getstatus` returns the full current snapshot (80 keys).
2. **`activatedForPlayback` stays `true` even when `hasScore` is `false`.**
   - When a new score opens after closing the previous one, Dorico often omits `activatedForPlayback` from its `status` delta because the boolean did not change (`true` → `true`).
   - Do not wait solely on a pushed `activatedForPlayback: true` delta after `File.Open`; call `getstatus` once the new `activeOpenScoreID` appears, and only wait on a delta if `getstatus` reports `activatedForPlayback: false`.
3. **State deltas can arrive *before* the command's `{ message: "response", code: "kOK" }`.**
   - For example, `File.CloseProject` frequently pushes `status { hasScore: false }` before `kOK`.
   - Always register state waiters *before* sending the command and check already-merged state immediately.
4. **Command query parameters are NOT URL-decoded.**
   - `File.Open?File=/path/with spaces/foo.musicxml` works raw, whereas `%20` fails and paths containing `&`, `?`, or `=` break Dorico's query parser.
   - The same applies to `Play.SetPlaybackOptions?Dictionary=...` (see below).
5. **Opening a score while another score is active triggers a modal dialog.**
   - Dorico pops **"Activate Project for Playback"** if another project is already open/activated, blocking automation until dismissed.
   - Closing existing projects first (`File.CloseProject?OpenScoreID=<id>&Save=false`) lets `File.Open` open and activate cleanly with zero dialogs (~2–3 s).
6. **Brief `kCommandNotAllowed` window right after opening a score.**
   - `File.Open` returns `kOK` and reports `activatedForPlayback: true` while Dorico is still finishing async plugin load/sync (`Plugin load finished` / `Sync complete` in `application.log`).
   - Commands like `Play.EnableClick` and `Play.StartOrStop` can return `kError (kCommandNotAllowed)` if sent immediately before plugin sync finishes (~1–3 s).

---

## 3. Live-Verified Commands & Formats

All commands below were tested live on Dorico Pro 6.2.40 (`{ "message": "command", "command": "..." }`):

| Command | Purpose & Notes |
| --- | --- |
| `File.Open?File=<raw-path>` | Opens `.musicxml` or `.dorico` (do not URL-encode; reject `&`, `?`, `=`). |
| `File.CloseProject?OpenScoreID=<id>&Save=false` | Closes project without save dialog. |
| `Play.ApplyPlaybackTemplate?PlaybackTemplateID=playbacktemplate.fiddle&OpenScoreID=<id>` | Applies Fiddle's installed playback template to the open score with zero dialogs. |
| `Play.SetClickEndpoint?Endpoint=<N>` | Routes the Tempo track's metronome click to endpoint `N`. Verified live: `Endpoint=1024` routes to Fiddle Slot 1, Port 1, Channel 1, and Fiddle's `MetronomeHealthTracker` immediately transitions to `receiving`. |
| `Play.EnableClick?Set=true` / `Set=false` | Turns Dorico's metronome click on/off; reflected immediately in `status.clickEnabled`. |
| `Play.SetPlaybackOptions?Dictionary=<list>&OpenScoreID=<id>` | Changes per-project Playback Options live (even though the RC `getoptions`/`setoptions` messages only accept `kLayout`, `kEngraving`, `kNotation`). See format below. |
| `Play.SetPlayheadToFlowStart` | Moves playhead to start of the active flow. |
| `Play.StartOrStop?PlayFromLocation=kPlayhead` | Starts playback; `status.inPlayback` flips `true` → `false` at the end of the flow. |
| `Play.Stop` | Stops playback immediately. |

### Endpoint numbering (`Play.SetClickEndpoint`, `Play.SetEndpoint`)

Dorico encodes endpoint IDs as:

```text
Endpoint = SlotID * 1024 + flatChannelIndex
```

- `SlotID = 0` (`0..1023`): Dorico's built-in Beep/Click slot.
- `SlotID = 1` (`1024..2047`): First VST instrument slot (Fiddle when using Fiddle's playback template). `1024` = Port 1, Channel 1 (Fiddle's reserved metronome slot `flatIndex = 0`).
- `SlotID = 2` (`2048..3071`): Second VST slot, etc.

Caveat: If a user manually adds another VST ahead of Fiddle in Slot 1, Fiddle may be in a different slot; Dorico's RC API does not currently have a query that lists VST slot-to-plugin bindings, so verify with Fiddle's `MetronomeHealthTracker` or only assume `1024` when Fiddle is in Slot 1.

### `Play.SetPlaybackOptions` `Dictionary` syntax

Dorico expects its internal typed-list syntax with an escaped comma (`\,`), **not** URL-encoded XML:

```text
Play.SetPlaybackOptions?Dictionary=list: {string: "timingOptions.useMaximumDurationForStaccatoPlayingTechnique"}\, {string: "false"}&OpenScoreID=<id>
```

Verified live on `articulations.musicxml` (Dorico Pro 6.2.40):
- Setting `timingOptions.useMaximumDurationForStaccatoPlayingTechnique` to `"true"` caused Dorico to withhold `pt.staccato` on quarter notes (`9/11` notes passed; staccato quarters failed).
- Setting it back to `"false"` on the same open score immediately restored `pt.staccato` on every staccato quarter (`11/11` passed).

Option paths match `<section>.<key>` from `~/Library/Application Support/Steinberg/Dorico 6/playbackOptions.xml` (e.g. `timingOptions.*`, `dynamicsOptions.*`).

### Useful `status` keys & server queries

- **Status keys (subset of 80):** `hasScore`, `activeOpenScoreID`, `activatedForPlayback`, `inPlayback`, `isRecording`, `clickEnabled`, `cycleEnabled`, `fixedTempoMode`, `windowMode`, `canUndo`, `hasSelection`.
- **Server notifications:** `status` (deltas), `playbackconfigurationchanged` (`openScoreID`), `selectionchanged`, `optionschanged`, `librarychanged`.
- **Queries:** `getstatus`, `getappinfo`, `getcommands` (1,090 commands on 6.2.40), `getflows`, `getlayouts`, `getlibrarycollections` (50 collections, including `kExpressionMapCollection`, `kDrumKitNoteMapCollection`, `kInstrumentCollection`, `kPlayingTechniqueCollection`), `getlibraryentities`, `getoptions` (`kEngraving`, `kLayout`, `kNotation`).

---

## 4. Planning Guidance for Future Fiddle Features

When designing features that ask the user to perform repetitive steps in Dorico, check whether Dorico RC can automate or streamline them.

### High-value opportunities if `FiddleServer` adds an optional RC client

1. **One-click metronome click setup (`MetronomeWarning.svelte`):**
   - Detect `status.clickEnabled === false` even before playback starts, and offer one-click **Enable click** (`Play.EnableClick?Set=true`) and **Route click to Fiddle** (`Play.SetClickEndpoint?Endpoint=1024`).
2. **One-click template reapply (`TemplateStatusPill.svelte` / Chair Manager):**
   - Replace the manual *"Finish in Dorico → Play → Playback Template… → Fiddle → Apply and Close"* step after switching branches with `Play.ApplyPlaybackTemplate?PlaybackTemplateID=playbacktemplate.fiddle&OpenScoreID=<id>`.
3. **Transport-driven Print Audio (`PrintPanel.svelte`) & mixer transport:**
   - Offer **Arm & Play** / **Print Flow** directly from Fiddle (`Play.SetPlayheadToFlowStart`, `Play.StartOrStop`, `Play.Stop`) instead of requiring alt-tabbing to Dorico.
4. **Per-project playback options (staccato max duration & deterministic test setup):**
   - `Play.SetPlaybackOptions` can disable `timingOptions.useMaximumDurationForStaccatoPlayingTechnique` per project (relevant to the release reminder in `AGENTS.md`), and `tests/score/run_dorico.mjs` can optionally enforce deterministic timing/dynamics options per score without mutating the user's global `playbackOptions.xml`.

### Constraints & things RC cannot replace

- **Must always be opt-in / non-blocking:** First-time pairing pops a modal Dorico dialog (and abandoning it can wedge Dorico). Core Fiddle playback, mixing, and setup must keep working cleanly with RC disconnected or disabled, falling back to manual instructions.
- **Cannot skip restarting Dorico after installing new bridge maps:** Dorico only reads `DefaultLibraryAdditions/` at startup; `Play.ApplyPlaybackTemplate` will not load newly written `.doricolib` files until Dorico restarts.
- **Cannot replace VST3-based project identity:** RC reports only a transient integer `activeOpenScoreID` and flow names, not the `.dorico` file path on disk.
- **Not a realtime MIDI/audio bus:** RC is a UI/command WebSocket; realtime note streaming and audio remain in `FiddleNative`.
