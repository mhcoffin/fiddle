#include "DoricoLogTracker.h"

#include <cstdlib>
#include <fstream>
#include <sys/stat.h>

namespace fiddle {

namespace {

std::string trimWhitespace(std::string s) {
  while (!s.empty() &&
         (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' ||
          s.back() == '\t')) {
    s.pop_back();
  }
  std::size_t start = 0;
  while (start < s.size() && (s[start] == ' ' || s[start] == '\t'))
    ++start;
  if (start > 0)
    s.erase(0, start);
  return s;
}

bool parseLeadingInt(const std::string &text, int &out) {
  const std::string trimmed = trimWhitespace(text);
  if (trimmed.empty())
    return false;
  char *end = nullptr;
  const long val = std::strtol(trimmed.c_str(), &end, 10);
  if (end == trimmed.c_str())
    return false;
  out = static_cast<int>(val);
  return true;
}

} // namespace

juce::File DoricoLogTracker::defaultLogFile() {
  return juce::File::getSpecialLocation(juce::File::userHomeDirectory)
      .getChildFile(
          "Library/Application Support/Steinberg/Dorico 6/application.log");
}

DoricoLogTracker::DoricoLogTracker() : logFile_(defaultLogFile()) {}

DoricoLogTracker::DoricoLogTracker(juce::File logFile)
    : logFile_(std::move(logFile)) {}

void DoricoLogTracker::reset() {
  lastOffset_ = 0;
  lastInode_ = 0;
  hasInode_ = false;
  partialLine_.clear();
  pendingOpenPath_.clear();
  pendingNewFromTemplate_ = false;
  savingAsTemplate_ = false;
  inAutoSave_ = false;
  documentSessions_.clear();
  activeDocId_.reset();
  lastCreatedDocId_.reset();
}

std::string DoricoLogTracker::displayNameFromPath(const std::string &filePath) {
  if (filePath.empty())
    return {};
  const juce::File f(filePath);
  const juce::String stem = f.getFileNameWithoutExtension().trim();
  if (stem.isNotEmpty())
    return stem.toStdString();
  return f.getFileName().trim().toStdString();
}

bool DoricoLogTracker::isAutoSavePath(const std::string &path) {
  return path.find("/AutoSave/") != std::string::npos ||
         path.find("\\AutoSave\\") != std::string::npos;
}

bool DoricoLogTracker::isTemplatePath(const std::string &path) {
  return path.find("/Project Templates/") != std::string::npos ||
         path.find("\\Project Templates\\") != std::string::npos;
}

bool DoricoLogTracker::poll() {
  const auto beforeSessions = documentSessions_;
  const auto beforeActive = activeDocId_;
  const std::string pathStr = logFile_.getFullPathName().toStdString();

  struct stat st {};
  if (::stat(pathStr.c_str(), &st) != 0)
    return false;

  const uint64_t inode = static_cast<uint64_t>(st.st_ino);
  const int64_t fileSize = static_cast<int64_t>(st.st_size);

  // Log rotation or truncation (Dorico restarted and created a fresh log).
  if ((hasInode_ && inode != lastInode_) || fileSize < lastOffset_) {
    reset();
  }
  lastInode_ = inode;
  hasInode_ = true;

  if (fileSize == lastOffset_)
    return false;

  std::ifstream in(pathStr, std::ios::binary);
  if (!in.is_open())
    return false;

  in.seekg(static_cast<std::streamoff>(lastOffset_), std::ios::beg);
  if (!in)
    return false;

  std::string chunk(static_cast<std::size_t>(fileSize - lastOffset_), '\0');
  in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
  const std::streamsize got = in.gcount();
  if (got <= 0)
    return false;

  chunk.resize(static_cast<std::size_t>(got));
  lastOffset_ += static_cast<int64_t>(got);

  std::string combined;
  if (!partialLine_.empty()) {
    combined.reserve(partialLine_.size() + chunk.size());
    combined.append(partialLine_);
    combined.append(chunk);
    partialLine_.clear();
  } else {
    combined = std::move(chunk);
  }

  std::size_t pos = 0;
  while (pos < combined.size()) {
    const std::size_t nl = combined.find('\n', pos);
    if (nl == std::string::npos) {
      partialLine_ = combined.substr(pos);
      break;
    }
    applyLine(combined.substr(pos, nl - pos));
    pos = nl + 1;
  }

  return beforeSessions != documentSessions_ || beforeActive != activeDocId_;
}

void DoricoLogTracker::processLine(const std::string &line) { applyLine(line); }

void DoricoLogTracker::applyLine(const std::string &rawLine) {
  const std::string line = trimWhitespace(rawLine);
  if (line.empty())
    return;

  // 1. Track Executing command boundaries so SaveAsTemplate / AutoSave flags
  // can never get stuck on if a notifyPostCommandExecute line is skipped.
  if (line.find("Executing command: ") != std::string::npos) {
    savingAsTemplate_ =
        line.find("Executing command: File.SaveAsTemplate") != std::string::npos;
    inAutoSave_ =
        line.find("Executing command: File.AutoSave") != std::string::npos;
    if (line.find("Executing command: File.New") != std::string::npos) {
      pendingOpenPath_.clear();
      pendingNewFromTemplate_ = true;
    }
    return;
  }
  if (line.find("notifyPostCommandExecute: File.SaveAsTemplate") !=
      std::string::npos) {
    savingAsTemplate_ = false;
    return;
  }
  if (line.find("notifyPostCommandExecute: File.AutoSave") !=
      std::string::npos) {
    inAutoSave_ = false;
    return;
  }

  // 3. "========== Opening file: /path/to/project.dorico"
  // Note: File.New?Template=... logs Opening file for .../Project Templates/...;
  // ignore template paths and keep pendingNewFromTemplate_ set so the new
  // session never binds to a template file path.
  constexpr const char *kOpeningPrefix = "========== Opening file: ";
  if (const auto pos = line.find(kOpeningPrefix); pos != std::string::npos) {
    const std::string path = trimWhitespace(
        line.substr(pos + std::char_traits<char>::length(kOpeningPrefix)));
    if (path.empty() || isAutoSavePath(path))
      return;
    if (isTemplatePath(path) || pendingNewFromTemplate_) {
      pendingNewFromTemplate_ = true;
      pendingOpenPath_.clear();
    } else {
      pendingOpenPath_ = path;
      pendingNewFromTemplate_ = false;
    }
    return;
  }

  // 4. Real Dorico 6 save & Save As line (logged before VST3 getState; never
  // emitted by AutoSave, SaveAsTemplate, or Close without saving):
  //    "Saving document: <docId> to /path/to/project.dorico"
  constexpr const char *kSavingDoc = "Saving document: ";
  if (const auto pos = line.find(kSavingDoc); pos != std::string::npos) {
    pendingOpenPath_.clear();
    const std::string rest =
        line.substr(pos + std::char_traits<char>::length(kSavingDoc));
    const auto toPos = rest.find(" to ");
    int docId = -1;
    if (toPos != std::string::npos &&
        parseLeadingInt(rest.substr(0, toPos), docId) && docId >= 0) {
      const std::string path = trimWhitespace(rest.substr(toPos + 4));
      if (!path.empty() && !isAutoSavePath(path) && !isTemplatePath(path)) {
        auto &info = documentSessions_[docId];
        info.filePath = path;
        info.isNewFromTemplate = false;
        info.realSaveSeq = ++totalRealSaveSeq_;
        ++activationSeq_;
      }
    }
    return;
  }

  // 4b. Reapplying a playback template recreates VST3 instances inside the
  // currently active document session. Advance activationSeq_ so path re-bind
  // knows this log state is fresh for the reconnecting plugin.
  if (line.find("Applying playback template") != std::string::npos &&
      activeDocId_.has_value()) {
    ++activationSeq_;
    return;
  }

  // 5. "Creating document session: <docId>"
  constexpr const char *kCreatingSession = "Creating document session: ";
  if (const auto pos = line.find(kCreatingSession); pos != std::string::npos) {
    int docId = -1;
    if (parseLeadingInt(
            line.substr(pos + std::char_traits<char>::length(kCreatingSession)),
            docId) &&
        docId >= 0) {
      documentSessions_[docId] =
          SessionInfo{pendingOpenPath_, pendingNewFromTemplate_};
      pendingOpenPath_.clear();
      pendingNewFromTemplate_ = false;
      lastCreatedDocId_ = docId;
      ++activationSeq_;
    }
    return;
  }

  // 6. "========== Activate Document changed <oldId> -> <newId>"
  constexpr const char *kActivateDoc = "========== Activate Document changed ";
  if (const auto pos = line.find(kActivateDoc); pos != std::string::npos) {
    const auto arrow = line.find("->", pos);
    if (arrow != std::string::npos) {
      int newId = -1;
      if (parseLeadingInt(line.substr(arrow + 2), newId)) {
        if (newId >= 0) {
          activeDocId_ = newId;
          // If Dorico opened a document without logging "Creating document
          // session:" (older/variant log ordering), bind pending state here.
          if (documentSessions_.find(newId) == documentSessions_.end() &&
              (!pendingOpenPath_.empty() || pendingNewFromTemplate_)) {
            documentSessions_[newId] =
                SessionInfo{pendingOpenPath_, pendingNewFromTemplate_};
            pendingOpenPath_.clear();
            pendingNewFromTemplate_ = false;
          }
          if (lastCreatedDocId_ && *lastCreatedDocId_ == newId)
            lastCreatedDocId_.reset();
          ++activationSeq_;
        } else {
          activeDocId_.reset();
        }
      }
    }
    return;
  }

  // 7. "Closing document session: <docId>"
  constexpr const char *kClosingSession = "Closing document session: ";
  if (const auto pos = line.find(kClosingSession); pos != std::string::npos) {
    int docId = -1;
    if (parseLeadingInt(
            line.substr(pos + std::char_traits<char>::length(kClosingSession)),
            docId)) {
      documentSessions_.erase(docId);
      if (activeDocId_ && *activeDocId_ == docId)
        activeDocId_.reset();
      if (lastCreatedDocId_ && *lastCreatedDocId_ == docId)
        lastCreatedDocId_.reset();
    }
    return;
  }
}

uint64_t DoricoLogTracker::realSaveSequenceForSession(int sessionId) const {
  if (sessionId < 0)
    return 0;
  const auto it = documentSessions_.find(sessionId);
  if (it == documentSessions_.end())
    return 0;
  return it->second.realSaveSeq;
}

std::optional<DoricoLogTracker::ActiveDocument>
DoricoLogTracker::documentForSession(int sessionId) const {
  if (sessionId < 0)
    return std::nullopt;
  const auto it = documentSessions_.find(sessionId);
  if (it == documentSessions_.end())
    return std::nullopt;
  ActiveDocument doc;
  doc.sessionId = sessionId;
  doc.filePath = it->second.filePath;
  doc.displayName = displayNameFromPath(doc.filePath);
  doc.isNewFromTemplate = it->second.isNewFromTemplate;
  return doc;
}

std::optional<DoricoLogTracker::ActiveDocument>
DoricoLogTracker::activeDocument() const {
  if (!activeDocId_)
    return std::nullopt;
  auto doc = documentForSession(*activeDocId_);
  if (!doc || doc->filePath.empty())
    return std::nullopt;
  return doc;
}

std::optional<DoricoLogTracker::ActiveDocument>
DoricoLogTracker::latestDocumentForConnect() const {
  // If a brand-new session was just created (even an untitled or
  // new-from-template score with an empty path), return THAT session and
  // NEVER fall back to an earlier active document.
  if (lastCreatedDocId_)
    return documentForSession(*lastCreatedDocId_);
  if (activeDocId_)
    return documentForSession(*activeDocId_);
  return std::nullopt;
}

} // namespace fiddle
