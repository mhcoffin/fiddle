#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <functional>
#include <iostream>
#include <chrono>
#include <mutex>

namespace fiddle {

/**
 * Derives tempo (BPM) and time signature from Dorico's built-in metronome
 * click, which is routed to FiddleNative on a reserved MIDI channel.
 *
 * Dorico sends note 83 on the downbeat and note 79 on other beats (at least
 * in 4/4 time).  On every beat after the first, we compute instantaneous
 * BPM = round(60 / deltaSeconds).  A tempo-change marker is emitted only
 * when the rounded BPM differs from the previous one.
 *
 * All public accessors are safe to call from any thread.
 */
class MetronomeTempoTracker {
public:
  /// Note numbers that Dorico uses for the metronome click.
  int downbeatNote = 83;
  int otherBeatNote = 79;

  /// Callback fired (on the caller's thread) when the rounded BPM changes.
  /// Parameters: bpm, timeSigNumerator, timeSigDenominator, samplePosition
  std::function<void(double bpm, int tsNum, int tsDen, uint64_t samplePos)>
      onTempoChanged;

  // ── Beat history record ───────────────────────────────────────────────────

  struct BeatRecord {
    uint64_t samplePosition = 0;
    int noteNumber = 0;       // 83 (downbeat), 79 (beat), 71 (weak), etc.
  };

  // ── Prominence constants ──────────────────────────────────────────────────
  // Lower value = higher prominence.  Future subdivision levels can be
  // inserted above kOffBeat without changing existing logic.

  static constexpr int kProminenceStrong  = 0;  // downbeat (note 83)
  static constexpr int kProminenceMedium  = 1;  // beat (note 79)
  static constexpr int kProminenceWeak    = 2;  // subdivision (note 71, etc.)
  static constexpr int kProminenceOffBeat = 3;  // not near any click

  /// Snap tolerance bounds in seconds. A note whose start_sample falls within
  /// ±beatSnapSamples() of a beat is assigned that beat's prominence.
  /// Capped at 25 ms (and 15% of a beat at fast tempos, floor 5 ms) so fast
  /// subdivisions are not misclassified as on-beat while humanized notes still
  /// snap reliably across sample rates.
  static constexpr double kMaxBeatSnapSec = 0.025;
  static constexpr double kMinBeatSnapSec = 0.005;
  static constexpr double kBeatSnapFraction = 0.15;
  static constexpr double kMinBeatIntervalSec = 0.050;

  /// Current snap window in samples for the configured sample rate and tempo.
  uint64_t beatSnapSamples() const {
    const double sr = sampleRate_.load(std::memory_order_relaxed);
    double snapSec = kMaxBeatSnapSec;
    const double bpm = currentBpm_.load(std::memory_order_relaxed);
    if (bpm > 0.0) {
      const double beatSec = 60.0 / bpm;
      snapSec = std::clamp(beatSec * kBeatSnapFraction, kMinBeatSnapSec, kMaxBeatSnapSec);
    }
    return static_cast<uint64_t>(std::llround(snapSec * sr));
  }

  // ── Feed data ────────────────────────────────────────────────────────────

  /**
   * Call this for every noteOn on the reserved metronome channel.
   * @param noteNumber  MIDI note number (83 = downbeat, 79 = other beat)
   * @param samplePos   Absolute sample position (host_sample_position)
   */
  void onBeat(int noteNumber, uint64_t samplePos) {
    bool isDownbeat = (noteNumber == downbeatNote);
    const double sr = sampleRate_.load(std::memory_order_relaxed);
    const uint64_t minBeatSamples =
        static_cast<uint64_t>(std::llround(kMinBeatIntervalSec * sr));

    // Reject events that are too close together (< 50 ms at sampleRate_).
    if (prevBeatSample_ > 0 && samplePos <= prevBeatSample_) return;
    if (prevBeatSample_ > 0 && (samplePos - prevBeatSample_) < minBeatSamples)
      return;

    ++beatCount_;

    // ── Record beat in history ring buffer ──────────────────────────────
    {
      beatHistory_[beatHistoryHead_] = { samplePos, noteNumber };
      beatHistoryHead_ = (beatHistoryHead_ + 1) % kBeatHistorySize;
      if (beatHistoryCount_ < kBeatHistorySize)
        ++beatHistoryCount_;
    }

    // Track downbeats for time signature detection
    if (isDownbeat) {
      if (lastDownbeatBeatNum_ > 0) {
        int beatsInBar =
            static_cast<int>(beatCount_ - lastDownbeatBeatNum_);
        if (beatsInBar >= 1 && beatsInBar <= 32) {
          currentTsNum_.store(beatsInBar, std::memory_order_relaxed);
        }
      }
      lastDownbeatBeatNum_ = beatCount_;
    }

    // Need a previous beat to compute BPM
    if (prevBeatSample_ > 0) {
      uint64_t delta = samplePos - prevBeatSample_;
      double deltaSec = static_cast<double>(delta) / sr;
      double instantBpm = 60.0 / deltaSec;
      int roundedBpm = static_cast<int>(std::round(instantBpm));

      // Update the live BPM
      currentBpm_.store(instantBpm, std::memory_order_relaxed);

      // Skip the first interval after reset.  Dorico frequently
      // shortens the initial beat on playback start, producing a
      // spurious BPM that would override the host's transport tempo.
      // Record the rounded value for deduplication but don't emit.
      if (beatCount_ == 2) {
        lastEmittedRoundedBpm_ = roundedBpm;
      }
      // Emit a tempo change only when the rounded BPM differs
      else if (roundedBpm != lastEmittedRoundedBpm_) {
        lastEmittedRoundedBpm_ = roundedBpm;

        int tsNum = currentTsNum_.load(std::memory_order_relaxed);
        int tsDen = currentTsDen_.load(std::memory_order_relaxed);

        if (onTempoChanged) {
          // Place the marker at the START of this interval
          // (i.e., the previous beat's position).
          onTempoChanged(static_cast<double>(roundedBpm),
                         tsNum, tsDen, prevBeatSample_);
        }
      }
    }

    prevBeatSample_ = samplePos;

    // Track last beat time for hasRecentBeats()
    lastBeatTimeMs_.store(
        static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count()),
        std::memory_order_relaxed);
  }

  // ── Queries ──────────────────────────────────────────────────────────────

  /// Current computed BPM (0 if not yet determined).
  double getCurrentBpm() const {
    return currentBpm_.load(std::memory_order_relaxed);
  }

  /// Current time signature numerator (e.g. 4 for 4/4).
  int getTimeSigNumerator() const {
    return currentTsNum_.load(std::memory_order_relaxed);
  }

  /// Current time signature denominator (user-configurable, default 4).
  int getTimeSigDenominator() const {
    return currentTsDen_.load(std::memory_order_relaxed);
  }

  /// Set the denominator (not derivable from click alone).
  void setTimeSigDenominator(int den) {
    if (den > 0)
      currentTsDen_.store(den, std::memory_order_relaxed);
  }

  /// True if a beat was received within the last N milliseconds.
  bool hasRecentBeats(uint64_t thresholdMs = 3000) const {
    auto nowMs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    uint64_t lastMs = lastBeatTimeMs_.load(std::memory_order_relaxed);
    return lastMs > 0 && (nowMs - lastMs) < thresholdMs;
  }

  /// Total beats received (monotonically increasing).
  uint64_t getBeatCount() const { return beatCount_; }

  /// Set the sample rate for BPM and snap-window computation (default 44100).
  void setSampleRate(double sr) {
    if (sr > 0.0)
      sampleRate_.store(sr, std::memory_order_relaxed);
  }

  /// Reset all state (e.g. on transport stop).
  void reset() {
    beatCount_ = 0;
    prevBeatSample_ = 0;
    lastEmittedRoundedBpm_ = 0;
    lastDownbeatBeatNum_ = 0;
    beatHistoryCount_ = 0;
    beatHistoryHead_ = 0;
    // Don't reset currentBpm_ — keep the last known value as a reference
  }

  /**
   * Return the rhythmic prominence for a given sample position by finding
   * the nearest beat in the history within ±beatSnapSamples().
   *
   * @return 0 = strong (downbeat), 1 = medium, 2 = weak, 3 = off-beat.
   */
  int getProminenceAt(uint64_t samplePos) const {
    if (beatHistoryCount_ == 0)
      return kProminenceOffBeat;

    uint64_t bestDist = UINT64_MAX;
    int bestNote = 0;

    for (size_t i = 0; i < beatHistoryCount_; ++i) {
      const auto& rec = beatHistory_[i];
      uint64_t dist = (samplePos >= rec.samplePosition)
                          ? (samplePos - rec.samplePosition)
                          : (rec.samplePosition - samplePos);
      if (dist < bestDist) {
        bestDist = dist;
        bestNote = rec.noteNumber;
      }
    }

    if (bestDist > beatSnapSamples())
      return kProminenceOffBeat;

    // Map Dorico note numbers to prominence levels
    if (bestNote == downbeatNote) return kProminenceStrong;
    if (bestNote == otherBeatNote) return kProminenceMedium;
    return kProminenceWeak; // note 71 or any other subdivision
  }

private:
  /// Beat history ring buffer for prominence lookups.
  static constexpr size_t kBeatHistorySize = 256;
  std::array<BeatRecord, kBeatHistorySize> beatHistory_{};
  size_t beatHistoryHead_ = 0;
  size_t beatHistoryCount_ = 0;

  std::atomic<double> sampleRate_{44100.0};

  uint64_t beatCount_ = 0;
  uint64_t prevBeatSample_ = 0;
  int lastEmittedRoundedBpm_ = 0;
  uint64_t lastDownbeatBeatNum_ = 0;

  std::atomic<double> currentBpm_{0.0};
  std::atomic<int> currentTsNum_{4};
  std::atomic<int> currentTsDen_{4};
  std::atomic<uint64_t> lastBeatTimeMs_{0};
};

/**
 * Tracks whether Dorico is sending metronome beats during real transport
 * playback (never triggered by Write-mode note auditioning).
 *
 * Safe to call from the TCP MIDI receive thread and the JUCE message thread.
 * Must NOT be called from the realtime audio thread.
 */
class MetronomeHealthTracker {
public:
  enum class Status { Idle, Receiving, Missing };

  struct Snapshot {
    Status status = Status::Idle;
    bool dismissed = false;

    bool operator==(const Snapshot &other) const {
      return status == other.status && dismissed == other.dismissed;
    }
    const char *statusString() const {
      switch (status) {
        case Status::Receiving: return "receiving";
        case Status::Missing: return "missing";
        case Status::Idle: default: return "idle";
      }
    }
  };

  /// Minimum playback duration before flagging missing clicks.
  /// Scaled up at slow tempos so a mid-beat start never false-alarms.
  static constexpr double kMissingAfterNoteMs = 2000.0;
  static constexpr double kMissingSilentPlaybackMs = 3000.0;
  static constexpr double kMaxNoteThresholdMs = 6000.0;
  static constexpr double kMaxSilentThresholdMs = 8000.0;

  void onTransportStart(double nowMs) {
    std::lock_guard<std::mutex> lock(mutex_);
    transportActive_ = true;
    transportStartMs_ = nowMs;
    beatSeenInCurrentPlayback_ = false;
    musicalNoteSeenInCurrentPlayback_ = false;
  }

  /// Evaluates the missing-click threshold before stopping so a playthrough
  /// that ends just after the grace window still flags Missing.
  bool onTransportStop(double nowMs, double bpm = 0.0) {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool changed = evaluateMissingLocked(nowMs, bpm);
    transportActive_ = false;
    return changed;
  }

  /// Record a metronome beat arriving on the reserved click channel.
  /// Auto-clears Missing and any prior dismissal.
  bool onBeat() {
    std::lock_guard<std::mutex> lock(mutex_);
    beatSeenInCurrentPlayback_ = true;
    const Snapshot before{status_, dismissed_};
    status_ = Status::Receiving;
    dismissed_ = false;
    return !(Snapshot{status_, dismissed_} == before);
  }

  /// Record a musical note started (ignored outside transport playback so
  /// Write-mode auditioning never triggers missing-click warnings).
  void onMusicalNote() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (transportActive_)
      musicalNoteSeenInCurrentPlayback_ = true;
  }

  /// Periodic message-thread check while transport is active.
  bool tick(double nowMs, double bpm = 0.0) {
    std::lock_guard<std::mutex> lock(mutex_);
    return evaluateMissingLocked(nowMs, bpm);
  }

  bool dismiss() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (status_ != Status::Missing || dismissed_)
      return false;
    dismissed_ = true;
    return true;
  }

  bool reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    const Snapshot before{status_, dismissed_};
    status_ = Status::Idle;
    dismissed_ = false;
    transportActive_ = false;
    transportStartMs_ = 0.0;
    beatSeenInCurrentPlayback_ = false;
    musicalNoteSeenInCurrentPlayback_ = false;
    return !(Snapshot{status_, dismissed_} == before);
  }

  Snapshot snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return {status_, dismissed_};
  }

private:
  bool evaluateMissingLocked(double nowMs, double bpm) {
    if (!transportActive_ || beatSeenInCurrentPlayback_)
      return false;
    const double elapsedMs = nowMs - transportStartMs_;
    if (elapsedMs < 0.0)
      return false;
    // ProcessContext::tempo is in quarter notes per minute, while Dorico
    // clicks the beat unit (e.g. half notes in 2/2, dotted quarters in 6/8),
    // so give 2.5x / 3x quarter-note headroom at slow tempos.
    const double beatMs = (bpm > 0.0) ? (60000.0 / bpm) : 0.0;
    const double noteThreshold =
        std::clamp(std::max(kMissingAfterNoteMs, beatMs * 2.5),
                   kMissingAfterNoteMs, kMaxNoteThresholdMs);
    const double silentThreshold =
        std::clamp(std::max(kMissingSilentPlaybackMs, beatMs * 3.0),
                   kMissingSilentPlaybackMs, kMaxSilentThresholdMs);
    const double threshold =
        musicalNoteSeenInCurrentPlayback_ ? noteThreshold : silentThreshold;
    if (elapsedMs < threshold || status_ == Status::Missing)
      return false;
    status_ = Status::Missing;
    return true;
  }

  mutable std::mutex mutex_;
  Status status_ = Status::Idle;
  bool dismissed_ = false;
  bool transportActive_ = false;
  double transportStartMs_ = 0.0;
  bool beatSeenInCurrentPlayback_ = false;
  bool musicalNoteSeenInCurrentPlayback_ = false;
};

} // namespace fiddle


