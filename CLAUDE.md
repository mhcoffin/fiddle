# Fiddle Project — Agent Instructions

## UI testing

- **Live app:** the UI is a native macOS WKWebView with no CDP endpoint. Run
  JavaScript in it through the TCP bridge (main window port 9223, History 9224):
  `node .agent/skills/fiddle-webview-bridge/scripts/validate-webview.js "<JS>"`.
  See `.agent/skills/fiddle-webview-bridge/SKILL.md`.
- **Built-UI regression tests:** `Source/Server/ui/browser-tests/*.mjs` run with
  Playwright against the built `dist/`; see `docs/automated-testing.md`.

---

## Score tests

A run ID like `basic-rhythm-20261021-143200` names a score test run: use the
`score-test-run` skill (`.claude/skills/score-test-run/SKILL.md`). See
`tests/score/README.md`.

---

## Code review (every commit)

Every commit is reviewed by a different model before it lands on `main`:
when **Opus 5.5** is the top-level agent, **Gemini 4 Neon (high)** reviews its
commits; when **Neon** is the top-level agent, **Opus 5.5 (high)** reviews
them. After the build and tests pass, stage the commit's files explicitly, get
the staged diff reviewed, fix or rebut the findings, stamp it and commit:
`.claude/skills/commit-review/SKILL.md`. The git hook
`.githooks/prepare-commit-msg` refuses an agent's commit (Claude Code or
Antigravity) whose content doesn't match the stamp (your own terminal commits
pass).

---

## Build sequence

Always `pnpm build` **before** `cmake --build` when any `.svelte`/`.js` file changed.

Always make sure the build is complete and correct before notifying the user.

Full docs: `.agent/skills/build-all/SKILL.md`



---

## IPC patterns (C++ ↔ JS)

Full docs: `.agent/skills/fiddle-ipc/SKILL.md`
