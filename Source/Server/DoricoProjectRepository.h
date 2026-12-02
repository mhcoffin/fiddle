#pragma once

#include <functional>
#include <mutex>
#include <optional>
#include <sqlite3.h>
#include <string>
#include <vector>

namespace fiddle {

/// Persistent association between a Dorico project and Fiddle's version DAG.
struct DoricoProjectRecord {
  std::string projectId;
  std::string displayName;
  bool nameIsCustom = false;
  std::string filePath;
  std::string lastBranchId;
  std::string lastVersionId;
  std::string savedBranchName;
  /// Non-empty pendingBranchId indicates a queued move to apply on next open.
  /// Empty pendingVersionId means "current HEAD of pendingBranchId"; non-empty
  /// targets that exact version.
  std::string pendingBranchId;
  std::string pendingVersionId;
  std::string lastSeenAt;

  bool hasPendingMove() const { return !pendingBranchId.empty(); }
};

/// Input for correlating a connecting FiddleNative instance with the registry.
struct ProjectConnectionInput {
  std::string incomingProjectId;
  std::string activeFilePath;
  std::string activeDisplayName;
  /// True when activeFilePath came from a log activation that advanced since
  /// the previous connection (or a live same-session update). When false,
  /// activeFilePath may still refer to a previously active Dorico document and
  /// must not be used to populate or re-bind an unrelated project.
  bool pathIsFresh = true;
  /// True ONLY when activeFilePath came from a confirmed path change on the
  /// connected project's own Dorico document session (e.g. File.SaveAs).
  /// At connect time this is false so async log lag (another open score being
  /// logged before this plugin's document) can never fork or rename a known
  /// projectId; connect time only fills in a previously empty filePath.
  bool allowForkOrRename = false;
  std::function<bool(const std::string &path)> fileExists;
  std::function<std::string()> generateUuid;
};

/// Outcome of evaluating a project's queued pending move against the identity
/// announced by FiddleNative on connect or reconnect.
struct PendingMoveEvaluation {
  enum class Action {
    None,                   // Project has no pending move
    Apply,                  // Pending move should override the announced identity
    AlreadyOnTarget,        // Reconnect carrying the already-moved target (keep revert/banner, don't reload)
    SupersededByDescendant, // User already committed a descendant of the pending target in Fiddle; clear move
    StaleTarget             // Target branch/version no longer exists; clear move and fall through
  };
  Action action = Action::None;
  std::string targetBranchId;
  std::string targetVersionId;
};

/// Pure decision function for pending-move restore semantics (unit-tested in
/// DoricoProjectAssociationTest and invoked by MainComponent::restoreDoricoProject).
PendingMoveEvaluation evaluatePendingMove(
    const DoricoProjectRecord &record,
    const std::string &announcedBranchId,
    const std::string &announcedVersionId,
    const std::function<std::optional<std::pair<std::string, std::string>>(
        const std::string &branchId, const std::string &versionId)> &resolveTarget,
    const std::function<bool(const std::string &ancestorVersionId,
                             const std::string &descendantVersionId)> &isAncestor);

struct ProjectConnectionResolution {
  enum class Kind {
    MatchedExisting, // Existing projectId matched
    RenamedExisting, // Existing projectId, new path, old path gone on disk
    ForkedCopy,      // Existing projectId, new path, old path still exists (Save As)
    ReboundByPath,   // Empty incoming projectId, matched existing record by file_path
    CreatedNew       // Minted a fresh projectId
  };
  Kind kind = Kind::CreatedNew;
  DoricoProjectRecord record;
  std::string forkedFromName;
};

/// SQLite repository for the `dorico_projects` table.
/// Owned by FiddleDatabase; shares its sqlite3* handle and mutex.
class DoricoProjectRepository {
public:
  DoricoProjectRepository(sqlite3 *db, std::mutex &mutex);

  std::vector<DoricoProjectRecord> listAll() const;
  std::optional<DoricoProjectRecord> findById(const std::string &projectId) const;
  std::optional<DoricoProjectRecord> findByFilePath(const std::string &filePath) const;

  bool upsert(const DoricoProjectRecord &record);

  /// Resolve a connecting Dorico project (handling Save As forks, Finder
  /// renames, playback-template re-binds, and fresh UUID minting) and persist
  /// the resulting row.
  ProjectConnectionResolution resolveAndUpsertConnection(const ProjectConnectionInput &input);

  /// Update the saved version/branch recorded for a project and refresh
  /// last_seen_at. Optionally clears any pending move (e.g. after Dorico save).
  bool recordProjectState(const std::string &projectId,
                          const std::string &branchId,
                          const std::string &versionId,
                          const std::string &savedBranchName,
                          bool clearPending);

  /// Queue a pending branch/version move for one or more projects in a single
  /// transaction. Pass empty targetVersionId to target the branch HEAD on open.
  bool setPendingMove(const std::vector<std::string> &projectIds,
                      const std::string &targetBranchId,
                      const std::string &targetVersionId);

  bool clearPendingMove(const std::string &projectId);
  bool rename(const std::string &projectId, const std::string &newDisplayName);
  bool remove(const std::string &projectId);

  /// Keep pending overrides consistent after deleting a version (and possibly
  /// its auto-deleted branch).
  void handleVersionDeleted(const std::string &deletedVersionId,
                            const std::string &deletedBranchId);

  /// Projects whose last_version_id or pending_version_id references versionId.
  std::vector<DoricoProjectRecord>
  projectsReferencingVersion(const std::string &versionId) const;

private:
  static DoricoProjectRecord rowFromStatement(sqlite3_stmt *stmt);
  std::optional<DoricoProjectRecord> findByIdLocked(const std::string &projectId) const;
  std::optional<DoricoProjectRecord> findByFilePathLocked(const std::string &filePath) const;
  bool upsertLocked(const DoricoProjectRecord &record);

  sqlite3 *db_;
  std::mutex &mutex_;
};

} // namespace fiddle
