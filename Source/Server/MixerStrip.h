#pragma once
#include "StereoMeter.h"
#include "AudioSend.h"

#include "AnnotationRecord.h"
#include "AnnotatorChain.h"
#include "ExpressionMapData.h"
#include "HostedPluginSlot.h"
#include "HostTransport.h"
#include "IncomingSwitchTracker.h"
#include "MidiCaptureLog.h"
#include "PercussionMap.h"
#include "RealtimeMidiScheduler.h"
#include "StripAudioEngine.h"
#include <atomic>
#include <deque>
#include <juce_audio_basics/juce_audio_basics.h>
#include <juce_audio_processors/juce_audio_processors.h>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <tuple>
#include <vector>

namespace fiddle {

class LuaPlugin;

struct ExpressionMapAssignment {
  std::shared_ptr<ExpressionMapData> data;
  juce::String sourcePath;
  juce::String sourceXml;
};

/// A layer's library percussion map. sourceXml is the DrumKitNoteMapDefinition
/// it plays, so a project version restores the map it had.
struct PercussionMapAssignment {
  std::shared_ptr<const PercussionMap> map;
  juce::String sourceXml;
  /// The map instrument the layer plays as (Play as), or empty for Dorico's
  /// choice: the chair's own instrument, else the same sound's.
  std::string playAs;
};

/// assignment, keeping a Play as choice its map still lists.
inline PercussionMapAssignment keepingPlayAs(PercussionMapAssignment assignment, const std::string &playAs) {
  const auto listed = assignment.map ? assignment.map->instrumentsInOrder() : std::vector<std::string>{};
  assignment.playAs = std::find(listed.begin(), listed.end(), playAs) != listed.end() ? playAs : std::string{};
  return assignment;
}

/// A single mixer channel strip. Instrument plug-in lifecycle is delegated to
/// a reusable HostedPluginSlot. Identified by a unique string ID.
struct MixerStrip {

  MixerStrip();

  ~MixerStrip();

  juce::String id;
  juce::String library; // User-supplied VST library label (e.g. "SSP")
  juce::String family;  // Instrument family (e.g. "Strings", "Brass")
  bool isSolo = true;   // true = solo player, false = section

  // Explicit chair/layer identity. Empty for transitional free-standing
  // strips created by the legacy mixer workflow.
  juce::String chairId;
  juce::String patchId;
  /// The layer's library (layers.library_id); its maps are the ones this
  /// strip can choose from. Empty for a strip with no library.
  juce::String libraryId;
  juce::String layerName;
  bool missingPatchReference = false;

  // A layer always feeds its chair bus, which owns the output and sends
  // (MixerModel::chairBusFor, docs/chair-buses.md).

  /// Immutable copy of the values shared with the audio thread.
  struct RealtimeState {
    bool active = true;
    bool muted = false;
    bool soloed = false;
    int inputPort = -1;
    int inputChannel = -1;
    float gainDb = 0.0f;
    float peakDb = -120.0f;
    float peakHoldDb = -120.0f;
  };

  [[nodiscard]] RealtimeState realtimeState() const noexcept;
  [[nodiscard]] bool isActive() const noexcept;
  void setActive(bool shouldBeActive) noexcept;
  [[nodiscard]] bool isMuted() const noexcept;
  void setMuted(bool shouldBeMuted) noexcept;
  [[nodiscard]] bool isSoloed() const noexcept;
  void setSoloed(bool shouldBeSoloed) noexcept;
  [[nodiscard]] int inputPort() const noexcept;
  [[nodiscard]] int inputChannel() const noexcept;
  [[nodiscard]] bool matchesInput(int port, int channel) const noexcept;
  void setInputAssignment(int port, int channel) noexcept;

  [[nodiscard]] float gainDb() const noexcept;
  void setGainDb(float gain) noexcept;
  [[nodiscard]] float peakDb() const noexcept;
  [[nodiscard]] float peakHoldDb() const noexcept;
  StereoMeter &meter() noexcept { return meter_; }
  const StereoMeter &meter() const noexcept { return meter_; }

  // Plugin
  int pluginUid = 0; // scanned plugin uniqueId (0 = none)
  struct InstrumentSnapshot {
    juce::PluginDescription description;
    juce::MemoryBlock state;
    bool bypassed = false;
  };
  /// Message-thread snapshot of the requested setup, including pending loads.
  InstrumentSnapshot snapshotInstrument() const;
  int requestedPluginUid() const {
    return pendingInstrument_ ? pendingInstrument_->description.uniqueId : instrumentSlot_.pluginUid();
  }

  /// Cached serialized plugin state. Updated on load, restore, and change
  /// detection. Used by buildStateBlob() to avoid calling getStateInformation()
  /// on every plugin for every blob rebuild.
  [[nodiscard]] juce::MemoryBlock cachedPluginState() const;
  [[nodiscard]] bool hasPlugin() const noexcept;
  bool capturePluginState(juce::MemoryBlock &destination) const;
  bool applyPluginState(const void *data, int sizeInBytes,
                        bool refreshCache = true);
  bool capturePluginProgramState(HostedPluginSlot::ProgramState &destination);
  bool selectPluginProgram(int programIndex,
                           HostedPluginSlot::ProgramState &result);
  bool restorePluginProgramState(const HostedPluginSlot::ProgramState &state);
  bool setPluginProgram(int programIndex);
  struct ProgramInfo {
    int programIndex = 0;
    int numPrograms = 0;
    juce::String programName;
    juce::StringArray programNames;
  };
  /// Message-thread snapshot of the active instrument's built-in VST programs.
  [[nodiscard]] std::optional<ProgramInfo> programInfo() const;

  void setPluginBypassed(bool bypassed) noexcept;
  [[nodiscard]] bool isPluginBypassed() const noexcept;
  [[nodiscard]] HostedPluginStatus pluginStatus() const noexcept;
  [[nodiscard]] const juce::String &pluginError() const noexcept;
  [[nodiscard]] const PluginCompatibility &pluginCompatibility() const noexcept;

  /// Update the stable instrument-slot ID after assigning/restoring strip.id.
  void updatePluginSlotId();

  /// Consume a listener notification on the message thread.
  [[nodiscard]] bool consumePluginChangeNotification() noexcept;

  /// Consume an explicit editor/needs-save notification separately from
  /// ordinary parameter callbacks, which may be caused by incoming MIDI.
  [[nodiscard]] bool consumePluginExplicitEditNotification() noexcept;

  /// Consume an ambiguous non-parameter state-change notification separately
  /// so playback can suppress it without losing stopped-state edits.
  [[nodiscard]] bool
  consumePluginNonParameterStateChangeNotification() noexcept;

  /// Stable fingerprint of the hosted instrument's persistent parameter
  /// values. This deliberately excludes volatile runtime data that some
  /// instruments include in getStateInformation() during playback.
  [[nodiscard]] uint64_t pluginParameterFingerprint() const;

  /// Re-serialize the live plugin state into cachedPluginState_.
  void refreshPluginStateCache();

  // Expression map
  std::shared_ptr<ExpressionMapData> expressionMap;
  juce::String expressionMapPath;
  juce::String expressionMapSourceXml;

  [[nodiscard]] ExpressionMapAssignment snapshotExpressionMap() const;

  /// Apply the parsed map and its import provenance as one coherent MIDI-state
  /// change. sourceXml keeps imported maps restorable if the original file is
  /// moved, replaced, or deleted.
  void setExpressionMapAssignment(ExpressionMapAssignment assignment);

  /// Set (or clear) the expression map for this strip.
  /// Automatically creates/destroys the ExpressionMapAnnotator
  /// and rebuilds the full annotator chain.
  void setExpressionMap(std::shared_ptr<ExpressionMapData> em);

  // Library percussion map, applied ahead of the expression map on an
  // unpitched chair (docs/library-percussion-maps.md).
  std::shared_ptr<const PercussionMap> percussionMap;
  juce::String percussionMapSourceXml;
  std::string percussionPlayAs;
  /// The chair's Dorico instrument entity ID, which percussion maps key on.
  juce::String instrumentEntityId;

  /// The MIDI channel the plug-in receives, 1-16, or 0 for the channel
  /// Dorico sends on (docs/plugin-midi-channel.md). Some plug-ins listen
  /// only on channel 1. Changing it silences the strip first, so no note is
  /// left hanging on the old channel.
  [[nodiscard]] int pluginMidiChannel() const noexcept {
    return pluginMidiChannel_.load(std::memory_order_relaxed);
  }
  void setPluginMidiChannel(int channel);

  [[nodiscard]] PercussionMapAssignment snapshotPercussionMap() const;
  void setPercussionMapAssignment(PercussionMapAssignment assignment);
  void setInstrumentEntityId(const juce::String &entityId);

  // Lua plugins installed on this strip (ordered chain).
  std::vector<std::shared_ptr<LuaPlugin>> luaPlugins;

  /// Add a Lua plugin to this strip and rebuild the chain.
  void addLuaPlugin(std::shared_ptr<LuaPlugin> plugin);

  /// Replace all Lua plugins on this strip and rebuild the chain once.
  void setLuaPlugins(std::vector<std::shared_ptr<LuaPlugin>> plugins);

  /// Remove a Lua plugin by index and rebuild the chain.
  void removeLuaPlugin(size_t index);

  /// Insert a Lua plugin at a specific index (for undo restore).
  void insertLuaPlugin(size_t index, std::shared_ptr<LuaPlugin> plugin);

  /// Get just the filenames of installed Lua plugins (for serialization).
  /// Returns basenames only (e.g. "force_staccato.lua"), not full paths.
  std::vector<std::string> getLuaPluginFileNames() const;

  /// The text each installed Lua plugin runs, in the same order (saved with
  /// a version so it restores the script as it was, docs/lua-scripts.md).
  std::vector<std::string> getLuaPluginSources() const;

  /// Each installed Lua plugin's bypass and parameter values
  /// (LuaPlugin::savedState), in the same order.
  std::vector<std::string> getLuaPluginStates() const;

  /// Put replacement where plugin is in the chain. False if plugin isn't installed.
  bool replaceLuaPlugin(const std::shared_ptr<LuaPlugin> &plugin,
                        std::shared_ptr<LuaPlugin> replacement);

  /// Rebuild the annotator chain: Lua plugins (in order), the percussion map,
  /// then the ExpressionMapAnnotator.
  void rebuildAnnotatorChain();

  /// Tests: run chain in place of the one built from the layer's scripts
  /// and maps, until the next rebuildAnnotatorChain().
  void setAnnotatorChainForTesting(std::unique_ptr<AnnotatorChain> chain);

private:
  friend class MixerModel;
  // MIDI/control domain, guarded by midiStateMutex_. Never accessed by DSP.
  // Annotator chain: Lua plugins → ExpressionMapAnnotator.
  // Defaults to a chain with just a PassthroughAnnotator.
  std::unique_ptr<AnnotatorChain> annotator;

  // Incoming switch tracker: reverse-matches Dorico MIDI to switch names.
  std::unique_ptr<IncomingSwitchTracker> incomingTracker;

  // Ring buffer of recent input and decision records for Note Inspector UI.
  std::deque<AnnotationRecord> recentAnnotations_;
  static constexpr size_t kMaxAnnotations = 64;

public:
  void pushAnnotation(const AnnotationRecord &rec);

  void clearAnnotations();

  // Serializes only MIDI annotation/control work, never sample rendering.
  // Inspector formatting operates on a detached copy after releasing this lock.
  [[nodiscard]] auto lockMidiState() const {
    return std::unique_lock<std::recursive_mutex>(midiStateMutex_);
  }

  // MIDI capture logs for expression map comparison.
  // incomingCapture: raw MIDI from Dorico (ground truth when EM is in Dorico).
  // emittedCapture:  MIDI emitted to the hosted VST by FiddleServer.
  MidiCaptureLog incomingCapture;
  MidiCaptureLog emittedCapture;

private:
  /// Currently held (latching) keyswitch notes per channel.
  /// Key: {channel, noteNumber}. Keyswitches are held until articulation
  /// changes, matching Dorico's latching behavior for VSTs.
  struct HeldKS {
    int channel, noteNumber;
    bool operator<(const HeldKS &o) const {
      return std::tie(channel, noteNumber) < std::tie(o.channel, o.noteNumber);
    }
    bool operator==(const HeldKS &o) const {
      return channel == o.channel && noteNumber == o.noteNumber;
    }
  };
  std::set<HeldKS> heldKeyswitchNotes;

public:
  /// Serialize one AnnotationRecord to a juce::var (DynamicObject).
  static juce::var annotationRecordToVar(const AnnotationRecord &r);

  /// Serialize the entire ring buffer to a JSON string.
  juce::String getAnnotationRecordsAsJson() const;

  void prepareToPlay(double sampleRate, int blockSize);
  void prepareIfNeeded(double sampleRate, int blockSize) {
    if (!prepared_ || currentSampleRate_.load() != sampleRate || currentBlockSize_.load() != blockSize)
      prepareToPlay(sampleRate, blockSize);
  }

  /// How far ahead of presentation time this strip's MIDI is scheduled: its
  /// insert-rack and destination-bus latency.
  [[nodiscard]] double midiAdvanceMs() const noexcept;
  [[nodiscard]] int midiAdvanceSamples() const noexcept;
  void addDelayedMessage(double triggerTime, const juce::MidiMessage &msg,
                         uint64_t tag = 0);

  /// Schedule a played note's on and off so that it never overlaps another
  /// note of the same channel and pitch on this layer. Hosted instruments get
  /// no note IDs, so the earlier note-off would silence the later note: the
  /// earlier note ends kSamePitchGapMs before its successor starts, whichever
  /// message arrives first. Notes of one pitch are matched first in, first out.
  void scheduleNoteOn(double triggerTime, const juce::MidiMessage &noteOn);
  /// Returns the time the note-off was scheduled for: never before its
  /// note-on.
  double scheduleNoteOff(double triggerTime, const juce::MidiMessage &noteOff);
  static constexpr double kSamePitchGapMs = 1.0;

  /// Dorico's note as Fiddle received it: id, channel, pitch.
  using NoteIdentity = std::tuple<uint64_t, uint32_t, uint32_t>;
  /// A note with a longest length (Annotator::scheduledNoteOffMs): its
  /// note-off is scheduled with its note-on, which must be the last one
  /// scheduled for its channel and pitch. Returns the note-off's time.
  double scheduleCappedNoteOff(const NoteIdentity &note, double triggerTime,
                               const juce::MidiMessage &noteOff);
  /// Dorico's note-off for a capped note: moves its note-off earlier when
  /// Dorico's comes first, and is otherwise swallowed. Returns when the note
  /// ends, or nullopt for a note that wasn't capped (schedule its note-off
  /// with scheduleNoteOff).
  std::optional<double> finishCappedNote(const NoteIdentity &note, double triggerTime);

  /// Additional lead beyond the full strip rack for its longest routed path.
  /// MixerModel updates this whenever it publishes routing.
  void setDownstreamLatencySamples(int samples) noexcept;

  /// Clear all pending delayed messages (used during graceful stop).
  void clearDelayedMessages();

  /// Send All Notes Off + All Sound Off + Reset All Controllers to the plugin.
  /// Also clears pending delayed messages to prevent stale notes from firing.
  void allNotesOff();

  void processBlock(juce::AudioBuffer<float> &audioBuffer, double currentTime,
                    bool anySoloed = false, bool routeAudible = true,
                    juce::AudioBuffer<float> *preFaderOutput = nullptr,
                    StreamFrame streamFrame = {});

  /// Load a plugin from a description. Must be called on the message thread.
  /// Initial state belongs to the strip, even if it leaves the mixer while
  /// asynchronous creation is pending (e.g. Undo Add Layer).
  void loadPlugin(const juce::PluginDescription &desc,
                  juce::AudioPluginFormatManager &formatManager,
                  std::function<void(bool)> onComplete = nullptr,
                  const juce::MemoryBlock &initialState = {});

  /// Install an already-created instrument through the normal hosted-slot
  /// lifecycle. Enables deterministic offline rendering without a vendor VST.
  bool installInstrumentProcessor(const juce::PluginDescription &description,
                                  std::unique_ptr<juce::AudioProcessor> processor,
                                  juce::String &error);

  /// Mark this strip's instrument slot as queued for paced asynchronous load,
  /// preserving requested plugin identity and saved state bytes until loaded.
  void markPluginLoading(const juce::PluginDescription &desc,
                         const juce::MemoryBlock &initialState = {});

  [[nodiscard]] uint64_t pluginLoadGeneration() const noexcept {
    return instrumentSlot_.loadGeneration();
  }

  /// Preserve an unavailable instrument's identity and serialized state.
  void markPluginMissing(int uid, const juce::MemoryBlock &state,
                         const juce::String &error);

  /// Unload the plugin and close editor.
  void unloadPlugin();

  /// Destroy unpublished plugin runtimes once no audio callback can reference
  /// them. Call periodically from the message thread.
  void reclaimRetiredPluginRuntimes();

  [[nodiscard]] uint64_t droppedMidiMessageCount() const noexcept;

  StripAudioEngine &audioEngine() noexcept { return audioEngine_; }
  void appendPluginTimings(juce::Array<juce::var> &rows,
                           const juce::String &owner, double now) {
    instrumentSlot_.appendTiming(rows, owner, "Instrument", now);
    audioEngine_.appendPluginTimings(rows, owner, now);
  }
  const StripAudioEngine &audioEngine() const noexcept { return audioEngine_; }

  /// Show the editor window (create if needed).
  void showEditor();
  void closeEditor();
  void toggleEditor();
  [[nodiscard]] bool isEditorVisible() const noexcept;
  /// Presentation-only callback; must not mark the project dirty.
  std::function<void()> onEditorVisibilityChanged;

  /// Serialize to JSON var.
  juce::var toJson() const;

private:
  mutable std::recursive_mutex midiStateMutex_;
  bool prepared_ = false; // lifecycle owner only
  static constexpr uint64_t packInputAssignment(int port,
                                                int channel) noexcept {
    return (static_cast<uint64_t>(static_cast<uint32_t>(port)) << 32) |
           static_cast<uint32_t>(channel);
  }

  std::atomic<bool> active_{true};
  std::atomic<bool> muted_{false};
  std::atomic<bool> soloed_{false};
  std::atomic<uint64_t> inputAssignment_{packInputAssignment(-1, -1)};

  HostedPluginSlot instrumentSlot_{PluginSlotRole::instrument};
  std::optional<InstrumentSnapshot> pendingInstrument_;
  StripAudioEngine audioEngine_;

  RealtimeMidiScheduler midiScheduler_;

  // Same-pitch bookkeeping for scheduleNoteOn/Off (MIDI-state lock).
  struct PitchNotes {
    // tag names the scheduled note-off, and stays when it's moved.
    struct Off { uint64_t tag; double time, onTime; };
    std::deque<double> onTimes; // sounding notes, oldest first
    std::vector<Off> offs;      // scheduled note-offs that may still be due
  };
  std::map<std::pair<int, int>, PitchNotes> pitchNotes_; // (channel, pitch)
  // Capped notes still waiting for Dorico's note-off: where their note-off is.
  struct CappedNote { int channel, pitch; uint64_t tag; };
  std::map<NoteIdentity, CappedNote> cappedNotes_;
  void retimeNoteOff(int channel, int pitch, PitchNotes::Off &off, double time);
  double advancedTime(double triggerTime) const noexcept;
  PitchNotes::Off addNoteOff(PitchNotes &notes, std::pair<int, int> key, double onTime,
                             double triggerTime, const juce::MidiMessage &noteOff);
  juce::MidiBuffer processMidiBuffer_; // audio thread only, preallocated

  std::atomic<double> currentSampleRate_{44100.0};
  std::atomic<int> currentBlockSize_{512};
  std::atomic<float> gainDb_{0.0f};
  StereoMeter meter_;
  std::atomic<int> downstreamLatencySamples_{0};
  std::atomic<int> pluginMidiChannel_{0};

};

} // namespace fiddle
