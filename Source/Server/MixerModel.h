#pragma once

#include "../RealtimeObjectPublisher.h"
#include "MasterAudioEngine.h"
#include "GroupBus.h"
#include "MixerStrip.h"
#include "ProjectSettings.h"
#include "ParallelRenderPool.h"
#include "RouteDelay.h"
#include "BusPrintCapture.h"
#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_gui_basics/juce_gui_basics.h>
#include <map>
#include <functional>
#include <mutex>
#include <set>
#include <vector>

namespace fiddle {

class HarmonicAnalysisService;
class MasterInstrumentList;

/// Lightweight snapshot of strip state for undo/redo.
struct StripSnapshot {
  juce::String id, library, family, directOutputBusId;
  std::vector<AudioSend> sends;
  bool isSolo = true;
  bool muted = false;
  bool soloed = false;
  int inputPort = -1, inputChannel = -1;
  int pluginUid = 0;
  float gainDb = 0.0f;
  std::string expressionMapEntityID;
  int index = 0; // position in strips_ vector
};

/// Manages an ordered list of MixerStrips. Owns a shared
/// AudioPluginFormatManager for plugin instantiation.
class MixerModel : public juce::Timer {
  struct SendRoute {
    juce::String id;
    GroupBus *destination = nullptr;
    float gain = 0;
    bool enabled = false;
    std::shared_ptr<RouteDelay> delay;
    size_t destinationIndex = 0;
    bool preFader = false;
  };
  // Every layer feeds its chair bus; layers of one chair share the chair's
  // downstream latency, so no delay is needed between them and the bus.
  struct StripRoute {
    MixerStrip *strip = nullptr;
    size_t chairIndex = 0; // into ActiveAudioGraph::chairRoutes
    juce::AudioBuffer<float> scratch; // allocated only when publishing a graph
    int downstreamLatency = 0; // chair bus rack + everything after it
  };
  // A chair bus with at least one layer: its output (Master or an audio bus)
  // and sends, with the delays that align them.
  struct ChairRoute {
    GroupBus *bus = nullptr;
    GroupBus *destination = nullptr; // nullptr means Master
    juce::AudioBuffer<float> preFaderScratch; // only allocated for pre-fader sends
    std::shared_ptr<RouteDelay> delay;
    std::vector<SendRoute> sends;
    int downstreamLatency = 0; // after the chair bus rack
  };

  struct ActiveAudioGraph {
    // Graphs are reclaimed on the message thread after every reader leaves.
    // Undo history may release its copy at any time without deleting an object
    // still referenced by a retired graph. No shared_ptr copies on rendering.
    std::vector<std::shared_ptr<MixerStrip>> stripOwners;
    std::vector<std::shared_ptr<GroupBus>> busOwners;
    // Flat strip list serves MIDI routing; stripRoutes adds resolved audio
    // destinations without making the audio thread inspect mutable strings.
    std::vector<MixerStrip *> strips;
    std::vector<StripRoute> stripRoutes;
    std::vector<ChairRoute> chairRoutes;
    std::vector<GroupBus *> groupBuses;
    std::vector<bool> busAudible;
  };

public:
  MixerModel();

  ~MixerModel() override;

  void clear();

  /// Live strips and buses detached from the audio graph without unloading
  /// their plug-ins, so a restore can reuse unchanged VST3 instances.
  struct DetachedState {
    std::vector<std::shared_ptr<MixerStrip>> strips;
    std::vector<std::shared_ptr<GroupBus>> groupBuses;
    std::vector<std::shared_ptr<GroupBus>> chairBuses;
  };
  DetachedState detachAllKeepAlive();
  void retireDetached(DetachedState &&unused);
  GroupBus *insertChairBus(std::shared_ptr<GroupBus> bus);

  /// Add a new empty strip. Returns its ID.
  juce::String addStrip();

  /// Remove a strip by ID.
  bool removeStrip(const juce::String &id);

  /// Remove a strip by ID, retaining shared ownership for undo and in-flight
  /// graphs. Does NOT unload the plugin. Release undo handles on the message thread.
  std::shared_ptr<MixerStrip> removeStripKeepAlive(const juce::String &id);

  /// Insert a strip at a specific index (for undo of remove).
  void insertStripAt(std::shared_ptr<MixerStrip> strip, int index);

  /// Get the index of a strip by ID (-1 if not found).
  [[nodiscard]] int stripIndex(const juce::String &id) const;

  /// Take a snapshot of a strip's restorable state.
  [[nodiscard]] StripSnapshot snapshotStrip(const juce::String &id) const;

  /// Find a strip by ID (nullptr if not found).
  MixerStrip *getStrip(const juce::String &id);

  /// Get raw pointers to all strips (caller must not hold them long).
  std::vector<MixerStrip *> getAllStrips();

  /// Add a stereo group bus routed to Master. Returns its stable ID.
  juce::String addGroupBus(const juce::String &name);

  /// Restore/undo a fully constructed bus at a stable order position.
  void insertGroupBusAt(std::shared_ptr<GroupBus> bus, int index);

  /// Remove a group bus and repair every affected chair route to Master.
  bool removeGroupBus(const juce::String &id);

  /// Remove a bus without destroying it, for exact undo restoration. Routes
  /// targeting it are repaired to Master.
  std::shared_ptr<GroupBus>
  removeGroupBusKeepAlive(const juce::String &id);

  [[nodiscard]] int groupBusIndex(const juce::String &id) const;
  bool renameGroupBus(const juce::String &id, const juce::String &name);
  bool moveGroupBus(const juce::String &id, int newIndex);
  bool setGroupBusGain(const juce::String &id, float gainDb);
  bool setGroupBusMute(const juce::String &id, bool muted);
  bool setGroupBusSolo(const juce::String &id, bool soloed);

  /// Any bus by ID: an audio bus or a chair bus.
  GroupBus *getGroupBus(const juce::String &id);
  /// Audio buses (the Audio Buses bank) only, in display order.
  std::vector<GroupBus *> getAllGroupBuses();
  /// Chair buses only.
  std::vector<GroupBus *> getAllChairBuses();
  /// Audio buses then chair buses, for housekeeping that covers every rack.
  std::vector<GroupBus *> getAllBuses();
  [[nodiscard]] bool isAudioBus(const juce::String &id) const;

  /// The chair bus key of a layer: its chair ID, or "strip:<id>" for a layer
  /// without a chair (tests and old free-standing strips).
  static juce::String chairBusKey(const MixerStrip &strip);
  static juce::String chairBusId(const juce::String &key) { return "chair:" + key; }
  /// The chair bus for a key, created (at 0 dB, routed to Master) if missing.
  /// A chair bus outlives its last layer, so its settings survive re-adding one.
  GroupBus *ensureChairBus(const juce::String &key);
  /// The chair bus with this ID, or the chair bus of the layer with this ID
  /// (created if missing). Null when neither exists.
  GroupBus *chairBusFor(const juce::String &chairBusOrLayerId);
  /// Called on the message thread whenever a chair bus is created.
  std::function<void(GroupBus &)> onChairBusCreated;

  /// Route a chair bus to an audio bus, or to Master when busId is empty.
  /// Missing audio buses are rejected without changing the existing route.
  bool setChairBusOutput(const juce::String &chairBusId, const juce::String &busId);
  bool setChairBusSends(const juce::String &chairBusId, std::vector<AudioSend> sends);

  /// Layer forms of the above: they act on the layer's chair bus, so every
  /// layer of the chair follows.
  bool setStripDirectOutput(const juce::String &stripId,
                            const juce::String &busId);
  bool setStripSends(const juce::String &stripId, std::vector<AudioSend> sends);
  [[nodiscard]] juce::String stripOutputBusId(const juce::String &stripId) const;
  [[nodiscard]] std::vector<AudioSend> stripSends(const juce::String &stripId) const;

  /// Republish routing and downstream latency after a bus rack changes.
  void refreshAudioRouting();

  /// Audio buses (the Audio Buses bank), in bank order.
  [[nodiscard]] juce::String groupBusesToJson() const;
  /// Chair buses: each with its chair ID, output, sends and rack.
  [[nodiscard]] juce::String chairBusesToJson() const;

  /// Get the shared format manager (for plugin loading).
  juce::AudioPluginFormatManager &getFormatManager();

  MasterAudioEngine &masterAudio() noexcept { return masterAudio_; }
  const MasterAudioEngine &masterAudio() const noexcept { return masterAudio_; }

  /// Freeze one fresh state blob for every instrument/effect under a single
  /// processing-gate interval. Persistence can reuse the caches without
  /// calling vendor serialization a second time.
  void capturePluginStateCachesForSave();

  [[nodiscard]] int masterLatencySamples() const noexcept {
    return masterAudio_.latencySamples();
  }
  [[nodiscard]] double sampleRate() const noexcept {
    return currentSampleRate_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] double masterLatencyMs() const noexcept {
    return masterAudio_.latencyMs();
  }

  /// Get all strips count.
  [[nodiscard]] int size() const;

  /// Serialize all strips to a juce::var array (avoids JSON round-tripping).
  [[nodiscard]] juce::var toVar() const;

  /// Serialize all strips to JSON array.
  [[nodiscard]] juce::String toJson() const;
  /// Message-thread meter snapshot. Reads IDs and atomic levels only; never
  /// calls hosted processors or serializes configuration/state.
  [[nodiscard]] juce::var meterLevels() const;
  [[nodiscard]] juce::var pluginTimings(double now);
  [[nodiscard]] double maximumPathLatencyMs() const;

  /// @p streamFrame: the render stream's frame for this block, so hosted
  /// plug-ins see a sample-exact position (docs/host-transport.md); unknown
  /// in tests and previews.
  void processBlock(juce::AudioBuffer<float> &audioBuffer, double currentTime,
                    BusPrintCapture *capture = nullptr, StreamFrame streamFrame = {});
  /// Render thread only, while the renderer is idle and processBlock doesn't
  /// run: every meter (layers, chairs, buses, Master) falls as if it had heard
  /// `seconds` of silence, so peaks and holds drop away after playback stops.
  void decayMeters(double seconds);

  void prepareToPlay(double sampleRate, int blockSize);
  /// Local experimental setting, not part of project state. The count includes
  /// the coordinator, so 1 means the original serial path and N adds N-1
  /// persistent helpers.
  void setRenderWorkerCount(int count);
  static constexpr int maximumRenderWorkerCount() noexcept {
    return ParallelRenderPool::maximumCount();
  }
  int renderWorkerCount() const noexcept { return renderPool_.count(); }
  int requestedRenderWorkerCount() const noexcept { return renderWorkers_.load(); }
  bool renderHelpersRealtime() const noexcept { return renderPool_.realtime(); }

  /// Route incoming MIDI note event to matching strips (raw, no annotation).
  void routeNoteEvent(int port, int channel, const juce::MidiMessage &msg,
                      double triggerTime);

  /// Route incoming CC event to matching strips (immediate, no delay).
  void routeCCEvent(int port, int channel, const juce::MidiMessage &msg);

  // ── Annotator-aware routing ────────────────────────────────────────

  /// Convert a MidiInstruction proto to a juce::MidiMessage.
  /// @param noteChannel  1-based fallback channel when instruction channel==0.
  static juce::MidiMessage
  instructionToMidi(const fiddle::MidiInstruction &instr, int noteChannel);

  /// Record a MidiInstruction into a capture log.
  static void captureInstruction(MidiCaptureLog &log, double timeMs,
                                 const fiddle::MidiInstruction &instr,
                                 int noteChannel,
                                 const juce::String &label = {});

  /// Route a noteOn through each matching strip's annotator, scheduling
  /// pre_note instructions before the noteOn.
  void routeAnnotatedNoteOn(int port, int channel, fiddle::Note &note,
                            double triggerTimeMs);

  /// Route a noteOff through each matching strip's annotator, scheduling
  /// the noteOff followed by post_note instructions.
  void routeAnnotatedNoteOff(int port, int channel, fiddle::Note &note,
                             double triggerTimeMs);

  /// Release all latched keyswitches on every strip (called on transport stop).
  void releaseAllKeyswitches(double triggerTimeMs);

  /// Dorico's transport started: send each layer's expression-map init
  /// actions and forget the switch state left by previous playback.
  void transportStarted(double triggerTimeMs);

  /// Gracefully stop all sounding notes on transport stop.
  ///
  /// 1. Clears pending delayed messages (prevents stale note-ons from firing).
  /// 2. Releases latched keyswitches immediately.
  /// 3. Ramps CC1 (expression) from current value → 0 over @p releaseMs.
  /// 4. Sends note-OFF for each active note after the ramp completes.
  /// 5. Schedules All Sound Off (CC 120) shortly after to hard-kill any
  ///    lingering release tails.
  ///
  /// @param channelCC1  Map from Dorico channel (1-based) → current CC1 value.
  ///                    Channels not in the map default to 127.
  void gracefulStop(const std::vector<fiddle::Note> &activeNotes,
                    double releaseMs,
                    const std::map<int, uint8_t> &channelCC1 = {});

  /// Route a CC event through matching strip annotators.
  /// If the annotator's onCC returns false, the CC is not forwarded.
  void routeAnnotatedCC(int port, int channel, const fiddle::MidiEvent &event,
                        const juce::MidiMessage &msg, double triggerTimeMs);

  /// Record raw incoming MIDI from Dorico to matching strips.
  void recordIncomingMidi(int port, int channel, CapturedMidiEvent::Type type,
                          int p1, int p2, double timeMs);

  /// Panic: send All Notes Off to every strip.
  void allNotesOff();

  /// Panic: send All Notes Off only to strips matching port and channel.
  void panicStrips(int port, int channel);

  /// Set mute state on a strip by ID.
  bool setStripMute(const juce::String &id, bool mute);

  /// Set solo state on a strip by ID.
  bool setStripSolo(const juce::String &id, bool solo);

  /// Sync mixer strips to match the ensemble instrument list.
  /// Creates new strips for new instruments, removes strips whose
  /// port/channel no longer appears. Preserves existing plugin assignments.
  void syncStripsToInstruments(const MasterInstrumentList &masterList);

  /// Set the harmonic analysis service (owned by MainComponent, not
  /// MixerModel).
  void setHarmonicService(HarmonicAnalysisService *service);

private:
  // Only the main thread accesses these UI representations
  mutable std::mutex stripsMutex_;
  std::vector<std::shared_ptr<MixerStrip>> strips_;
  std::vector<std::shared_ptr<GroupBus>> groupBuses_;
  std::vector<std::shared_ptr<GroupBus>> chairBuses_;
  GroupBus *findChairBusLocked(const juce::String &key) const;
  GroupBus *ensureChairBusLocked(const juce::String &key);
  GroupBus *findAnyBusLocked(const juce::String &id) const;

  RealtimeObjectPublisher<ActiveAudioGraph> audioGraph_;

  // Garbage bin emptied by timer
  mutable std::mutex retiredStripMutex_;
  std::vector<std::shared_ptr<MixerStrip>> trashStrips_;
  std::vector<std::shared_ptr<GroupBus>> trashGroupBuses_;

  void commitAudioGraph(bool resetDelays = false);

  void timerCallback() override;
  juce::AudioPluginFormatManager formatManager_;
  MasterAudioEngine masterAudio_;
  std::atomic<double> currentSampleRate_{44100.0};
  int currentBlockSize_ = 512;
  ParallelRenderPool renderPool_;
  std::atomic<int> renderWorkers_{1};
  std::atomic<int> playbackDelayMs_{1000};
  std::set<std::string> lockedChairIds_; // message-thread project metadata
  std::map<std::string, ChairLevelState> chairLevels_;
  std::string bridgeMapsJson_;
  // Read by the MIDI thread, written by the message thread.
  std::array<std::atomic<int>, kDurationCategoryCount> doricoDurationPercents_{
      kDoricoDefaultDurationPercents[0], kDoricoDefaultDurationPercents[1],
      kDoricoDefaultDurationPercents[2], kDoricoDefaultDurationPercents[3],
      kDoricoDefaultDurationPercents[4], kDoricoDefaultDurationPercents[5]};
  std::atomic<int> doricoSwitchLeadTicks_{kDoricoDefaultSwitchLeadTicks};
  mutable std::mutex doricoDynamicsMutex_; // message thread writes, MIDI thread reads
  DoricoDynamics doricoDynamics_;

  // Harmonic analysis service (optional). Owned by MainComponent.
  HarmonicAnalysisService *harmonicService_ = nullptr;
  double tempoBpm() const; // live Dorico tempo (120 without the service)
  DoricoDynamics doricoDynamics() const {
    std::lock_guard<std::mutex> lock(doricoDynamicsMutex_);
    return doricoDynamics_;
  }
  DurationPercents doricoDurationPercents() const {
    DurationPercents result{};
    for (size_t i = 0; i < kDurationCategoryCount; ++i)
      result[i] = doricoDurationPercents_[i].load(std::memory_order_relaxed);
    return result;
  }

public:
  int getPlaybackDelayMs() const;
  ProjectSettings projectSettings() const {
    return {getPlaybackDelayMs(), lockedChairIds_, chairLevels_, bridgeMapsJson_,
            doricoDurationPercents(), doricoSwitchLeadTicks_.load(std::memory_order_relaxed),
            doricoDynamics()};
  }
  std::function<void(const std::string &)> onBridgeMapsChanged;
  void setProjectSettings(const ProjectSettings &settings) {
    const bool bridgeChanged = bridgeMapsJson_ != settings.bridgeMapsJson;
    bridgeMapsJson_ = settings.bridgeMapsJson;
    lockedChairIds_ = settings.lockedChairIds;
    for (size_t i = 0; i < kDurationCategoryCount; ++i)
      doricoDurationPercents_[i].store(settings.doricoDurationPercents[i], std::memory_order_relaxed);
    doricoSwitchLeadTicks_.store(settings.doricoSwitchLeadTicks, std::memory_order_relaxed);
    {
      std::lock_guard<std::mutex> lock(doricoDynamicsMutex_);
      doricoDynamics_ = settings.doricoDynamics;
    }
    chairLevels_ = settings.chairLevels;
    setPlaybackDelayMs(settings.playbackDelayMs);
    if (bridgeChanged && onBridgeMapsChanged) onBridgeMapsChanged(bridgeMapsJson_);
  }
  void setPlaybackDelayMs(int ms);
  ChairLevelState captureChairLevel(const std::string &id) const;
  void initialiseLegacyChairLevels();
};

} // namespace fiddle
