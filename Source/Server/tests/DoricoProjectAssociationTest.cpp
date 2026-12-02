#include "DoricoLogTracker.h"
#include "DoricoProjectRepository.h"
#include "ProjectRestoreReport.h"

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <mutex>
#include <set>
#include <sqlite3.h>
#include <string>

namespace {

int failures = 0;

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      std::cerr << "FAIL: " #cond << " at line " << __LINE__ << '\n';          \
      ++failures;                                                              \
    }                                                                          \
  } while (false)

struct TempDb {
  sqlite3 *db = nullptr;
  std::mutex mutex;
  std::unique_ptr<fiddle::DoricoProjectRepository> repo;

  TempDb() {
    CHECK(sqlite3_open(":memory:", &db) == SQLITE_OK);
    const char *sql = R"(
      CREATE TABLE dorico_projects (
        project_id          TEXT PRIMARY KEY,
        display_name        TEXT NOT NULL DEFAULT '',
        name_is_custom      INTEGER NOT NULL DEFAULT 0,
        file_path           TEXT NOT NULL DEFAULT '',
        last_branch_id      TEXT NOT NULL DEFAULT '',
        last_version_id     TEXT NOT NULL DEFAULT '',
        saved_branch_name   TEXT NOT NULL DEFAULT '',
        pending_branch_id   TEXT NOT NULL DEFAULT '',
        pending_version_id  TEXT NOT NULL DEFAULT '',
        last_seen_at        DATETIME DEFAULT CURRENT_TIMESTAMP
      );
      CREATE INDEX idx_dorico_projects_file_path ON dorico_projects(file_path);
    )";
    CHECK(sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK);
    repo = std::make_unique<fiddle::DoricoProjectRepository>(db, mutex);
  }

  ~TempDb() {
    repo.reset();
    if (db)
      sqlite3_close(db);
  }
};

void appendLines(const juce::File &file, const std::string &text) {
  std::ofstream out(file.getFullPathName().toStdString(),
                    std::ios::binary | std::ios::app);
  out << text;
}

void testDoricoLogTrackerIncrementalAndSwitch() {
  const auto tempDir =
      juce::File::getSpecialLocation(juce::File::tempDirectory)
          .getChildFile("fiddle-dorico-log-test-" + juce::Uuid().toString());
  CHECK(tempDir.createDirectory());
  const auto logFile = tempDir.getChildFile("application.log");

  fiddle::DoricoLogTracker tracker(logFile);
  CHECK(!tracker.poll());
  CHECK(!tracker.activeDocument().has_value());

  // Open first document, ignore AutoSave OCF session.
  appendLines(
      logFile,
      "2026-11-30 14:20:24.978 [info] ========== Opening file: /Users/mhc/Documents/Dorico Projects/clarinet-trio.dorico\n"
      "2026-11-30 14:20:25.073 [info] Create new OCF session 2 for /Users/mhc/Documents/Dorico Projects/clarinet-trio.dorico in /tmp/session/2\n"
      "2026-11-30 14:20:25.458 [info] Creating document session: 12\n"
      "2026-11-30 14:20:26.574 [info] ========== Activate Document changed -1 -> 12\n"
      "2026-11-30 14:25:26.574 [info] Create new OCF session 3 for /Users/mhc/Library/Application Support/Steinberg/Dorico 6/AutoSave/clarinet-trio.dorico in /tmp/session/3\n");

  CHECK(tracker.poll());
  auto doc = tracker.activeDocument();
  CHECK(doc.has_value());
  CHECK(doc->filePath == "/Users/mhc/Documents/Dorico Projects/clarinet-trio.dorico");
  CHECK(doc->displayName == "clarinet-trio");
  const uint64_t seqAfterFirstOpen = tracker.activationSequence();
  CHECK(seqAfterFirstOpen > 0);
  CHECK(!tracker.poll()); // No new lines -> no change.
  CHECK(tracker.activationSequence() == seqAfterFirstOpen);

  // Applying playback template advances activationSequence() without changing path.
  appendLines(
      logFile,
      "2026-11-30 14:26:00.000 [info] Applying playback template playbacktemplate.fiddle, (incremental)\n");
  CHECK(!tracker.poll()); // Active path unchanged
  CHECK(tracker.activationSequence() > seqAfterFirstOpen);

  // Open a second document (reference score) and switch back and forth.
  appendLines(
      logFile,
      "2026-11-30 14:30:00.000 [info] ========== Opening file: /Users/mhc/Documents/Dorico Projects/Beat test.dorico\n"
      "2026-11-30 14:30:01.000 [info] Creating document session: 13\n");
  CHECK(tracker.poll());
  // Before Activate Document changed fires, latestDocumentForConnect() already
  // prefers newly created session 13, while session 12 remains intact.
  auto connectDoc = tracker.latestDocumentForConnect();
  CHECK(connectDoc.has_value() && connectDoc->sessionId == 13 &&
        connectDoc->displayName == "Beat test");
  auto sess12 = tracker.documentForSession(12);
  CHECK(sess12.has_value() && sess12->displayName == "clarinet-trio");

  appendLines(
      logFile,
      "2026-11-30 14:30:02.000 [info] ========== Activate Document changed 12 -> 13\n");
  CHECK(tracker.poll());
  doc = tracker.activeDocument();
  CHECK(doc.has_value());
  CHECK(doc->sessionId == 13);
  CHECK(doc->filePath == "/Users/mhc/Documents/Dorico Projects/Beat test.dorico");
  CHECK(doc->displayName == "Beat test");
  // Session 12's path is unaffected when another document activates!
  sess12 = tracker.documentForSession(12);
  CHECK(sess12.has_value() &&
        sess12->filePath == "/Users/mhc/Documents/Dorico Projects/clarinet-trio.dorico");

  appendLines(
      logFile,
      "2026-11-30 14:31:00.000 [info] ========== Activate Document changed 13 -> 12\n");
  CHECK(tracker.poll());
  doc = tracker.activeDocument();
  CHECK(doc.has_value() && doc->sessionId == 12 &&
        doc->displayName == "clarinet-trio");

  // Real Dorico 6 Save / Save As line on session 12 updates session 12's path
  // and increments realSaveSequenceForSession(12) without touching session 13.
  const uint64_t saveSeqBefore = tracker.realSaveSequenceForSession(12);
  appendLines(
      logFile,
      "2026-11-30 14:31:30.000 [info] Executing command: File.Save\n"
      "2026-11-30 14:31:30.100 [info] Saving document: 12 to /Users/mhc/Documents/Dorico Projects/clarinet-trio-v2.dorico\n"
      "2026-11-30 14:31:30.105 [info] Create new OCF session 4 for /Users/mhc/Documents/Dorico Projects/clarinet-trio-v2.dorico in /tmp/session/4\n");
  CHECK(tracker.poll());
  sess12 = tracker.documentForSession(12);
  CHECK(sess12.has_value() &&
        sess12->filePath == "/Users/mhc/Documents/Dorico Projects/clarinet-trio-v2.dorico" &&
        !sess12->isNewFromTemplate);
  const uint64_t saveSeqAfterRealSave = tracker.realSaveSequenceForSession(12);
  CHECK(saveSeqAfterRealSave > saveSeqBefore);
  auto sess13 = tracker.documentForSession(13);
  CHECK(sess13.has_value() && sess13->displayName == "Beat test");

  // Real Dorico 6 File.AutoSave MUST NOT advance realSaveSequenceForSession(12)
  // and MUST set isAutoSaving() while active.
  appendLines(
      logFile,
      "2026-11-30 14:31:35.000 [info] Executing command: File.AutoSave\n"
      "2026-11-30 14:31:35.100 [info] Saving document session 12 to /tmp/session/4/supplementary_data/vstaudioengine/enginedata\n");
  (void)tracker.poll();
  CHECK(tracker.isAutoSaving());
  CHECK(tracker.realSaveSequenceForSession(12) == saveSeqAfterRealSave);
  appendLines(
      logFile,
      "2026-11-30 14:31:35.500 [info] notifyPostCommandExecute: File.AutoSave (500 ms)\n");
  (void)tracker.poll();
  CHECK(!tracker.isAutoSaving());

  // File.SaveAsTemplate bracketing sets/clears isSavingAsTemplate(), and also
  // auto-clears if a different Executing command arrives without notifyPostCommandExecute.
  CHECK(!tracker.isSavingAsTemplate());
  appendLines(
      logFile,
      "2026-11-30 14:31:40.000 [info] Executing command: File.SaveAsTemplate?Name=Quartet&Category=chamber&OpenScoreID=12\n");
  (void)tracker.poll();
  CHECK(tracker.isSavingAsTemplate());
  appendLines(
      logFile,
      "2026-11-30 14:31:41.000 [info] Executing command: Window.SwitchMode?WindowMode=kWriteMode\n");
  (void)tracker.poll();
  CHECK(!tracker.isSavingAsTemplate());

  // File.New (empty score) while session 12 is active: latestDocumentForConnect()
  // MUST return new session 14 with empty path and NEVER fall back to session 12!
  // After Activate Document changed 12 -> 14, isFreshlyCreatedDocument() clears
  // (so a known project A reconnecting does not get misidentified as new-from-template).
  appendLines(
      logFile,
      "2026-11-30 14:31:45.000 [info] Executing command: File.New\n"
      "2026-11-30 14:31:45.100 [info] Creating document session: 14\n");
  CHECK(tracker.poll());
  CHECK(tracker.isFreshlyCreatedDocument());
  auto newUntitled = tracker.latestDocumentForConnect();
  CHECK(newUntitled.has_value() && newUntitled->sessionId == 14 &&
        newUntitled->filePath.empty() && newUntitled->isNewFromTemplate);
  appendLines(
      logFile,
      "2026-11-30 14:31:45.500 [info] ========== Activate Document changed 12 -> 14\n");
  CHECK(tracker.poll());
  CHECK(!tracker.isFreshlyCreatedDocument());
  CHECK(tracker.openSessionCount() >= 2);

  // Close without save on session 14: Closing document session + Saving document session
  // does NOT advance realSaveSequenceForSession or totalRealSaveSequence.
  const uint64_t totalSavesBeforeClose = tracker.totalRealSaveSequence();
  appendLines(
      logFile,
      "2026-11-30 14:31:47.000 [info] Closing document session: 14\n"
      "2026-11-30 14:31:47.001 [info] Saving document session 14 to /tmp/session/14/enginedata\n");
  CHECK(tracker.poll());
  CHECK(tracker.realSaveSequenceForSession(14) == 0);
  CHECK(tracker.totalRealSaveSequence() == totalSavesBeforeClose);

  // Real Dorico 6 File.New from a user template logs Opening file under
  // /Project Templates/: tracker must ignore the template path and mark the
  // session isNewFromTemplate=true.
  appendLines(
      logFile,
      "2026-11-30 14:31:50.000 [info] Executing command: File.New?Template=String Quartet with Piano&BlobID=7\n"
      "2026-11-30 14:31:50.004 [info] ========== Opening file: /Users/mhc/Library/Application Support/Steinberg/Dorico 6/Project Templates/chamber/String Quartet with Piano.dorico\n"
      "2026-11-30 14:31:50.521 [info] Creating document session: 15\n");
  CHECK(tracker.poll());
  auto fromTemplate = tracker.latestDocumentForConnect();
  CHECK(fromTemplate.has_value() && fromTemplate->sessionId == 15 &&
        fromTemplate->filePath.empty() && fromTemplate->isNewFromTemplate);
  // First save of session 15 gives it its real project path and clears isNewFromTemplate.
  appendLines(
      logFile,
      "2026-11-30 14:31:55.000 [info] Saving document: 15 to /Users/mhc/Documents/Dorico Projects/Quartet Op 1.dorico\n");
  CHECK(tracker.poll());
  auto savedTemplateDoc = tracker.documentForSession(15);
  CHECK(savedTemplateDoc.has_value() &&
        savedTemplateDoc->filePath == "/Users/mhc/Documents/Dorico Projects/Quartet Op 1.dorico" &&
        !savedTemplateDoc->isNewFromTemplate);

  // Close active document -> no active document until another activates.
  appendLines(
      logFile,
      "2026-11-30 14:32:00.000 [info] Closing document session: 12\n");
  CHECK(tracker.poll());
  CHECK(!tracker.activeDocument().has_value());

  // Log truncation/rotation (Dorico restarted with a smaller file).
  {
    std::ofstream trunc(logFile.getFullPathName().toStdString(),
                        std::ios::binary | std::ios::trunc);
    trunc << "2026-12-01 09:00:00.000 [info] ========== Opening file: /Users/mhc/Scores/Symphony.dorico\n"
          << "2026-12-01 09:00:01.000 [info] Creating document session: 0\n"
          << "2026-12-01 09:00:02.000 [info] ========== Activate Document changed -1 -> 0\n";
  }
  CHECK(tracker.poll());
  doc = tracker.activeDocument();
  CHECK(doc.has_value());
  CHECK(doc->filePath == "/Users/mhc/Scores/Symphony.dorico");
  CHECK(doc->displayName == "Symphony");

  // Partial line buffered across polls.
  appendLines(logFile, "2026-12-01 09:05:00.000 [info] Closing docu");
  CHECK(!tracker.poll());
  CHECK(tracker.activeDocument().has_value());
  appendLines(logFile, "ment session: 0\n");
  CHECK(tracker.poll());
  CHECK(!tracker.activeDocument().has_value());

  tempDir.deleteRecursively();
}

void testRepositoryConnectionResolution() {
  TempDb fixture;
  auto &repo = *fixture.repo;

  std::set<std::string> diskFiles{
      "/scores/Cue01.dorico",
      "/scores/Cue01-copy.dorico",
  };
  int uuidCounter = 0;
  const auto nextUuid = [&]() {
    return "proj-uuid-" + std::to_string(++uuidCounter);
  };
  const auto existsOnDisk = [&](const std::string &p) {
    return diskFiles.count(p) > 0;
  };

  // 1. Fresh project without ID -> mints proj-uuid-1.
  auto res1 = repo.resolveAndUpsertConnection(
      {"", "/scores/Cue01.dorico", "Cue01", true, false, existsOnDisk, nextUuid});
  CHECK(res1.kind == fiddle::ProjectConnectionResolution::Kind::CreatedNew);
  CHECK(res1.record.projectId == "proj-uuid-1");
  CHECK(res1.record.displayName == "Cue01");

  // Queue a pending move on Cue01.
  CHECK(repo.setPendingMove({"proj-uuid-1"}, "branch-new", ""));
  auto rec = repo.findById("proj-uuid-1");
  CHECK(rec.has_value() && rec->pendingBranchId == "branch-new" &&
        rec->pendingVersionId.empty());

  // 2. Reapply playback template (empty incoming ID, fresh activation, same path) -> re-binds proj-uuid-1.
  auto resRebind = repo.resolveAndUpsertConnection(
      {"", "/scores/Cue01.dorico", "Cue01", true, false, existsOnDisk, nextUuid});
  CHECK(resRebind.kind == fiddle::ProjectConnectionResolution::Kind::ReboundByPath);
  CHECK(resRebind.record.projectId == "proj-uuid-1");
  CHECK(resRebind.record.pendingBranchId == "branch-new");

  // 2b. Stale log guard (Case B): empty incoming ID with pathIsFresh=false MUST NOT
  // hijack Cue01's record!
  auto resStaleEmpty = repo.resolveAndUpsertConnection(
      {"", "/scores/Cue01.dorico", "Cue01", false, false, existsOnDisk, nextUuid});
  CHECK(resStaleEmpty.kind == fiddle::ProjectConnectionResolution::Kind::CreatedNew);
  CHECK(resStaleEmpty.record.projectId == "proj-uuid-2");
  CHECK(resStaleEmpty.record.filePath.empty());
  CHECK(resStaleEmpty.record.pendingBranchId.empty());
  CHECK(repo.remove("proj-uuid-2"));

  // 2c. Connect-time guard (allowForkOrRename=false): known projectId connecting
  // while log shows an unrelated fresh non-Fiddle score X MUST NOT fork or lose
  // its pending move!
  auto resConnectUnrelated = repo.resolveAndUpsertConnection(
      {"proj-uuid-1", "/scores/ReferenceScoreX.dorico", "ReferenceScoreX", true,
       false, existsOnDisk, nextUuid});
  CHECK(resConnectUnrelated.kind ==
        fiddle::ProjectConnectionResolution::Kind::MatchedExisting);
  CHECK(resConnectUnrelated.record.projectId == "proj-uuid-1");
  CHECK(resConnectUnrelated.record.filePath == "/scores/Cue01.dorico");
  CHECK(resConnectUnrelated.record.pendingBranchId == "branch-new");

  // 3. Confirmed same-session Save As (allowForkOrRename=true): same projectId,
  // fresh unowned new path, original STILL exists -> forks!
  auto resFork = repo.resolveAndUpsertConnection(
      {"proj-uuid-1", "/scores/Cue01-copy.dorico", "Cue01-copy", true, true,
       existsOnDisk, nextUuid});
  CHECK(resFork.kind == fiddle::ProjectConnectionResolution::Kind::ForkedCopy);
  CHECK(resFork.record.projectId == "proj-uuid-3");
  CHECK(resFork.record.displayName == "Cue01-copy");
  CHECK(resFork.forkedFromName == "Cue01");
  // Fork must NOT inherit Cue01's pending move.
  CHECK(resFork.record.pendingBranchId.empty());

  // 3b. Stale log guard (Case A): known projectId with another existing project's
  // path MUST keep its own projectId even if allowForkOrRename=true!
  auto resStaleKnown = repo.resolveAndUpsertConnection(
      {"proj-uuid-3", "/scores/Cue01.dorico", "Cue01", true, true, existsOnDisk,
       nextUuid});
  CHECK(resStaleKnown.kind == fiddle::ProjectConnectionResolution::Kind::MatchedExisting);
  CHECK(resStaleKnown.record.projectId == "proj-uuid-3");
  CHECK(resStaleKnown.record.filePath == "/scores/Cue01-copy.dorico");
  CHECK(resStaleKnown.record.pendingBranchId.empty());

  // 4. Same-session rename/move: original path removed from disk -> keeps projectId & updates path.
  diskFiles.erase("/scores/Cue01.dorico");
  diskFiles.insert("/scores/Cue01-renamed.dorico");
  auto resRename = repo.resolveAndUpsertConnection(
      {"proj-uuid-1", "/scores/Cue01-renamed.dorico", "Cue01-renamed", true,
       true, existsOnDisk, nextUuid});
  CHECK(resRename.kind == fiddle::ProjectConnectionResolution::Kind::RenamedExisting);
  CHECK(resRename.record.projectId == "proj-uuid-1");
  CHECK(resRename.record.filePath == "/scores/Cue01-renamed.dorico");
  CHECK(resRename.record.displayName == "Cue01-renamed");
  CHECK(resRename.record.pendingBranchId == "branch-new");

  // 5. Custom name is preserved across subsequent reconnects/renames.
  CHECK(repo.rename("proj-uuid-1", "Act I Overture"));
  auto resCustom = repo.resolveAndUpsertConnection(
      {"proj-uuid-1", "/scores/Cue01-renamed.dorico", "Cue01-renamed", true,
       false, existsOnDisk, nextUuid});
  CHECK(resCustom.record.displayName == "Act I Overture");
  CHECK(resCustom.record.nameIsCustom);
}

void testPendingMoveEvaluationLifecycle() {
  fiddle::DoricoProjectRecord rec;
  rec.projectId = "p1";
  rec.lastBranchId = "b-orig";
  rec.lastVersionId = "v-orig";
  rec.savedBranchName = "Main";
  rec.pendingBranchId = "b-target";
  rec.pendingVersionId = "v-target";

  const auto resolveTarget =
      [](const std::string &b, const std::string &v)
          -> std::optional<std::pair<std::string, std::string>> {
    if (b == "b-target")
      return std::make_pair(b, v.empty() ? std::string("v-target-head") : v);
    return std::nullopt;
  };
  const auto isAncestor = [](const std::string &anc, const std::string &desc) {
    return anc == "v-target" && desc == "v-descendant";
  };

  // 1. First open announcing original saved identity -> Apply pending move.
  auto evalOpen = fiddle::evaluatePendingMove(rec, "b-orig", "v-orig",
                                              resolveTarget, isAncestor);
  CHECK(evalOpen.action == fiddle::PendingMoveEvaluation::Action::Apply);
  CHECK(evalOpen.targetBranchId == "b-target");
  CHECK(evalOpen.targetVersionId == "v-target");

  // 2. Reconnect before Dorico saves (plugin re-announces moved target) ->
  // AlreadyOnTarget (must NOT overwrite saved identity or revert target).
  auto evalReconnect = fiddle::evaluatePendingMove(rec, "b-target", "v-target",
                                                   resolveTarget, isAncestor);
  CHECK(evalReconnect.action ==
        fiddle::PendingMoveEvaluation::Action::AlreadyOnTarget);
  CHECK(evalReconnect.targetVersionId == "v-target");

  // 3. User edited & saved descendant v-descendant on an auto-branch in Fiddle,
  // then Fiddle restarted/reconnected before Dorico saved -> SupersededByDescendant
  // (must clear pending move and keep user's new work, NOT revert to v-target!).
  auto evalDescendant = fiddle::evaluatePendingMove(
      rec, "b-autofork", "v-descendant", resolveTarget, isAncestor);
  CHECK(evalDescendant.action ==
        fiddle::PendingMoveEvaluation::Action::SupersededByDescendant);

  // 4. Stale target (branch deleted) -> StaleTarget.
  rec.pendingBranchId = "b-deleted";
  auto evalStale = fiddle::evaluatePendingMove(rec, "b-orig", "v-orig",
                                               resolveTarget, isAncestor);
  CHECK(evalStale.action == fiddle::PendingMoveEvaluation::Action::StaleTarget);

  // 5. No pending move -> None.
  rec.pendingBranchId.clear();
  rec.pendingVersionId.clear();
  auto evalNone = fiddle::evaluatePendingMove(rec, "b-orig", "v-orig",
                                              resolveTarget, isAncestor);
  CHECK(evalNone.action == fiddle::PendingMoveEvaluation::Action::None);
}

void testPendingMoveAndVersionDelete() {
  TempDb fixture;
  auto &repo = *fixture.repo;

  fiddle::DoricoProjectRecord p1;
  p1.projectId = "p1";
  p1.displayName = "Cue 1";
  p1.lastBranchId = "b-main";
  p1.lastVersionId = "v1";
  fiddle::DoricoProjectRecord p2;
  p2.projectId = "p2";
  p2.displayName = "Cue 2";
  p2.lastBranchId = "b-main";
  p2.lastVersionId = "v1";
  CHECK(repo.upsert(p1));
  CHECK(repo.upsert(p2));

  CHECK(repo.projectsReferencingVersion("v1").size() == 2);

  // Batch move p1 and p2 to exact version v2 on b-new.
  CHECK(repo.setPendingMove({"p1", "p2"}, "b-new", "v2"));
  CHECK(repo.projectsReferencingVersion("v2").size() == 2);

  // Deleting v2 while b-new survives clears pending_version_id (falls back to b-new HEAD).
  repo.handleVersionDeleted("v2", "");
  auto afterDelVer = repo.findById("p1");
  CHECK(afterDelVer.has_value());
  CHECK(afterDelVer->pendingBranchId == "b-new");
  CHECK(afterDelVer->pendingVersionId.empty());

  // Deleting the auto-deleted branch clears pending_branch_id too.
  repo.handleVersionDeleted("v-other", "b-new");
  auto afterDelBranch = repo.findById("p1");
  CHECK(afterDelBranch.has_value());
  CHECK(afterDelBranch->pendingBranchId.empty());

  // recordProjectState with clearPending=true updates last_* and clears pending_*.
  CHECK(repo.setPendingMove({"p1"}, "b-strings", "v9"));
  CHECK(repo.recordProjectState("p1", "b-strings", "v9", "Strings", true));
  auto saved = repo.findById("p1");
  CHECK(saved.has_value());
  CHECK(saved->lastBranchId == "b-strings");
  CHECK(saved->lastVersionId == "v9");
  CHECK(saved->pendingBranchId.empty());
  CHECK(saved->pendingVersionId.empty());

  // Remove project.
  CHECK(repo.remove("p2"));
  CHECK(!repo.findById("p2").has_value());
  CHECK(repo.listAll().size() == 1);
}

void testReassignedRestoreReport() {
  fiddle::RestoreReportInput in;
  in.outcome = fiddle::RestoreOutcome::reassigned;
  in.projectName = "clarinet-trio";
  in.savedBranchName = "Main";
  in.branchName = "Strings v2";
  in.canRevertReassignment = true;

  const auto report = fiddle::buildRestoreReport(in);
  CHECK(report["kind"].toString() == "reassigned");
  CHECK(report["severity"].toString() == "info");
  CHECK(report["action"].toString() == "revertReassignment");
  CHECK(report["title"].toString().contains("Strings v2"));
  CHECK(report["message"].toString().contains("clarinet-trio"));
  CHECK(report["message"].toString().contains("Main"));
}

} // namespace

int main() {
  testDoricoLogTrackerIncrementalAndSwitch();
  testRepositoryConnectionResolution();
  testPendingMoveEvaluationLifecycle();
  testPendingMoveAndVersionDelete();
  testReassignedRestoreReport();
  std::cout << "DoricoProjectAssociationTest failed: " << failures << '\n';
  return failures == 0 ? 0 : 1;
}
