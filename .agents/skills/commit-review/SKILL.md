---
name: commit-review
description: Get the staged diff reviewed by another model before every Fiddle commit (Opus 5.5 and GPT/Codex commits are reviewed by Gemini 4 Neon; Neon commits by Opus 5.5), handle its findings, and stamp the diff so the commit hook lets the commit through. Use before any git commit in this repo.
---

# Cross-model review before every commit

Every commit gets a review from a different model than the one that wrote it,
before it lands on `main`. The reviewer depends on which model is the
top-level agent making the commit:

| Top-level agent (author) | Reviewer | `delegate_task` target | Trailer |
| --- | --- | --- | --- |
| Claude Opus 5.5 | Gemini 4 Neon, high | `{providerInstanceId: "antigravity", model: "gemini-4-neon", options: {thinking_level: "high"}}` | `Reviewed-by: gemini-4-neon (high)` |
| Gemini 4 Neon | Claude Opus 5.5, high | `{providerInstanceId: "claudeAgent", model: "claude-opus-5-5", options: {effort: "high"}}` | `Reviewed-by: claude-opus-5-5 (high)` |
| GPT / Codex | Gemini 4 Neon, high | `{providerInstanceId: "antigravity", model: "gemini-4-neon", options: {thinking_level: "high"}}` | `Reviewed-by: gemini-4-neon (high)` |

If you are some other model, ask the user who should review. Don't substitute
a different reviewer, or skip the review, because the right one is
unavailable: tell the user.

The git hook `.githooks/prepare-commit-msg` refuses an agent's commit unless
what git is about to commit matches a passed-review stamp. It treats a shell
as an agent's when `CLAUDECODE=1` (Claude Code), `ANTIGRAVITY_AGENT=1`
(Antigravity), or `CODEX_THREAD_ID` / `CODEX_CI` (Codex) is set. It checks the
index actually being committed, so `commit -a` or a pathspec commit that picks
up unreviewed changes is refused, and `--no-verify` doesn't skip it. Commits
the user types in a terminal pass. A SessionStart hook in `.claude/settings.json`
sets `git config core.hooksPath .githooks`; on a fresh clone, run that once by
hand if commits aren't being checked.

Shared repo rules live in `AGENTS.md` (imported by `CLAUDE.md` via `@AGENTS.md`,
and surfaced to Neon in T3 Code via `.gemini/skills/fiddle-repo-rules/SKILL.md`
alongside this skill in `.agents/skills/`).

## Steps

1. **Build and test** as `AGENTS.md` says (`./fiddle.sh build` or `pnpm build`
   before `cmake --build` when UI files changed; `bash scripts/test.sh`). Review
   comes after green tests.
2. **Stage exactly this commit's files** with `git add <paths>`. Never
   `git add -A`: the repo has untracked scratch files. Check
   `git diff --cached --stat`. Later, commit with a plain `git commit` (no
   `-a`, no pathspecs) so the commit is exactly the reviewed index.
3. **Draft the commit message** first; the reviewer gets it as the statement of intent.
4. **Ask the reviewer from the table for the review** (brief below):
   - **In T3 Code** (`delegate_task` is available): call `delegate_task` with
     the reviewer's `target` from the table, `role: "review"`, `mode: "wait"`,
     `timeoutMs: 1800000`, and a title like `<Reviewer> review: <commit subject>`
     (e.g. `Neon review: …`, `Opus review: …`). Leave `isolation` at its
     default (shared checkout, never a worktree) and omit `runtimeMode`. If
     the wait times out, follow the task's `next` instead of starting a second
     review.
   - **Outside T3 Code**, when the reviewer is Opus: write the filled-in brief
     to `<scratch dir>/review-brief.md` and run Claude Code from the repo root
     with the brief on stdin. Don't pass the brief as a quoted argument, or the
     shell will expand its backticks. `dontAsk` denies anything not listed, so
     the reviewer can read the code and run these git commands but can't change
     anything:
     ```sh
     cd /Users/mhc/fiddle && env -u CLAUDECODE claude -p --model claude-opus-5-5 --effort high \
       --permission-mode dontAsk --tools "Read,Glob,Grep,Bash" \
       --allowedTools "Read,Glob,Grep,Bash(git diff:*),Bash(git status:*),Bash(git log:*),Bash(git show:*),Bash(git grep:*)" \
       < <scratch dir>/review-brief.md > <scratch dir>/opus-review.md
     ```
     then read the output file. (Keep the `:*` rule form, because
     `Bash(git diff *)` doesn't match.)
   - **Outside T3 Code**, when the reviewer is Neon: there is no tested
     command; ask the user how to reach Neon.
5. **Handle the findings.** Fix the valid ones. For any you think are wrong,
   write down why. Minor findings may be left if the reason is recorded.
6. **Re-check if the staged diff changed.** Start a *new* review (a new
   `delegate_task`, not a message to the old thread) with the original brief plus
   the previous findings, what you changed, and your objections. At most two
   re-checks; if the reviewer and you still disagree on a blocker or major
   finding, stop and ask the user.
7. **Stamp** once the latest review says `VERDICT: PASS`, or every remaining
   finding is minor or rebutted:
   `bash scripts/commit-review.sh stamp "<reviewer model> high: PASS; <n> fixed, <n> rebutted"`.
   Staging anything after this changes the hash and needs a new review.
8. **Commit**, adding the reviewer's `Reviewed-by:` trailer from the table
   above the author's `Co-Authored-By` line. Tell the user in one or two lines
   what the reviewer found and what you fixed or rebutted.

## Review brief

Fill in the angle-bracket parts.

```
Review one commit for Fiddle before it lands on main. Fiddle is a macOS
C++ audio host for Dorico (FiddleServer, CMake, VST3 hosting, realtime audio
engine) with a Svelte UI in a WKWebView. The repo is /Users/mhc/fiddle.

Review ONLY the staged diff: `git diff --cached` (`git diff --cached --stat`
for an overview). Read surrounding code as needed. You are a reviewer, not an
editor: do not modify, stage, unstage, stash or commit anything, and do not run
builds. Build and tests already passed: <what was run>.

Intent (draft commit message):
<commit message>

<For a re-check: previous findings, what changed, and objections.>

Look for: correctness bugs and regressions; realtime-audio and threading safety
(no locks, allocation or blocking I/O on the audio thread); C++ <-> JS IPC
mismatches; persistence, migration and undo/redo; Dorico bridge-map and
expression-map consistency; missing or weak tests; docs that the change makes
wrong. Skip style nits.

For each finding give: severity (blocker / major / minor), file:line, the
problem, a concrete failure scenario, and a suggested fix. End with exactly one
line: `VERDICT: PASS` (no blocker or major findings) or `VERDICT: CHANGES`.
```
