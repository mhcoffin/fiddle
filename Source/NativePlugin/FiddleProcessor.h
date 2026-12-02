#pragma once

#include "AudioConsumer.h"
#include "TcpRelay.h"
#include "HostMidiBlock.h"
#ifdef FIDDLE_MIDI_PROBE
#include "MidiProbeCapture.h"
#endif
#include "public.sdk/source/vst/vstaudioeffect.h"

#include <array>
#include <atomic>
#include <memory>

namespace fiddle {

/**
 * FiddleProcessor: VST3 audio processor component.
 *
 * This receives MIDI events from the host via IEventList, converts them
 * to protobuf MidiEvent messages, and sends them over TCP to FiddleServer.
 *
 * It also processes "program change" messages from the controller
 * (sent via IMessage when the host changes a per-channel program parameter).
 */
class FiddleProcessor : public Steinberg::Vst::AudioEffect {
public:
  FiddleProcessor();
  ~FiddleProcessor() override;

  // IPluginBase
  Steinberg::tresult PLUGIN_API
  initialize(Steinberg::FUnknown *context) override;
  Steinberg::tresult PLUGIN_API terminate() override;

  // IAudioProcessor
  Steinberg::tresult PLUGIN_API setBusArrangements(
      Steinberg::Vst::SpeakerArrangement *inputs, Steinberg::int32 numIns,
      Steinberg::Vst::SpeakerArrangement *outputs,
      Steinberg::int32 numOuts) override;

  Steinberg::tresult PLUGIN_API
  setupProcessing(Steinberg::Vst::ProcessSetup &setup) override;

  Steinberg::uint32 PLUGIN_API getLatencySamples() override {
    return latencySamples_.load(std::memory_order_relaxed);
  }

  Steinberg::tresult PLUGIN_API setActive(Steinberg::TBool state) override;

  Steinberg::tresult PLUGIN_API
  process(Steinberg::Vst::ProcessData &data) override;

  // IComponent
  Steinberg::tresult PLUGIN_API setState(Steinberg::IBStream *state) override;
  Steinberg::tresult PLUGIN_API getState(Steinberg::IBStream *state) override;

  // IConnectionPoint (message from controller)
  Steinberg::tresult PLUGIN_API
  notify(Steinberg::Vst::IMessage *message) override;

  static Steinberg::FUnknown *createInstance(void *) {
    return static_cast<Steinberg::Vst::IAudioProcessor *>(
        new FiddleProcessor());
  }

private:
  HostMidiBlock inputBlock_;
#ifdef FIDDLE_MIDI_PROBE
  std::unique_ptr<MidiProbeCapture> probeCapture_;
#endif
  std::atomic<uint64_t> droppedHostInputs_{0};
  void replayProgramState();

  // 16 event input buses (ports), 16 channels each = 256 total.
  // Dorico discovers the multi-port layout from the endpoint config.
  static constexpr int kNumPorts = 16;
  static constexpr int kTotalChannels = kNumPorts * 16; // 256
  void sendConnectionStatus(bool connected);
  void sendProgramStatesToController();
  void sendConfigToController();
  void announceConfigToServer();
  void scheduleControlFlush();
  void flushControlUpdates();

  /// Returns the current config version.
  std::string getConfigVersion() const { return configVersion_; }

  std::unique_ptr<TcpRelay> tcpRelay_;

  // Per-channel state
  struct ChannelState {
    std::atomic<int> program{-1}; // -1 = not set
    std::atomic<int> bankMSB{0};
    std::atomic<int> bankLSB{0};
  };
  std::array<ChannelState, kTotalChannels> channelStates_;

  bool wasPlaying_ = false;
  bool relayStarted_ = false;

  // Set by process() when a program change is received, cleared by the
  // coalesced main-thread controller update.
  std::atomic<bool> programStatesDirty_{false};

  // Deferred messaging flags — set from the relay thread's connection
  // callback and consumed on the main queue. We must not call sendMessage()
  // from either the relay or audio thread.
  std::atomic<bool> connectionChanged_{false};
  std::atomic<bool> lastConnected_{false};
  std::atomic<bool> resetTempoRequested_{false};
  std::atomic<bool> controlFlushScheduled_{false};

  // Config path and version (saved/restored with Dorico project state)
  std::string configPath_;
  std::string configVersion_;
  std::string branchId_;
  std::string currentVersionId_;
  std::string projectId_;

  // Shared memory audio consumer (pulls audio from FiddleServer)
  AudioConsumer audioConsumer_;

  // Delay and latency reporting (delay pushed via TCP from server)
  std::atomic<double> cachedSampleRate_{44100.0};
  std::atomic<int> lastKnownDelayMs_{1000};
  std::atomic<Steinberg::uint32> latencySamples_{0};

  // Last known BPM — used to detect tempo changes in process() so we only
  // send a TempoEvent when the tempo actually changes (>0.01 BPM threshold).
  // NOTE: Dorico only reports the project's initial/default tempo via
  // ProcessContext::tempo. Score-embedded tempo changes are not exposed.
  double lastKnownBpm_ = -1.0; // -1 = never sent, forces first send
};

} // namespace fiddle
