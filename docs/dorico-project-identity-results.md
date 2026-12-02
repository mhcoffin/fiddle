# Dorico project identity restoration

Dorico project state now records Fiddle's stable branch UUID and exact version
UUID alongside the legacy branch name. When the project is reopened,
FiddleServer resolves that identity in this order:

1. the exact saved version, selecting its owning branch;
2. the current head of the saved branch UUID if the version was removed;
3. the current head of the legacy branch name, only for older Dorico projects
   that recorded no IDs (a project with IDs never falls back to a branch that
   merely shares its name, such as a fresh database's unrelated "Main").

If none of those identities exists, Fiddle keeps the current branch and the
project keeps its own identity: config status and Dorico saves echo the
project's IDs back to the plug-in, and Fiddle's state isn't committed under
them, until the user chooses a setup: **Use current setup** in the restore
banner, checking out a branch or version, or creating a branch. Merges and
other History maintenance don't count as choosing. Unsaved Fiddle edits are saved as a version before Fiddle
switches to the project's setup; if they can't be saved, Fiddle doesn't switch
and offers **Load project setup** once the user has saved or undone them.

## Restore report

Each connection that loads or fails to load a project's setup produces a report
(`ProjectRestoreReport.h`) shown as a banner in the main window and returned by
`fiddle_get_status` as `projectRestore`: which setup loaded and by which route
(exact version, latest version of the branch, by branch name), or why not. The
banner also lists layers that can't play as saved: plug-ins not installed or
that failed to load, and Fiddle scripts not found. A plain exact restore shows
the banner only when there is such a problem, when something the project
depends on changed since it was saved (below), or when unsaved edits were
saved first.

When the project's own setup isn't loaded, the report also lists the user's
choices (`options`): use the current setup (or, after a failed switch, try
again), choose another branch or version, or leave the project linked to its
own setup, which matters when that setup may come back from a backup. Reconnecting to the version already loaded produces no report unless it
was reached by a fallback or something it depends on changed since it was
saved (a list the user dismissed stays dismissed across reconnects).

## What changed since the project was saved

A Fiddle version holds the project's setup, but its sound also depends on
things outside it: the Fiddle release, the audio sample rate, the installed
plug-ins and the Fiddle scripts (Lua files) its layers use. Every Fiddle save
and every Dorico save records these for the current version
(`ProjectEnvironment.h`, stored in the `settings` table as
`environment.<version ID>`). After an exact restore, Fiddle compares the record
with now and the restore banner, now an amber warning titled "This project may
sound different than when it was saved", lists what changed under "Since this
project was saved": a newer Fiddle, a different sample rate, a plug-in updated or
reinstalled (the bundle's own version, or its date, read from disk rather than
from the scan cache, which keeps neither), a script edited (only for versions
saved before Fiddle kept a copy of each script; a newer version plays its own
copy, `docs/lua-scripts.md`), or an effect plug-in no longer installed. A missing instrument or script is listed by the
banner's own check of the mixer instead. Saving the project in Dorico records
the current state and clears the list. A Fiddle save records a new version's
state; an unchanged save leaves the record alone. Versions saved before this
record existed have no list.

The record belongs to a Fiddle version, not a Dorico project: two Dorico
projects saved at the same version share it, so saving one of them with a new
setup clears the list for the other too.

## Playback template

Dorico's playback template is global, and Fiddle records what it last installed
(`installed-playback-template.json`). Each Dorico project also keeps its own
copy of the template it was applied with. After an exact restore, Fiddle knows
that copy: the chairs and pinned bridge maps of the version the project was
saved with (`templateLinesForVersion`). If the chairs still match it, and Fiddle
really installed that template at some point (the record keeps fingerprints of
every earlier install, since 2026-11-20), the Chairs window says the project
uses its own copy of an older template and needs no reinstall, instead of "out
of date" (`PlaybackTemplateRecord::Status::projectCopy`). A version saved
before its chairs were installed, such as a Dorico save right after adding a
chair, still counts as out of date.
Install stays available, since installing is how to make new projects use
these chairs. Any other version load, an unresolved project, or a disconnect
forgets the project's copy.

Branch checkout, branch creation, merges into the current branch, and explicit
Fiddle saves all publish the updated branch/version identity to the native VST3
plug-in. The plug-in appends the IDs to its previous length-prefixed state
format, so existing projects remain readable.

The native plug-in announces its saved identity when it connects to the server.
Repeated announcements for the already-loaded version are treated as no-ops;
this prevents a transient TCP reconnect from discarding unsaved mixer edits.

## Dorico project registry & branch/version reassignment

Each Dorico project also carries a persistent Fiddle-minted **`projectId`** UUID
appended as an optional fifth field in `ProjectIdentityState` (and exchanged via
`LoadConfigEvent`, `ConfigStatusEvent`, and `SaveConfigResponse`). Existing
2-field and 4-field `.dorico` files remain readable and receive a `projectId`
on their next connect/save.

`FiddleServer` tracks known Dorico projects in SQLite (`dorico_projects`,
`DoricoProjectRepository`) and correlates active `.dorico` paths with zero OS
permissions by incrementally tailing Dorico 6's `application.log`
(`DoricoLogTracker`):

- **Session-scoped & stale-log protection:** `DoricoLogTracker` tracks each
  Dorico document session ID (`Creating document session: N`) and a monotonic
  `activationSequence()` incremented on session creation, document activation,
  `Saving document: N to <path>`, and `Applying playback template`. At connect
  time, a known `projectId` is never forked or renamed from `application.log`
  (connect only fills in a missing path), empty `projectId` re-binding requires
  a fresh log event, and newly created untitled sessions never fall back to a
  different active document's path. While connected, live polling watches only
  the connected project's own `activeDoricoSessionId_`, so opening or focusing
  another reference score in Dorico never alters the connected project's ID or
  label.
- **Save As & Project Templates:** Dorico logs both regular saves and Save As
  via `Saving document: <N> to <path>` before invoking VST3 `getState()`. When
  a connected session saves to a new unowned path while the previous path still
  exists on disk, `handleDoricoSaveRequest` polls the log before replying and
  forks a fresh `projectId` for the copy (without inheriting pending moves
  meant for the original). For `File.SaveAsTemplate`, `SaveConfigResponse` sets
  `omit_project_id = true` so the template file writes an empty `projectId`
  while the live project keeps its ID in memory; and `File.New` sessions
  (including from `/Project Templates/`) always ignore the template path and
  mint a fresh `projectId`. (Note: duplicating a `.dorico` file externally in
  Finder while Dorico is closed preserves its embedded `projectId`.)
- **Playback template reapply:** A freshly created plug-in instance announces an
  empty `LoadConfigEvent`; when `DoricoLogTracker` records a fresh activation
  (`Applying playback template` or document open) matching an existing
  `file_path`, Fiddle re-binds that project's `projectId` instead of creating a
  duplicate.
- **Pending moves (overriding `.dorico`):** Moving one or more Dorico projects
  to a branch HEAD or exact version in Version History records
  `(pending_branch_id, pending_version_id)`. If a moved project is currently
  connected, Fiddle switches immediately; closed projects switch on next open,
  showing a `reassigned` restore banner (with **Keep original setup** if the
  previous version still exists, and an explicit template warning if the chairs
  or bridge maps differ from the project's saved copy). Pending moves stay
  queued until Dorico performs a real user save (`Saving document: <N> to <path>`),
  the user commits a descendant version in Fiddle, or the user cancels/switches
  manually — `File.AutoSave` and close-without-save `getState()` calls still
  receive valid identities for crash recovery, without clearing pending moves or
  overwriting `last_*` — and reconnecting with the already-moved target preserves
  the original revert identity rather than re-triggering or clobbering it.

Regression coverage includes identity codec compatibility, protobuf round
tripping, exact-version selection, branch-head fallback, legacy-name
fallback, log tracking, Save As vs. rename vs. re-bind resolution, and pending
move lifecycle. The manual acceptance sequence is:

1. select B2 in Fiddle;
2. save and close the Dorico project;
3. select B1 in Fiddle;
4. reopen the Dorico project and verify that Fiddle selects B2.
