# Fiddle Project — Agent Instructions

Fiddle is a macOS C++20 / JUCE 8 VST3 audio host (`FiddleServer`) and Dorico plugin (`FiddleNative`) with a Svelte UI in a WKWebView. `FiddleNative` sends multi-channel MIDI from Dorico to `FiddleServer`, which converts it to Note structures, processes them through Lua plugins (`Fiddles`), drives hosted VST3s, and mixes audio back to Dorico.

---

## Working on `main` (no branches, PRs, or worktrees)

Fiddle is a one-person project; GitHub is only a backup and multi-machine sync.

- Work and commit directly on `main`, and push `main` after a meaningful batch of commits or before switching machines.
- Do **not** create feature branches, pull requests, or git/T3 Code worktrees (omit `workspaceStrategy` and `isolation: "worktree"` in `t3_thread_launch`, `create_threads`, `delegate_task`), and do not wait on GitHub CI, unless explicitly asked. Local build and test results are what count.

---

## Code review (every commit)

Every commit is reviewed by a different model before it lands on `main`:

- **Claude Opus 5.5** top-level → **Gemini 4 Neon (high)** reviews
- **Gemini 4 Neon** top-level → **Claude Opus 5.5 (high)** reviews
- **GPT / Codex** top-level → **Gemini 4 Neon (high)** reviews

After the build and tests pass, stage the commit's files explicitly (`git add <paths>`, never `git add -A`), get the staged diff reviewed, fix or rebut findings, stamp it, and commit. Follow `.agents/skills/commit-review/SKILL.md`. The git hook `.githooks/prepare-commit-msg` refuses an agent's commit whose staged diff doesn't match the stamp (human terminal commits pass).

---

## Build, test, and restart

- **Build:** Run `./fiddle.sh build` from the repo root (canonical tree `build/release`; CMake rebuilds the Svelte UI via `pnpm` automatically). If invoking CMake directly after changing any `.svelte`/`.js` file, always run `pnpm build` **before** `cmake --build`.
- **Tests:** Run `bash scripts/test.sh` (it is not marked executable). Always verify the build and tests pass before notifying the user.
- **Restarting Fiddle:** Only restart when requested. Check `dirty` and `transportPlaying` first, then run `./fiddle.sh restart` (relaunches in the foreground under the user's AeroSpace tiling WM with `--relaunched` so saved window placements restore). Never use plain `open` or `./fiddle.sh open` to restart, and never install plugins or bump versions unasked.
- Full docs: `.agents/skills/build-all/SKILL.md`.

---

## C++, audio safety, and IPC

- **Verify APIs:** Never guess JUCE 8 classes or project headers — read the header first.
- **Realtime audio thread safety:** No locks, memory allocations, or blocking I/O on the audio thread. Validate buffer pointers and sample rates. WebView UI changes and C++ → UI notifications must never block audio processing.
- **IPC patterns (C++ ↔ JS):** Use the typed message bus (`dispatchCpp` / `onFromCpp` / `broadcastMessage`). Full docs: `.agents/skills/fiddle-ipc/SKILL.md`.

---

## UI and live-app testing

- **Live app:** The UI is a native macOS WKWebView with no CDP endpoint. Run JavaScript in it through the TCP bridge (main window port 9223, History 9224):
  `node .agents/skills/fiddle-webview-bridge/scripts/validate-webview.js "<JS>"`.
  See `.agents/skills/fiddle-webview-bridge/SKILL.md`.
- **Live Fiddle config is not precious:** Chairs, libraries, layers, and mixer setup in the running app are replaceable; agents may run live write tests freely without per-change confirmation. Still report what changed, and still follow the restart/plugin rules above.
- **Built-UI regression tests:** `Source/Server/ui/browser-tests/*.mjs` run with Playwright against built `dist/`; see `docs/automated-testing.md`.

---

## Score tests and Dorico notes

- **Score test runs:** A run ID like `basic-rhythm-20261021-143200` names a score test run: use `.agents/skills/score-test-run/SKILL.md` and `tests/score/README.md`.
- **Bridge map revisions:** When an already-installed Dorico bridge map (expression or percussion) changes, bump its revision/version (`...rN`). Dorico 6 only reads `DefaultLibraryAdditions/` at startup — after installing and restarting Dorico, confirm `Loading Extra Library` in `~/Library/Application Support/Steinberg/Dorico 6/application.log` before blaming a map.
- **Beat stress defaults:** Current built-in bridge maps (strings r6, woodwinds r4, brass r4, pitched percussion r3, unpitched percussion r5, fretted r2, keyboards r1) pin Dorico's four `dynamicsOptions.*BeatStressDelta` overrides to `0` (`BridgeMapDocument.cpp` accepts 0, 15 legacy, or 19 overrides). Fiddle applies beat stress itself (from Project Settings, layer expression-map overrides, or Lua `note.beat_stress`), which requires Dorico's metronome click routed to Fiddle port 1, channel 1 and enabled for playback; legacy 15-override maps leave beat stress in Dorico and receive no extra beat stress from Fiddle. Score tests record at the bridge decoder before Fiddle's beat stress runs.
- **Dorico Remote Control API:** Dorico 6 exposes a local WebSocket API (`ws://127.0.0.1:4560`, used by `tests/score/run_dorico.mjs`). Read `docs/dorico-remote-control.md` when planning Dorico-facing features or setup workflows — it documents live-verified commands (`Play.ApplyPlaybackTemplate`, `Play.SetClickEndpoint`, `Play.EnableClick`, `Play.SetPlaybackOptions`, transport, `File.Open`/`File.CloseProject`), protocol quirks, and what RC can and cannot replace (any in-app RC client must remain opt-in).
- **Release reminder (staccato max duration):** Dorico's *Maximum duration for staccato playback technique* cannot currently be overridden by an expression map, so bridge maps pin all durations to 100% and the user disables that option per project (note: `Play.SetPlaybackOptions` over Dorico RC can toggle `timingOptions.useMaximumDurationForStaccatoPlayingTechnique` per open score — see `docs/dorico-remote-control.md`). Before cutting a release for other users, remind the user to revisit this (check whether Dorico added an override, whether to handle it via opt-in RC, or whether Fiddle should enforce max staccato per layer).
