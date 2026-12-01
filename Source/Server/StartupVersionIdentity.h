#pragma once

#include "VersionTypes.h"
#include <functional>
#include <string>
#include <tuple>
#include <vector>

namespace fiddle {

struct StartupVersionIdentity {
  versioning::BranchId branchId;
  versioning::VersionId versionId;
  bool detached = false;
};

/// Resolve the active branch and version to use at startup from the remaining
/// branches and the last persisted session identity. Falls back to the saved
/// branch's head if the saved version is missing, or to the first branch if
/// the saved branch is empty or gone.
inline StartupVersionIdentity resolveStartupVersionIdentity(
    const std::vector<
        std::tuple<versioning::BranchId, std::string, versioning::VersionId>>
        &branches,
    const std::string &savedBranchId, const std::string &savedVersionId,
    const std::function<bool(const versioning::VersionId &)> &versionExists) {
  if (!savedBranchId.empty()) {
    for (const auto &[bid, name, headId] : branches) {
      if (bid != savedBranchId)
        continue;
      if (!savedVersionId.empty() && versionExists &&
          versionExists(savedVersionId)) {
        return {bid, savedVersionId, savedVersionId != headId};
      }
      return {bid, headId, false};
    }
  }
  if (!branches.empty()) {
    const auto &[bid, name, headId] = branches.front();
    return {bid, headId, false};
  }
  return {};
}

} // namespace fiddle
