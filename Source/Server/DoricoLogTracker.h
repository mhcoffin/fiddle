#pragma once

#include <cstdint>
#include <juce_core/juce_core.h>
#include <map>
#include <optional>
#include <string>

namespace fiddle {

/// Incrementally tails Dorico 6's `application.log` to track which Dorico
/// document is currently active (file path + display name), with zero OS
/// permissions and no Dorico Remote Control pairing dialog.
///
/// Message-thread only. All file I/O is incremental from the last read byte
/// offset and automatically resets on log rotation or truncation.
class DoricoLogTracker {
public:
  struct ActiveDocument {
    int sessionId = -1;
    std::string filePath;
    std::string displayName;
    /// True when this session was created by File.New (including from a user
    /// template under Project Templates/) and has not yet been saved to a real
    /// project file.
    bool isNewFromTemplate = false;
  };

  /// Default constructor points at `~/Library/Application Support/Steinberg/Dorico 6/application.log`.
  DoricoLogTracker();

  /// Explicit log file constructor (primarily for deterministic unit tests).
  explicit DoricoLogTracker(juce::File logFile);

  /// Read any newly appended lines from the log file and update tracked state.
  /// Returns true if any tracked session or active document state changed.
  bool poll();

  /// Process a single log line directly (used by poll() and unit tests).
  void processLine(const std::string &line);

  /// Currently active Dorico document, if a real file path is known for the
  /// active document session. Returns std::nullopt when no document is active
  /// or when the active document is an unsaved/untitled score with no path yet.
  std::optional<ActiveDocument> activeDocument() const;

  /// Session info for a specific Dorico document session ID, regardless of
  /// whether another window is currently focused (filePath may be empty for an
  /// untitled or new-from-template score until its first save).
  std::optional<ActiveDocument> documentForSession(int sessionId) const;

  /// Most recently created or activated document session (prefers a freshly
  /// created session before Dorico logs `Activate Document changed`, and never
  /// falls back to a different active document when the new session is untitled).
  std::optional<ActiveDocument> latestDocumentForConnect() const;

  /// True while Dorico is executing File.SaveAsTemplate (between Executing
  /// command and notifyPostCommandExecute or the next Executing command).
  bool isSavingAsTemplate() const { return savingAsTemplate_; }

  /// True while Dorico is executing File.AutoSave.
  bool isAutoSaving() const { return inAutoSave_; }

  /// True once the log file has been observed on disk at least once.
  bool hasLogFile() const { return hasInode_; }

  /// True when a new document session was just created and has not yet been
  /// activated (distinguishes a freshly opening score from an already-open
  /// active window).
  bool isFreshlyCreatedDocument() const { return lastCreatedDocId_.has_value(); }

  /// Number of currently open Dorico document sessions tracked in the log.
  std::size_t openSessionCount() const { return documentSessions_.size(); }

  /// Per-session monotonic counter incremented ONLY on real user saves
  /// (`Saving document: <N> to <path>`), never on AutoSave, SaveAsTemplate, or
  /// close-without-save. Returns 0 if the session is unknown or closed.
  uint64_t realSaveSequenceForSession(int sessionId) const;

  /// Global monotonic counter of real user saves across all sessions.
  uint64_t totalRealSaveSequence() const { return totalRealSaveSeq_; }

  /// Monotonically increasing counter incremented whenever Dorico creates or
  /// activates a document session, saves a document to a path, or reapplies a
  /// playback template.
  uint64_t activationSequence() const { return activationSeq_; }

  /// Reset all parsed state and rewind to offset 0.
  void reset();

  /// Derive a user-facing project label from a file path (filename stem).
  static std::string displayNameFromPath(const std::string &filePath);

  /// Default path to Dorico 6's application.log on macOS.
  static juce::File defaultLogFile();

private:
  struct SessionInfo {
    std::string filePath;
    bool isNewFromTemplate = false;
    uint64_t realSaveSeq = 0;
    bool operator==(const SessionInfo &other) const {
      return filePath == other.filePath &&
             isNewFromTemplate == other.isNewFromTemplate &&
             realSaveSeq == other.realSaveSeq;
    }
    bool operator!=(const SessionInfo &other) const { return !(*this == other); }
  };

  static bool isAutoSavePath(const std::string &path);
  static bool isTemplatePath(const std::string &path);
  void applyLine(const std::string &line);

  juce::File logFile_;
  int64_t lastOffset_ = 0;
  uint64_t lastInode_ = 0;
  bool hasInode_ = false;
  std::string partialLine_;

  std::string pendingOpenPath_;
  bool pendingNewFromTemplate_ = false;
  bool savingAsTemplate_ = false;
  bool inAutoSave_ = false;
  std::map<int, SessionInfo> documentSessions_;
  std::optional<int> activeDocId_;
  std::optional<int> lastCreatedDocId_;
  uint64_t activationSeq_ = 0;
  uint64_t totalRealSaveSeq_ = 0;
};

} // namespace fiddle
