#include "DoricoProjectRepository.h"

#include <juce_core/juce_core.h>

namespace fiddle {

namespace {

std::string columnText(sqlite3_stmt *stmt, int col) {
  const auto *text = reinterpret_cast<const char *>(sqlite3_column_text(stmt, col));
  return text ? std::string(text) : std::string();
}

void bindText(sqlite3_stmt *stmt, int index, const std::string &value) {
  sqlite3_bind_text(stmt, index, value.c_str(), static_cast<int>(value.size()),
                    SQLITE_TRANSIENT);
}

std::string defaultDisplayName(const std::string &activeDisplayName,
                               const std::string &activeFilePath) {
  if (!activeDisplayName.empty())
    return activeDisplayName;
  if (!activeFilePath.empty()) {
    const auto stem = juce::File(activeFilePath).getFileNameWithoutExtension().trim();
    if (stem.isNotEmpty())
      return stem.toStdString();
  }
  return "Untitled Dorico Project";
}

constexpr const char *kSelectColumns =
    "SELECT project_id, display_name, name_is_custom, file_path, "
    "last_branch_id, last_version_id, saved_branch_name, "
    "pending_branch_id, pending_version_id, last_seen_at "
    "FROM dorico_projects";

} // namespace

DoricoProjectRepository::DoricoProjectRepository(sqlite3 *db, std::mutex &mutex)
    : db_(db), mutex_(mutex) {}

DoricoProjectRecord DoricoProjectRepository::rowFromStatement(sqlite3_stmt *stmt) {
  DoricoProjectRecord rec;
  rec.projectId = columnText(stmt, 0);
  rec.displayName = columnText(stmt, 1);
  rec.nameIsCustom = sqlite3_column_int(stmt, 2) != 0;
  rec.filePath = columnText(stmt, 3);
  rec.lastBranchId = columnText(stmt, 4);
  rec.lastVersionId = columnText(stmt, 5);
  rec.savedBranchName = columnText(stmt, 6);
  rec.pendingBranchId = columnText(stmt, 7);
  rec.pendingVersionId = columnText(stmt, 8);
  rec.lastSeenAt = columnText(stmt, 9);
  return rec;
}

std::vector<DoricoProjectRecord> DoricoProjectRepository::listAll() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<DoricoProjectRecord> result;
  if (!db_)
    return result;

  const std::string sql = std::string(kSelectColumns) +
                          " ORDER BY last_seen_at DESC, display_name COLLATE NOCASE ASC";
  sqlite3_stmt *stmt = nullptr;
  if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK)
    return result;
  while (sqlite3_step(stmt) == SQLITE_ROW)
    result.push_back(rowFromStatement(stmt));
  sqlite3_finalize(stmt);
  return result;
}

std::optional<DoricoProjectRecord>
DoricoProjectRepository::findByIdLocked(const std::string &projectId) const {
  if (!db_ || projectId.empty())
    return std::nullopt;
  const std::string sql = std::string(kSelectColumns) + " WHERE project_id = ?";
  sqlite3_stmt *stmt = nullptr;
  if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK)
    return std::nullopt;
  bindText(stmt, 1, projectId);
  std::optional<DoricoProjectRecord> result;
  if (sqlite3_step(stmt) == SQLITE_ROW)
    result = rowFromStatement(stmt);
  sqlite3_finalize(stmt);
  return result;
}

std::optional<DoricoProjectRecord>
DoricoProjectRepository::findById(const std::string &projectId) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return findByIdLocked(projectId);
}

std::optional<DoricoProjectRecord>
DoricoProjectRepository::findByFilePathLocked(const std::string &filePath) const {
  if (!db_ || filePath.empty())
    return std::nullopt;
  const std::string sql =
      std::string(kSelectColumns) +
      " WHERE file_path = ? ORDER BY last_seen_at DESC LIMIT 1";
  sqlite3_stmt *stmt = nullptr;
  if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK)
    return std::nullopt;
  bindText(stmt, 1, filePath);
  std::optional<DoricoProjectRecord> result;
  if (sqlite3_step(stmt) == SQLITE_ROW)
    result = rowFromStatement(stmt);
  sqlite3_finalize(stmt);
  return result;
}

std::optional<DoricoProjectRecord>
DoricoProjectRepository::findByFilePath(const std::string &filePath) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return findByFilePathLocked(filePath);
}

bool DoricoProjectRepository::upsertLocked(const DoricoProjectRecord &record) {
  if (!db_ || record.projectId.empty())
    return false;
  const char *sql = R"(
    INSERT INTO dorico_projects (
      project_id, display_name, name_is_custom, file_path,
      last_branch_id, last_version_id, saved_branch_name,
      pending_branch_id, pending_version_id, last_seen_at
    ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, CURRENT_TIMESTAMP)
    ON CONFLICT(project_id) DO UPDATE SET
      display_name = excluded.display_name,
      name_is_custom = excluded.name_is_custom,
      file_path = excluded.file_path,
      last_branch_id = excluded.last_branch_id,
      last_version_id = excluded.last_version_id,
      saved_branch_name = excluded.saved_branch_name,
      pending_branch_id = excluded.pending_branch_id,
      pending_version_id = excluded.pending_version_id,
      last_seen_at = CURRENT_TIMESTAMP
  )";
  sqlite3_stmt *stmt = nullptr;
  if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
    return false;
  bindText(stmt, 1, record.projectId);
  bindText(stmt, 2, record.displayName);
  sqlite3_bind_int(stmt, 3, record.nameIsCustom ? 1 : 0);
  bindText(stmt, 4, record.filePath);
  bindText(stmt, 5, record.lastBranchId);
  bindText(stmt, 6, record.lastVersionId);
  bindText(stmt, 7, record.savedBranchName);
  bindText(stmt, 8, record.pendingBranchId);
  bindText(stmt, 9, record.pendingVersionId);
  const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
  sqlite3_finalize(stmt);
  return ok;
}

bool DoricoProjectRepository::upsert(const DoricoProjectRecord &record) {
  std::lock_guard<std::mutex> lock(mutex_);
  return upsertLocked(record);
}

ProjectConnectionResolution
DoricoProjectRepository::resolveAndUpsertConnection(
    const ProjectConnectionInput &input) {
  std::lock_guard<std::mutex> lock(mutex_);

  const auto fileExists = [&](const std::string &path) {
    if (path.empty())
      return false;
    if (input.fileExists)
      return input.fileExists(path);
    return juce::File(path).existsAsFile();
  };
  const auto newUuid = [&]() {
    if (input.generateUuid)
      return input.generateUuid();
    return juce::Uuid().toString().toStdString();
  };

  ProjectConnectionResolution out;

  // Case A: Plugin announced an existing projectId.
  if (!input.incomingProjectId.empty()) {
    if (auto existing = findByIdLocked(input.incomingProjectId)) {
      if (input.allowForkOrRename && input.pathIsFresh &&
          !input.activeFilePath.empty() && !existing->filePath.empty() &&
          input.activeFilePath != existing->filePath) {
        // Never re-link a known projectId onto a *different* existing project's
        // record: if another record already owns activeFilePath, keep existing.
        if (auto otherByPath = findByFilePathLocked(input.activeFilePath);
            otherByPath && otherByPath->projectId != existing->projectId) {
          upsertLocked(*existing);
          out.kind = ProjectConnectionResolution::Kind::MatchedExisting;
          out.record = findByIdLocked(existing->projectId).value_or(*existing);
          return out;
        }

        if (fileExists(existing->filePath)) {
          // Confirmed Save As on this project's own session while original file
          // still exists on disk → fork a fresh projectId without inheriting
          // pending moves intended for the original file.
          DoricoProjectRecord forked;
          forked.projectId = newUuid();
          forked.filePath = input.activeFilePath;
          forked.displayName =
              defaultDisplayName(input.activeDisplayName, input.activeFilePath);
          forked.nameIsCustom = false;
          upsertLocked(forked);
          out.kind = ProjectConnectionResolution::Kind::ForkedCopy;
          out.forkedFromName = existing->displayName;
          out.record = findByIdLocked(forked.projectId).value_or(forked);
          return out;
        }

        // Old path no longer exists on disk → moved/renamed file.
        existing->filePath = input.activeFilePath;
        if (!existing->nameIsCustom) {
          existing->displayName =
              defaultDisplayName(input.activeDisplayName, input.activeFilePath);
        }
        upsertLocked(*existing);
        out.kind = ProjectConnectionResolution::Kind::RenamedExisting;
        out.record = findByIdLocked(existing->projectId).value_or(*existing);
        return out;
      }

      // Same path, or previously had no path and now we learned a fresh unowned one.
      if (input.pathIsFresh && !input.activeFilePath.empty() &&
          existing->filePath.empty()) {
        if (!findByFilePathLocked(input.activeFilePath)) {
          existing->filePath = input.activeFilePath;
          if (!existing->nameIsCustom) {
            existing->displayName =
                defaultDisplayName(input.activeDisplayName, input.activeFilePath);
          }
        }
      } else if (input.pathIsFresh && !existing->nameIsCustom &&
                 existing->filePath == input.activeFilePath &&
                 (!input.activeDisplayName.empty() ||
                  !input.activeFilePath.empty())) {
        existing->displayName =
            defaultDisplayName(input.activeDisplayName, input.activeFilePath);
      }
      upsertLocked(*existing);
      out.kind = ProjectConnectionResolution::Kind::MatchedExisting;
      out.record = findByIdLocked(existing->projectId).value_or(*existing);
      return out;
    }

    // Incoming projectId is unknown to this database (e.g. from another Mac).
    DoricoProjectRecord rec;
    rec.projectId = input.incomingProjectId;
    if (input.pathIsFresh && !input.activeFilePath.empty() &&
        !findByFilePathLocked(input.activeFilePath)) {
      rec.filePath = input.activeFilePath;
      rec.displayName =
          defaultDisplayName(input.activeDisplayName, input.activeFilePath);
    } else {
      rec.displayName = "Untitled Dorico Project";
    }
    upsertLocked(rec);
    out.kind = ProjectConnectionResolution::Kind::CreatedNew;
    out.record = findByIdLocked(rec.projectId).value_or(rec);
    return out;
  }

  // Case B: Empty incoming projectId (new project, pre-ID .dorico file, or
  // freshly recreated plugin after reapplying a playback template).
  // Only bind/populate from activeFilePath when the log activation is fresh so
  // a stale log from a previously open document cannot hijack a new project.
  if (input.pathIsFresh && !input.activeFilePath.empty()) {
    if (auto byPath = findByFilePathLocked(input.activeFilePath)) {
      if (!byPath->nameIsCustom) {
        byPath->displayName =
            defaultDisplayName(input.activeDisplayName, input.activeFilePath);
      }
      upsertLocked(*byPath);
      out.kind = ProjectConnectionResolution::Kind::ReboundByPath;
      out.record = findByIdLocked(byPath->projectId).value_or(*byPath);
      return out;
    }
  }

  DoricoProjectRecord fresh;
  fresh.projectId = newUuid();
  if (input.pathIsFresh) {
    fresh.filePath = input.activeFilePath;
    fresh.displayName =
        defaultDisplayName(input.activeDisplayName, input.activeFilePath);
  } else {
    fresh.displayName = "Untitled Dorico Project";
  }
  upsertLocked(fresh);
  out.kind = ProjectConnectionResolution::Kind::CreatedNew;
  out.record = findByIdLocked(fresh.projectId).value_or(fresh);
  return out;
}

PendingMoveEvaluation evaluatePendingMove(
    const DoricoProjectRecord &record,
    const std::string &announcedBranchId,
    const std::string &announcedVersionId,
    const std::function<std::optional<std::pair<std::string, std::string>>(
        const std::string &branchId, const std::string &versionId)> &resolveTarget,
    const std::function<bool(const std::string &ancestorVersionId,
                             const std::string &descendantVersionId)> &isAncestor) {
  PendingMoveEvaluation out;
  if (!record.hasPendingMove())
    return out;

  const auto resolved =
      resolveTarget ? resolveTarget(record.pendingBranchId, record.pendingVersionId)
                    : std::nullopt;
  if (!resolved) {
    out.action = PendingMoveEvaluation::Action::StaleTarget;
    return out;
  }

  out.targetBranchId = resolved->first;
  out.targetVersionId = resolved->second;

  if (!announcedVersionId.empty()) {
    if (announcedVersionId == out.targetVersionId &&
        (announcedBranchId.empty() || announcedBranchId == out.targetBranchId)) {
      // FiddleNative is re-announcing the already-moved target (e.g. TCP
      // reconnect or Fiddle restart before Dorico saved).
      out.action = PendingMoveEvaluation::Action::AlreadyOnTarget;
      return out;
    }
    // User already edited and saved a new version descending from the moved
    // target (e.g. auto-branched from a detached version or advanced the branch).
    if (isAncestor && isAncestor(out.targetVersionId, announcedVersionId)) {
      out.action = PendingMoveEvaluation::Action::SupersededByDescendant;
      return out;
    }
  }

  out.action = PendingMoveEvaluation::Action::Apply;
  return out;
}

bool DoricoProjectRepository::recordProjectState(
    const std::string &projectId, const std::string &branchId,
    const std::string &versionId, const std::string &savedBranchName,
    bool clearPending) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!db_ || projectId.empty())
    return false;

  const char *sql = clearPending
                        ? R"(
      UPDATE dorico_projects
      SET last_branch_id = ?,
          last_version_id = ?,
          saved_branch_name = ?,
          pending_branch_id = '',
          pending_version_id = '',
          last_seen_at = CURRENT_TIMESTAMP
      WHERE project_id = ?
    )"
                        : R"(
      UPDATE dorico_projects
      SET last_branch_id = ?,
          last_version_id = ?,
          saved_branch_name = ?,
          last_seen_at = CURRENT_TIMESTAMP
      WHERE project_id = ?
    )";
  sqlite3_stmt *stmt = nullptr;
  if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
    return false;
  bindText(stmt, 1, branchId);
  bindText(stmt, 2, versionId);
  bindText(stmt, 3, savedBranchName);
  bindText(stmt, 4, projectId);
  const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
  sqlite3_finalize(stmt);
  return ok;
}

bool DoricoProjectRepository::setPendingMove(
    const std::vector<std::string> &projectIds,
    const std::string &targetBranchId, const std::string &targetVersionId) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!db_ || targetBranchId.empty())
    return false;
  if (projectIds.empty())
    return true;

  sqlite3_exec(db_, "SAVEPOINT dorico_pending_move", nullptr, nullptr, nullptr);
  const char *sql = R"(
    UPDATE dorico_projects
    SET pending_branch_id = ?, pending_version_id = ?
    WHERE project_id = ?
  )";
  sqlite3_stmt *stmt = nullptr;
  if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
    sqlite3_exec(db_, "ROLLBACK TO SAVEPOINT dorico_pending_move; RELEASE SAVEPOINT dorico_pending_move",
                 nullptr, nullptr, nullptr);
    return false;
  }

  bool ok = true;
  for (const auto &id : projectIds) {
    if (id.empty())
      continue;
    sqlite3_reset(stmt);
    sqlite3_clear_bindings(stmt);
    bindText(stmt, 1, targetBranchId);
    bindText(stmt, 2, targetVersionId);
    bindText(stmt, 3, id);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
      ok = false;
      break;
    }
  }
  sqlite3_finalize(stmt);

  if (ok) {
    sqlite3_exec(db_, "RELEASE SAVEPOINT dorico_pending_move", nullptr, nullptr, nullptr);
  } else {
    sqlite3_exec(db_, "ROLLBACK TO SAVEPOINT dorico_pending_move; RELEASE SAVEPOINT dorico_pending_move",
                 nullptr, nullptr, nullptr);
  }
  return ok;
}

bool DoricoProjectRepository::clearPendingMove(const std::string &projectId) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!db_ || projectId.empty())
    return false;
  const char *sql =
      "UPDATE dorico_projects SET pending_branch_id = '', pending_version_id = '' "
      "WHERE project_id = ?";
  sqlite3_stmt *stmt = nullptr;
  if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
    return false;
  bindText(stmt, 1, projectId);
  const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
  sqlite3_finalize(stmt);
  return ok;
}

bool DoricoProjectRepository::rename(const std::string &projectId,
                                     const std::string &newDisplayName) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!db_ || projectId.empty() || newDisplayName.empty())
    return false;
  const char *sql =
      "UPDATE dorico_projects SET display_name = ?, name_is_custom = 1 "
      "WHERE project_id = ?";
  sqlite3_stmt *stmt = nullptr;
  if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
    return false;
  bindText(stmt, 1, newDisplayName);
  bindText(stmt, 2, projectId);
  const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
  sqlite3_finalize(stmt);
  return ok;
}

bool DoricoProjectRepository::remove(const std::string &projectId) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!db_ || projectId.empty())
    return false;
  const char *sql = "DELETE FROM dorico_projects WHERE project_id = ?";
  sqlite3_stmt *stmt = nullptr;
  if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
    return false;
  bindText(stmt, 1, projectId);
  const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
  sqlite3_finalize(stmt);
  return ok;
}

void DoricoProjectRepository::handleVersionDeleted(
    const std::string &deletedVersionId, const std::string &deletedBranchId) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!db_)
    return;

  if (!deletedBranchId.empty()) {
    const char *sql =
        "UPDATE dorico_projects SET pending_branch_id = '', pending_version_id = '' "
        "WHERE pending_branch_id = ?";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) == SQLITE_OK) {
      bindText(stmt, 1, deletedBranchId);
      sqlite3_step(stmt);
      sqlite3_finalize(stmt);
    }
  }

  if (!deletedVersionId.empty()) {
    // If the owning branch survived, fall back to that branch's HEAD by clearing
    // only pending_version_id.
    const char *sql =
        "UPDATE dorico_projects SET pending_version_id = '' "
        "WHERE pending_version_id = ?";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) == SQLITE_OK) {
      bindText(stmt, 1, deletedVersionId);
      sqlite3_step(stmt);
      sqlite3_finalize(stmt);
    }
  }
}

std::vector<DoricoProjectRecord>
DoricoProjectRepository::projectsReferencingVersion(
    const std::string &versionId) const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<DoricoProjectRecord> result;
  if (!db_ || versionId.empty())
    return result;

  const std::string sql =
      std::string(kSelectColumns) +
      " WHERE last_version_id = ? OR pending_version_id = ? "
      "ORDER BY display_name COLLATE NOCASE ASC";
  sqlite3_stmt *stmt = nullptr;
  if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK)
    return result;
  bindText(stmt, 1, versionId);
  bindText(stmt, 2, versionId);
  while (sqlite3_step(stmt) == SQLITE_ROW)
    result.push_back(rowFromStatement(stmt));
  sqlite3_finalize(stmt);
  return result;
}

} // namespace fiddle
