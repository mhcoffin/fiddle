---
trigger: always_on
---

# Review before every commit

Every commit to this repo is reviewed by a different model before it lands on
`main`. When you (Gemini 4 Neon) are the top-level agent, your commits are
reviewed by **Claude Opus 5.5 (high)**; when Opus 5.5 is the top-level agent,
Neon reviews its commits. Before any `git commit`, read and follow
`.claude/skills/commit-review/SKILL.md`. The git hook
`.githooks/prepare-commit-msg` refuses your commit (your shells set
`ANTIGRAVITY_AGENT=1`) unless the staged diff carries a passed-review stamp.
