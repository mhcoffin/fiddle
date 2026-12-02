#include "HostTransport.h"
#include "FiddleDatabase.h"
#include "ExpressionMapCommandService.h"
#include "DoricoInstrumentBrowser.h"
#include "ExpressionMapLibrary.h"
#include "ChairLayerActions.h"
#include "LayerLibrarySetupAction.h"
#include "LibraryCatalogAction.h"
#include "LibraryPatchPreviewHost.h"
#include "ChairActions.h"
#include "StripAudioActions.h"
#include "MasterAudioActions.h"
#include "GroupBusActions.h"
#include "ChairBusMigration.h"
#include "GroupBusCommandService.h"
#include "GroupBusJsHandlers.h"
#include "MessageRouter.h"
#include "MixerCommandService.h"
#include "MixerModel.h"
#include "PluginScanner.h"
#include "ProjectRestoreService.h"
#include "LegacyStripConversion.h"
#include "StateManager.h"
#include "StateBlobTypes.h"
#include "UndoManager.h"
#include "BridgeMapCommands.h"
#include "UndoActions.h"
#include "LuaParamJson.h"
#include "LuaAnnotator.h"
#include "ExpressionMapAnnotator.h"
#include "ProjectSettingsAction.h"
#include "MixerControlActions.h"
#include "RenderAheadEngine.h"
#include "RealtimeMixPrinter.h"
#include "NativePlugin/AudioConsumer.h"
#include "NoteStreamTracker.h"
#include "NoteInspection.h"
#include "MetronomeTempoTracker.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <iostream>
#include <stdexcept>

namespace {

void require(bool condition, const char *expression, int line) {
  if (!condition)
    throw std::runtime_error("line " + std::to_string(line) + ": " + expression);
}
#define REQUIRE(condition) require(bool(condition), #condition, __LINE__)

// An exact, MIDI-gated constant instrument or a gain/delay effect. The delay
// really delays samples, so latency tests cannot pass on metadata alone.
juce::PluginDescription description(bool instrument);

class SignalProcessor final : public juce::AudioPluginInstance {
public:
  inline static std::atomic<SignalProcessor *> lastCreated{nullptr};
  inline static int instancesCreated = 0;
  inline static int programQueries = 0;
  inline static int stateCaptures = 0;
  inline static int stateRestores = 0;
  inline static std::vector<std::pair<double, int>> preparations;
  bool counting = false;
  std::optional<juce::PluginDescription> requestedDescription;
  uint64_t frames = 0;
  std::function<void()> onProcess, onDestroy;
  std::function<void(const juce::MidiMessage &)> onMidi;
  ~SignalProcessor() override { if (onDestroy) onDestroy(); }
  SignalProcessor(bool instrument, float amount, int latency = 0,
                  int programCount = 1)
      : AudioPluginInstance(instrument
                           ? BusesProperties().withOutput(
                                 "Output", juce::AudioChannelSet::stereo(), true)
                           : BusesProperties()
                                 .withInput("Input", juce::AudioChannelSet::stereo(), true)
                                 .withOutput("Output", juce::AudioChannelSet::stereo(), true)),
        instrument_(instrument), amount_(amount),
        programBaseAmount_(amount), latency_(latency),
        programCount_(std::max(1, programCount)) {
    lastCreated.store(this);
    ++instancesCreated;
    setLatencySamples(latency);
  }
  const juce::String getName() const override { return "Deterministic signal"; }
  void fillInPluginDescription(juce::PluginDescription &result) const override {
    result = requestedDescription.value_or(description(instrument_));
  }
  void prepareToPlay(double rate, int block) override {
    preparations.emplace_back(rate, block);
    delay_.setSize(2, std::max(1, latency_));
    delay_.clear();
    position_ = 0;
    notes_.fill(false);
  }
  void releaseResources() override {}
  void processBlock(juce::AudioBuffer<float> &audio, juce::MidiBuffer &midi) override {
    if (onProcess) onProcess();
    auto event = midi.cbegin();
    for (int sample = 0; sample < audio.getNumSamples(); ++sample) {
      while (event != midi.cend() && (*event).samplePosition <= sample) {
        const auto message = (*event).getMessage();
        if (onMidi) onMidi(message);
        if (message.isNoteOn())
          notes_[message.getNoteNumber()] = true;
        else if (message.isNoteOff())
          notes_[message.getNoteNumber()] = false;
        else if (message.isAllNotesOff() || message.isAllSoundOff())
          notes_.fill(false);
        ++event;
      }
      const bool playing = std::any_of(notes_.begin(), notes_.end(),
                                       [](bool value) { return value; });
      for (int channel = 0; channel < audio.getNumChannels(); ++channel) {
        float value = instrument_ ? (counting ? amount_ * float(frames + sample + 1) : playing ? amount_ : 0.0f)
                                  : audio.getSample(channel, sample) * amount_;
        if (latency_ > 0) {
          const float delayed = delay_.getSample(channel, position_);
          delay_.setSample(channel, position_, value);
          value = delayed;
        }
        audio.setSample(channel, sample, value);
      }
      if (latency_ > 0)
        position_ = (position_ + 1) % latency_;
    }
    frames += audio.getNumSamples();
  }
  double getTailLengthSeconds() const override { return 0; }
  bool acceptsMidi() const override { return instrument_; }
  bool producesMidi() const override { return false; }
  bool isMidiEffect() const override { return false; }
  bool hasEditor() const override { return false; }
  juce::AudioProcessorEditor *createEditor() override { return nullptr; }
  int getNumPrograms() override { ++programQueries; return programCount_; }
  int getCurrentProgram() override { ++programQueries; return currentProgram_; }
  void setCurrentProgram(int index) override {
    if (index < 0 || index >= programCount_)
      return;
    currentProgram_ = index;
    amount_ = programBaseAmount_ * static_cast<float>(index + 1);
  }
  const juce::String getProgramName(int index) override {
    ++programQueries;
    return index >= 0 && index < programCount_
               ? "Program " + juce::String(index + 1)
               : juce::String{};
  }
  void changeProgramName(int, const juce::String &) override {}
  void getStateInformation(juce::MemoryBlock &state) override {
    ++stateCaptures;
    state.replaceAll(&amount_, sizeof(amount_));
  }
  void setStateInformation(const void *data, int size) override {
    ++stateRestores;
    if (size == sizeof(amount_))
      std::memcpy(&amount_, data, sizeof(amount_));
  }
private:
  bool instrument_;
  float amount_;
  float programBaseAmount_;
  int latency_, position_ = 0;
  int programCount_ = 1, currentProgram_ = 0;
  std::array<bool, 128> notes_{};
  juce::AudioBuffer<float> delay_;
};

juce::PluginDescription description(bool instrument) {
  juce::PluginDescription result;
  result.name = instrument ? "Test instrument" : "Test effect";
  result.pluginFormatName = "Test";
  result.uniqueId = instrument ? 101 : 102;
  result.isInstrument = instrument;
  result.numInputChannels = instrument ? 0 : 2;
  result.numOutputChannels = 2;
  return result;
}

// No vendor binaries or installed catalog required. Goes through JUCE's
// asynchronous format manager and the production HostedPluginSlot loader.
class TestPluginFormat final : public juce::AudioPluginFormat {
public:
  bool missingInstruments = false;
  bool missingEffects = false;
  bool defer = false;
  std::vector<std::function<void()>> pending;
  juce::String getName() const override { return "Test"; }
  void findAllTypesForFile(juce::OwnedArray<juce::PluginDescription> &, const juce::String &) override {}
  bool fileMightContainThisPluginType(const juce::String &) override { return true; }
  juce::String getNameOfPluginFromIdentifier(const juce::String &id) override { return id; }
  bool pluginNeedsRescanning(const juce::PluginDescription &) override { return false; }
  bool doesPluginStillExist(const juce::PluginDescription &) override { return true; }
  bool canScanForPlugins() const override { return false; }
  bool isTrivialToScan() const override { return true; }
  juce::StringArray searchPathsForPlugins(const juce::FileSearchPath &, bool, bool) override { return {}; }
  juce::FileSearchPath getDefaultLocationsToSearch() override { return {}; }
  bool requiresUnblockedMessageThreadDuringCreation(const juce::PluginDescription &) const override { return false; }
  void completeAll() {
    auto callbacks = std::move(pending);
    pending.clear();
    for (auto &callback : callbacks)
      callback();
  }
private:
  void createPluginInstance(const juce::PluginDescription &desc, double, int,
                            PluginCreationCallback callback) override {
    const bool missing = desc.isInstrument ? missingInstruments : missingEffects;
    auto create = [desc, missing, callback = std::move(callback)] {
      // Deliberately unlike any saved amount: ignoring setStateInformation
      // makes the rendered-audio comparisons fail.
      if (missing)
        callback(nullptr, "Intentionally unavailable test plug-in");
      else {
        auto processor = std::make_unique<SignalProcessor>(desc.isInstrument, 0.9375f);
        processor->requestedDescription = desc;
        callback(std::move(processor), {});
      }
    };
    if (defer)
      pending.push_back(std::move(create));
    else
      create();
  }
};

void pumpUntil(const std::function<bool()> &done) {
  const auto deadline = juce::Time::getMillisecondCounter() + 5000;
  while (!done() && juce::Time::getMillisecondCounter() < deadline)
    juce::MessageManager::getInstance()->runDispatchLoopUntil(5);
  REQUIRE(done());
}

void addEffect(fiddle::StripAudioEngine &engine, const juce::String &id,
               float amount, int latency = 0,
               fiddle::StripInsertPosition position = fiddle::StripInsertPosition::preFader) {
  fiddle::AudioInsertSnapshot slot;
  slot.slotId = id;
  slot.description = description(false);
  REQUIRE(engine.insertProcessor(slot, position, engine.insertCount(position),
                                  std::make_unique<SignalProcessor>(false, amount, latency)));
}

struct MixerFixture {
  static constexpr int blockSize = 64;
  static constexpr double sampleRate = 48000;
  fiddle::MixerModel mixer;
  fiddle::PluginScanner scanner; // Constructor does not scan or load vendor plug-ins.
  fiddle::UndoManager undo;
  fiddle::GroupBusCommandService commands{mixer, scanner, undo};
  fiddle::MessageRouter router;
  int changes = 0;
  fiddle::GroupBusJsHandlers handlers{
      router, commands, {{}, [this] { ++changes; }, {}}};
  double now = juce::Time::getMillisecondCounterHiRes();

  MixerFixture() {
    mixer.prepareToPlay(sampleRate, blockSize);
    handlers.registerHandlers();
  }
  juce::String instrument(float amount, int channel) {
    const auto id = mixer.addStrip();
    auto *strip = mixer.getStrip(id);
    strip->setInputAssignment(0, channel);
    juce::String error;
    REQUIRE(strip->installInstrumentProcessor(
        description(true), std::make_unique<SignalProcessor>(true, amount), error));
    return id;
  }
  void noteOn(int channel, double offsetMs = 0) {
    mixer.routeNoteEvent(0, channel, juce::MidiMessage::noteOn(1, 60, 1.0f),
                         now + offsetMs);
  }
  juce::AudioBuffer<float> render() {
    juce::AudioBuffer<float> audio(2, blockSize);
    audio.clear();
    mixer.processBlock(audio, now);
    now += 1000.0 * blockSize / sampleRate;
    return audio;
  }
  void expectLevel(float expected) {
    const auto audio = render();
    for (int channel = 0; channel < 2; ++channel)
      for (int sample = 0; sample < blockSize; ++sample)
        REQUIRE(std::abs(audio.getSample(channel, sample) - expected) < 0.00001f);
  }
};

void testChairBusesShareLayers(int workers) {
  MixerFixture f;
  f.mixer.setRenderWorkerCount(workers);
  const auto a = f.instrument(0.1f, 1), b = f.instrument(0.2f, 2), c = f.instrument(0.4f, 3);
  f.mixer.getStrip(a)->chairId = "violins";
  f.mixer.getStrip(b)->chairId = "violins";
  f.mixer.refreshAudioRouting();
  auto *chair = f.mixer.chairBusFor(a);
  REQUIRE(chair == f.mixer.chairBusFor(b) && chair != f.mixer.chairBusFor(c));
  REQUIRE(chair->id == "chair:violins" && chair->isChairBus());
  REQUIRE(f.mixer.getAllGroupBuses().empty()); // Chair buses are not audio buses.
  const auto strings = f.mixer.addGroupBus("Strings");
  addEffect(f.mixer.getGroupBus(strings)->audioEngine(), "double", 2.0f);
  REQUIRE(f.commands.setChairOutput(b, strings)); // Routes the whole chair.
  REQUIRE(f.mixer.stripOutputBusId(a) == strings);
  for (int channel : {1, 2, 3})
    f.noteOn(channel);
  f.expectLevel(1.0f); // (0.1 + 0.2) * 2 + 0.4
  // The chair fader is one gain after the layers, capped at +6 dB.
  REQUIRE(f.commands.setGroupBusGain(chair->id, juce::Decibels::gainToDecibels(0.5f)));
  f.expectLevel(0.7f);
  REQUIRE(f.commands.setGroupBusGain(chair->id, 12) && chair->gainDb() == 6.0f);
  REQUIRE(f.commands.setGroupBusGain(chair->id, 0));
  f.expectLevel(1.0f);
  // Chair inserts process the summed layers once.
  addEffect(chair->audioEngine(), "chair-fx", 0.5f);
  f.mixer.refreshAudioRouting();
  f.expectLevel(0.7f);
  REQUIRE(chair->audioEngine().remove("chair-fx"));
  f.mixer.refreshAudioRouting();
  // Chair mute and solo, combined with layer solo.
  REQUIRE(f.commands.setGroupBusMute(chair->id, true)); f.expectLevel(0.4f);
  REQUIRE(f.commands.setGroupBusMute(chair->id, false));
  REQUIRE(f.commands.setGroupBusSolo(chair->id, true)); f.expectLevel(0.6f);
  f.mixer.getStrip(a)->setSoloed(true); f.expectLevel(0.2f);
  f.mixer.getStrip(a)->setSoloed(false);
  REQUIRE(f.commands.setGroupBusSolo(chair->id, false)); f.expectLevel(1.0f);
  // Selected layers on one chair change it once; undo restores it.
  REQUIRE(f.commands.setChairsOutput({a, b, c}, ""));
  REQUIRE(f.mixer.stripOutputBusId(a).isEmpty() && f.mixer.stripOutputBusId(c).isEmpty());
  f.expectLevel(0.7f);
  REQUIRE(f.undo.undo() && f.mixer.stripOutputBusId(b) == strings);
  f.expectLevel(1.0f);
  // The chair strip addresses its chair by the chair bus ID.
  REQUIRE(!f.commands.setChairOutput(chair->id, strings)); // Unchanged: no undo step.
  REQUIRE(f.commands.setChairOutput(chair->id, ""));
  REQUIRE(f.mixer.stripOutputBusId(a).isEmpty());
  REQUIRE(f.commands.setChairsOutput({chair->id, c}, strings));
  REQUIRE(f.mixer.stripOutputBusId(a) == strings && f.mixer.stripOutputBusId(c) == strings);
  REQUIRE(f.undo.undo() && f.mixer.stripOutputBusId(c).isEmpty());
  REQUIRE(f.undo.undo() && f.mixer.stripOutputBusId(a) == strings);
  REQUIRE(f.commands.addChairSend(chair->id, strings) && chair->sends.size() == 1);
  REQUIRE(f.commands.removeChairSend(chair->id, chair->sends.front().id) && chair->sends.empty());
  REQUIRE(f.commands.addGroupBus("Winds", {chair->id}));
  REQUIRE(f.mixer.stripOutputBusId(b) != strings && f.mixer.stripOutputBusId(b).isNotEmpty());
  REQUIRE(f.undo.undo() && f.mixer.stripOutputBusId(b) == strings);
  f.expectLevel(1.0f);
  // A chair bus is neither an audio bus to manage nor a destination.
  REQUIRE(!f.commands.removeGroupBus(chair->id));
  REQUIRE(!f.commands.renameGroupBus(chair->id, "Renamed"));
  REQUIRE(!f.commands.setChairOutput(c, chair->id));
  REQUIRE(!f.commands.addChairSend(c, chair->id));
  // The chair bus outlives its layers, keeping its settings.
  f.mixer.removeStrip(a);
  f.mixer.removeStrip(b);
  REQUIRE(f.mixer.getGroupBus("chair:violins")->directOutputBusId == strings);
  f.expectLevel(0.4f);
}

void testChairBusLatencyAlignsChairs(int workers) {
  MixerFixture f;
  f.mixer.setRenderWorkerCount(workers);
  const auto a = f.instrument(0.1f, 1);
  f.instrument(0.4f, 2);
  auto *chair = f.mixer.chairBusFor(a);
  addEffect(chair->audioEngine(), "look-ahead", 1.0f, 40);
  const auto strings = f.mixer.addGroupBus("Strings");
  addEffect(f.mixer.getGroupBus(strings)->audioEngine(), "bus-fx", 1.0f, 8);
  REQUIRE(f.commands.setChairOutput(a, strings));
  f.mixer.refreshAudioRouting();
  REQUIRE(std::abs(f.mixer.maximumPathLatencyMs() - 1000.0 * 48 / 48000) < 1e-6);
  f.noteOn(1, 10);
  f.noteOn(2, 10);
  // Both chairs arrive together: the level steps from silence to their sum.
  bool started = false;
  for (int block = 0; block < 24; ++block) {
    const auto audio = f.render();
    for (int i = 0; i < audio.getNumSamples(); ++i) {
      const float value = audio.getSample(0, i);
      started |= value != 0;
      if (started) REQUIRE(std::abs(value - 0.5f) < 1e-5f);
    }
  }
  REQUIRE(started);
}

void testPluginsFollowDoricoTransport(int workers, int stripLatency) {
  // A plug-in's playhead sits where the MIDI it receives belongs on the score:
  // still before the run's first notes, running with them, resting after the
  // stop. A strip's latency advances both alike (docs/host-transport.md).
  auto &transport = fiddle::hostTransport();
  transport.reset();
  transport.setTempo(90.0, 3, 4);
  MixerFixture f;
  f.mixer.setRenderWorkerCount(workers);
  const auto id = f.instrument(0.1f, 1);
  auto *processor = SignalProcessor::lastCreated.load();
  f.instrument(0.2f, 2); // a second layer, so helpers render strips
  REQUIRE(processor != nullptr && processor != SignalProcessor::lastCreated.load());
  if (stripLatency > 0)
    addEffect(f.mixer.getStrip(id)->audioEngine(), "look-ahead", 1.0f, stripLatency);
  f.mixer.refreshAudioRouting();
  std::vector<juce::AudioPlayHead::PositionInfo> seen;
  std::optional<juce::AudioPlayHead::PositionInfo> atNote;
  processor->onProcess = [&] {
    auto *playHead = processor->getPlayHead();
    REQUIRE(playHead != nullptr);
    seen.push_back(*playHead->getPosition());
  };
  processor->onMidi = [&](const juce::MidiMessage &message) {
    if (message.isNoteOn()) atNote = seen.back();
  };
  constexpr double blockMs = 1000.0 * MixerFixture::blockSize / MixerFixture::sampleRate;
  std::vector<double> blockTimes; // as render() steps them
  for (double t = f.now; blockTimes.size() < 20; t += blockMs) blockTimes.push_back(t);
  const double startMs = blockTimes[10], stopMs = blockTimes[15];
  transport.start(startMs, 2.0);
  transport.stop(stopMs);
  f.mixer.routeNoteEvent(0, 1, juce::MidiMessage::noteOn(1, 60, 1.0f), startMs);
  for (int block = 0; block < 20; ++block) f.render();
  REQUIRE(seen.size() == 20);
  const double advanceMs = 1000.0 * stripLatency / MixerFixture::sampleRate;
  for (int block = 0; block < 20; ++block) {
    const auto &position = seen[size_t(block)];
    const double at = blockTimes[size_t(block)] + advanceMs;
    // A block overlapping the run plays, counted from the run's start.
    const bool playing = at + blockMs > startMs && at < stopMs;
    REQUIRE(position.getIsPlaying() == playing);
    const double seconds = 2.0 + ((playing ? at : std::clamp(at, startMs, stopMs)) - startMs) / 1000.0;
    REQUIRE(std::abs(*position.getTimeInSeconds() - seconds) < 1e-9);
    REQUIRE(*position.getTimeInSamples() == std::llround(seconds * MixerFixture::sampleRate));
    REQUIRE(std::abs(*position.getBpm() - 90.0) < 1e-9);
    REQUIRE(std::abs(*position.getPpqPosition() - seconds * 1.5) < 1e-9);
    REQUIRE(position.getTimeSignature()->numerator == 3);
  }
  // The run's first note arrives in a block that plays from the run's start.
  REQUIRE(atNote.has_value() && atNote->getIsPlaying());
  REQUIRE(std::abs(*atNote->getTimeInSeconds() - 2.0) < blockMs / 1000.0);
  transport.reset();
}

void testInsertsSeeTheirInputsScoreTime(int workers) {
  // Each effect's playhead names the score time of the audio reaching it:
  // after earlier latency in its rack, and ahead by any latency after it.
  auto &transport = fiddle::hostTransport();
  transport.reset();
  MixerFixture f;
  f.mixer.setRenderWorkerCount(workers);
  const auto id = f.instrument(0.1f, 1);
  auto *instrument = SignalProcessor::lastCreated.load();
  f.instrument(0.2f, 2);
  auto *strip = f.mixer.getStrip(id);
  addEffect(strip->audioEngine(), "look-ahead", 1.0f, 48);
  addEffect(strip->audioEngine(), "after-look-ahead", 1.0f);
  auto *stripInsert = SignalProcessor::lastCreated.load();
  auto *chair = f.mixer.chairBusFor(id);
  addEffect(chair->audioEngine(), "chair-fx", 1.0f, 24);
  auto *chairInsert = SignalProcessor::lastCreated.load();
  const auto strings = f.mixer.addGroupBus("Strings");
  addEffect(f.mixer.getGroupBus(strings)->audioEngine(), "bus-fx", 1.0f, 12);
  auto *busInsert = SignalProcessor::lastCreated.load();
  REQUIRE(f.commands.setChairOutput(id, strings));
  f.mixer.refreshAudioRouting();
  std::map<SignalProcessor *, std::vector<double>> seconds;
  for (auto *processor : {instrument, stripInsert, chairInsert, busInsert})
    processor->onProcess = [&seconds, processor] {
      const auto position = *processor->getPlayHead()->getPosition();
      REQUIRE(position.getIsPlaying());
      seconds[processor].push_back(*position.getTimeInSeconds());
    };
  // A run long under way: every block plays.
  transport.start(f.now - 1000.0, 10.0);
  for (int block = 0; block < 4; ++block) f.render();
  const auto aheadOfBus = [&](SignalProcessor *processor, int samples) {
    REQUIRE(seconds[processor].size() == 4);
    for (size_t block = 0; block < 4; ++block)
      REQUIRE(std::abs(seconds[processor][block] - seconds[busInsert][block] -
                       samples / MixerFixture::sampleRate) < 1e-9);
  };
  aheadOfBus(busInsert, 0);
  aheadOfBus(chairInsert, 24);     // ahead by its own rack
  aheadOfBus(instrument, 48 + 24); // ahead by its strip rack and chair rack
  aheadOfBus(stripInsert, 24);     // after the 48-sample look-ahead
  transport.reset();
}

void testTransportKeepsRunsStillToBeRendered() {
  // Presentation times run up to the playback delay ahead, so a quick stop
  // and restart publishes the next run before the last one is rendered.
  fiddle::HostTransport transport;
  auto at = [&](double ms) { return transport.at(ms, 1.0); };
  REQUIRE(!at(0).playing && at(0).seconds == 0.0);
  transport.start(100.0, 2.0);
  transport.stop(200.0);
  transport.start(300.0, 10.0);
  REQUIRE(!at(50).playing && std::abs(at(50).seconds - 2.0) < 1e-12);
  REQUIRE(at(150).playing && std::abs(at(150).seconds - 2.05) < 1e-12);
  REQUIRE(!at(250).playing && std::abs(at(250).seconds - 2.1) < 1e-12);
  REQUIRE(at(299.5).playing && std::abs(at(299.5).seconds - 9.9995) < 1e-12);
  REQUIRE(at(400).playing && std::abs(at(400).seconds - 10.1) < 1e-12);
  // A start without a stop ends the run before it.
  transport.start(500.0, 20.0);
  REQUIRE(at(450).playing && std::abs(at(450).seconds - 10.15) < 1e-12);
  REQUIRE(at(600).playing && std::abs(at(600).seconds - 20.1) < 1e-12);
  // Older runs fall away; the oldest kept one still answers for earlier blocks.
  for (int run = 0; run < fiddle::HostTransport::kRuns; ++run)
    transport.start(1000.0 + 100.0 * run, 30.0 + run);
  REQUIRE(!at(0).playing && std::abs(at(0).seconds - 30.0) < 1e-12);
  REQUIRE(at(1050).playing && std::abs(at(1050).seconds - 30.05) < 1e-12);
}

void testPluginMidiChannelRemapsWhatThePluginReceives() {
  // A layer can send its plug-in a fixed channel instead of Dorico's, for
  // plug-ins that only listen on channel 1 (docs/plugin-midi-channel.md).
  MixerFixture f;
  const auto id = f.instrument(0.1f, 15);
  auto *processor = SignalProcessor::lastCreated.load();
  std::vector<int> channels;
  processor->onMidi = [&](const juce::MidiMessage &message) {
    // Not the all-notes-off a channel change sends on every channel.
    if (message.isNoteOn() || message.isControllerOfType(1)) channels.push_back(message.getChannel());
  };
  const auto play = [&](int channel) {
    channels.clear();
    f.mixer.routeNoteEvent(0, 15, juce::MidiMessage::noteOn(channel, 60, 1.0f), f.now);
    f.mixer.getStrip(id)->addDelayedMessage(f.now, juce::MidiMessage::controllerEvent(channel, 1, 64));
    for (int block = 0; block < 4; ++block) f.render();
  };
  play(15);
  REQUIRE(!channels.empty() && std::all_of(channels.begin(), channels.end(), [](int c) { return c == 15; }));

  fiddle::UndoManager undo;
  REQUIRE(undo.perform(std::make_unique<fiddle::SetPluginMidiChannelAction>(f.mixer, id, 0, 1)));
  REQUIRE(f.mixer.getStrip(id)->pluginMidiChannel() == 1);
  play(15);
  REQUIRE(!channels.empty() && std::all_of(channels.begin(), channels.end(), [](int c) { return c == 1; }));

  undo.undo();
  REQUIRE(f.mixer.getStrip(id)->pluginMidiChannel() == 0);
  play(15);
  REQUIRE(!channels.empty() && std::all_of(channels.begin(), channels.end(), [](int c) { return c == 15; }));
}

void testPositionsCountStreamFramesNotClockTime(int workers, int stripLatency) {
  // Presentation times follow Dorico's clock and wander by a few samples per
  // block. With stream frames, positions still step by exactly one block,
  // so a timeline-following plug-in never sees a relocation
  // (docs/host-transport.md).
  auto &transport = fiddle::hostTransport();
  transport.reset();
  MixerFixture f;
  f.mixer.setRenderWorkerCount(workers);
  const auto id = f.instrument(0.1f, 1);
  auto *processor = SignalProcessor::lastCreated.load();
  f.instrument(0.2f, 2);
  if (stripLatency > 0)
    addEffect(f.mixer.getStrip(id)->audioEngine(), "look-ahead", 1.0f, stripLatency);
  f.mixer.refreshAudioRouting();
  std::vector<juce::AudioPlayHead::PositionInfo> seen;
  processor->onProcess = [&] { seen.push_back(*processor->getPlayHead()->getPosition()); };
  constexpr int block = MixerFixture::blockSize;
  constexpr double rate = MixerFixture::sampleRate;
  constexpr double blockMs = 1000.0 * block / rate;
  const int64_t firstFrame = 480000;
  const double firstMs = f.now;
  // The run starts 10 blocks in, mid-block, at score time 2 s.
  const int64_t startFrame = firstFrame + 10 * block + 17;
  transport.start(firstMs + (startFrame - firstFrame) * 1000.0 / rate, 2.0, {startFrame, 1});
  const int64_t stopFrame = startFrame + 30 * block;
  transport.stop(firstMs + (stopFrame - firstFrame) * 1000.0 / rate, {stopFrame, 1});
  for (int i = 0; i < 50; ++i) {
    juce::AudioBuffer<float> audio(2, block);
    audio.clear();
    const double jitterMs = ((i * 7) % 5 - 2) * 0.05; // up to 2 samples either way
    f.mixer.processBlock(audio, firstMs + i * blockMs + jitterMs, nullptr,
                       {firstFrame + int64_t(i) * block, 1});
  }
  REQUIRE(seen.size() == 50);
  const int64_t startSample = std::llround(2.0 * rate);
  for (int i = 0; i < 50; ++i) {
    const int64_t frame = firstFrame + int64_t(i) * block + stripLatency;
    const bool playing = frame + block > startFrame && frame < stopFrame;
    REQUIRE(seen[size_t(i)].getIsPlaying() == playing);
    const int64_t expected = playing ? startSample + (frame - startFrame)
                             : frame < startFrame ? startSample
                                                  : startSample + (stopFrame - startFrame);
    REQUIRE(*seen[size_t(i)].getTimeInSamples() == expected);
    REQUIRE(std::abs(*seen[size_t(i)].getTimeInSeconds() - double(expected) / rate) < 1e-12);
    if (i > 0 && playing && seen[size_t(i - 1)].getIsPlaying())
      REQUIRE(*seen[size_t(i)].getTimeInSamples() - *seen[size_t(i - 1)].getTimeInSamples() == block);
  }
  transport.reset();
}

void testFramedRunsFallBackWithoutFrames() {
  // A block with no stream frame (a test, a preview) still gets a position
  // from presentation time, and a run without frames ignores block frames.
  fiddle::HostTransport transport;
  transport.start(100.0, 2.0, {4800, 1});
  REQUIRE(transport.at(150.0, 1.0).playing);
  REQUIRE(std::abs(transport.at(150.0, 1.0).seconds - 2.05) < 1e-12);
  REQUIRE(!transport.at(150.0, 1.0).samples);
  fiddle::HostTransport unframed;
  unframed.start(100.0, 2.0);
  const auto position = unframed.at({150.0, 1.0, {999999, 1}, 48, 48000.0});
  REQUIRE(position.playing && !position.samples && std::abs(position.seconds - 2.05) < 1e-12);
  // A framed run stopped by a disconnect without a frame falls back as a whole.
  transport.stop(200.0);
  REQUIRE(!transport.at({250.0, 1.0, {4800 + 7200, 1}, 48, 48000.0}).playing);
}

void testFramesCompareOnlyWithinAStream() {
  // A device restart starts a new render stream whose frames count from its
  // own start. A run anchored in the old stream uses presentation time for
  // the new stream's blocks, and a stop in the new stream ends it by time.
  constexpr double rate = 48000.0;
  fiddle::HostTransport transport;
  transport.start(100.0, 2.0, {4800, 1});
  const auto old = transport.at({150.3, 1.0, {4800 + 2400, 1}, 48, rate});
  REQUIRE(old.playing && old.samples && *old.samples == 96000 + 2400);
  // Frame 96 of the new stream is before the run's start frame, but not
  // comparable with it.
  const auto fresh = transport.at({150.3, 1.0, {96, 2}, 48, rate});
  REQUIRE(fresh.playing && !fresh.samples && std::abs(fresh.seconds - 2.0503) < 1e-9);
  transport.stop(200.0, {96 + 2400, 2});
  const auto rested = transport.at({250.0, 1.0, {300, 2}, 48, rate});
  REQUIRE(!rested.playing && std::abs(rested.seconds - 2.1) < 1e-12);
  const auto late = transport.at({150.0, 1.0, {4800 + 2400, 1}, 48, rate});
  REQUIRE(late.playing && !late.samples && std::abs(late.seconds - 2.05) < 1e-12);
  // The next run starts in the new stream and counts its frames.
  transport.start(300.0, 5.0, {5000, 2});
  const auto next = transport.at({350.0, 1.0, {5000 + 480, 2}, 48, rate});
  REQUIRE(next.playing && next.samples && *next.samples == 240000 + 480);
}

void testChairRoutingMigration() {
  int next = 0;
  const auto newId = [&next] { return juce::String("new-") + juce::String(++next); };
  using fiddle::AudioSend;
  // One layer, or layers that agree, carry over exactly.
  auto result = fiddle::migrateChairRouting({{"strings", {{"s", "verb", -6, true, true}}}}, newId);
  REQUIRE(result.exact && result.output == "strings" && result.sends.size() == 1);
  REQUIRE(result.sends.front().id == "s" && result.sends.front().showOnStrip);
  result = fiddle::migrateChairRouting({{"strings", {{"s1", "verb", -6, true}}},
                                        {"strings", {{"s2", "verb", -6, true}}}}, newId);
  REQUIRE(result.exact && result.sends.size() == 1 && result.sends.front().id == "s1");
  // The most common output wins; Master wins a tie.
  result = fiddle::migrateChairRouting({{"a", {}}, {"b", {}}, {"b", {}}}, newId);
  REQUIRE(!result.exact && result.output == "b");
  result = fiddle::migrateChairRouting({{"a", {}}, {"", {}}}, newId);
  REQUIRE(!result.exact && result.output.isEmpty());
  // A send only some layers had, or that differed, takes the loudest enabled one.
  result = fiddle::migrateChairRouting({{"", {{"x", "verb", -3, false}}},
                                        {"", {{"y", "verb", -12, true, false, true}}},
                                        {"", {}}}, newId);
  REQUIRE(!result.exact && result.sends.size() == 1);
  REQUIRE(result.sends.front().id == "y" && result.sends.front().gainDb == -12 &&
          result.sends.front().enabled && result.sends.front().preFader);
  // Send IDs stay unique across destinations.
  result = fiddle::migrateChairRouting({{"", {{"same", "verb", 0, true}}},
                                        {"", {{"same", "delay", 0, true}}}}, newId);
  REQUIRE(result.sends.size() == 2 && result.sends[0].id == "same" && result.sends[1].id == "new-1");
  REQUIRE(fiddle::migrateChairRouting({}, newId).output.isEmpty());
}

void testMeterOnlySnapshots() {
  MixerFixture f;
  const auto a = f.instrument(0.1f, 1);
  const auto b = f.instrument(0.2f, 2);
  REQUIRE(f.commands.addGroupBus("Strings", {a}));
  const auto busId = f.mixer.getAllGroupBuses().front()->id;
  f.noteOn(1);
  f.noteOn(2);
  f.expectLevel(0.3f);
  const auto programs = SignalProcessor::programQueries;
  const auto captures = SignalProcessor::stateCaptures;
  const auto snapshot = f.mixer.meterLevels();
  REQUIRE(snapshot.getDynamicObject()->getProperties().size() == 8);
  REQUIRE(snapshot["strips"].getDynamicObject()->getProperties().size() == 2);
  REQUIRE(snapshot["buses"].getDynamicObject()->getProperties().size() == 1);
  REQUIRE(static_cast<double>(snapshot["strips"][juce::Identifier(a)][0]) == f.mixer.getStrip(a)->peakDb());
  REQUIRE(static_cast<double>(snapshot["strips"][juce::Identifier(a)][1]) == f.mixer.getStrip(a)->peakHoldDb());
  REQUIRE(static_cast<double>(snapshot["buses"][juce::Identifier(busId)][0]) == f.mixer.getGroupBus(busId)->peakDb());
  REQUIRE(static_cast<double>(snapshot["buses"][juce::Identifier(busId)][1]) == f.mixer.getGroupBus(busId)->peakHoldDb());
  REQUIRE(static_cast<double>(snapshot["masterPeakDb"]) == f.mixer.masterAudio().peakDb());
  const auto stereo = snapshot["stereoStrips"][juce::Identifier(a)];
  REQUIRE(stereo.isArray() && stereo.size() == 6);
  REQUIRE(static_cast<float>(stereo[0]) == f.mixer.getStrip(a)->meter().peak(0));
  REQUIRE(static_cast<float>(stereo[2]) == f.mixer.getStrip(a)->meter().peak(1));
  REQUIRE(!static_cast<bool>(stereo[4]) && !static_cast<bool>(stereo[5]));
  REQUIRE(snapshot["stereoBuses"][juce::Identifier(busId)].size() == 6);
  REQUIRE(snapshot["master"].size() == 6);
  REQUIRE(snapshot["loudness"].hasProperty("integrated"));
  for (int i = 0; i < 100; ++i) {
    const auto json = juce::JSON::toString(f.mixer.meterLevels(), true);
    REQUIRE(!json.contains("pluginUid") && !json.contains("gainDb"));
  }
  REQUIRE(SignalProcessor::programQueries == programs);
  REQUIRE(SignalProcessor::stateCaptures == captures);
  f.mixer.removeStrip(b);
  REQUIRE(!f.mixer.meterLevels()["strips"].hasProperty(b));
  REQUIRE(!f.mixer.meterLevels()["stereoStrips"].hasProperty(b));
  // Demonstrate the test detects the old full-state path's program queries.
  const auto full = f.mixer.toJson();
  REQUIRE(full.isNotEmpty() && SignalProcessor::programQueries > programs);

  // While the renderer idles, meters keep falling (peak 20 dB/s, hold 3 dB/s)
  // instead of freezing where playback stopped.
  auto &meter = f.mixer.getStrip(a)->meter();
  const float peak = meter.peak(0), hold = meter.hold(0);
  const float busPeak = f.mixer.getGroupBus(busId)->meter().peak(0);
  const float masterPeak = f.mixer.masterAudio().meter().peak(0);
  REQUIRE(peak > -60.0f && hold > -60.0f && masterPeak > -60.0f);
  f.mixer.decayMeters(0.5);
  REQUIRE(std::abs(meter.peak(0) - (peak - 10.0f)) < 0.1f);
  REQUIRE(std::abs(meter.hold(0) - (hold - 1.5f)) < 0.1f);
  REQUIRE(f.mixer.getGroupBus(busId)->meter().peak(0) < busPeak - 9.0f);
  REQUIRE(f.mixer.masterAudio().meter().peak(0) < masterPeak - 9.0f);
  for (int i = 0; i < 60; ++i) f.mixer.decayMeters(1.0);
  REQUIRE(meter.peak(0) == -120.0f && meter.hold(0) == -120.0f);
  REQUIRE(f.mixer.masterAudio().meter().hold(0) == -120.0f);
}

void testPluginTimingAndReprepare() {
  MixerFixture f;
  const auto a = f.instrument(0.1f, 1);
  const auto b = f.instrument(0.2f, 2);
  REQUIRE(f.commands.addGroupBus("Strings", {a}));
  auto *bus = f.mixer.getAllGroupBuses().front();
  addEffect(f.mixer.getStrip(a)->audioEngine(), "strip-timed", 2.0f);
  addEffect(bus->audioEngine(), "bus-timed", 0.5f);
  fiddle::MasterInsertSnapshot master;
  master.slotId = "master-timed";
  master.description = description(false);
  REQUIRE(f.mixer.masterAudio().insertProcessor(master, 0, std::make_unique<SignalProcessor>(false, 1.0f)));
  f.noteOn(1); f.noteOn(2);
  for (int i = 0; i < 200; ++i) {
    fiddle::PluginRenderDiagnostics::beginBlock();
    f.expectLevel(0.3f);
    REQUIRE(fiddle::PluginRenderDiagnostics::blockWorkMs() >= 0);
  }
  const auto programs = SignalProcessor::programQueries;
  const auto captures = SignalProcessor::stateCaptures;
  auto rows = f.mixer.pluginTimings(juce::Time::getMillisecondCounterHiRes());
  REQUIRE(rows.isArray() && rows.size() == 5); // two instruments + strip/bus/master FX
  for (const auto &row : *rows.getArray()) {
    REQUIRE(static_cast<juce::int64>(row["calls"]) > 0);
    REQUIRE(static_cast<int>(row["blockSize"]) == 64);
    REQUIRE(static_cast<double>(row["sampleRate"]) == 48000);
    REQUIRE(static_cast<double>(row["maxMs"]) >= static_cast<double>(row["averageMs"]));
  }
  for (int i = 0; i < 100; ++i)
    REQUIRE(juce::JSON::toString(f.mixer.pluginTimings(f.now)).isNotEmpty());
  REQUIRE(SignalProcessor::programQueries == programs && SignalProcessor::stateCaptures == captures);
  // Scalar/session persistence may use cached bytes. Explicit saves first
  // refresh every cache under the processing gate, then use this path.
  (void)f.mixer.masterAudio().snapshotAll(false);
  (void)f.mixer.getStrip(a)->audioEngine().snapshotAll(false);
  (void)bus->audioEngine().snapshotAll(false);
  REQUIRE(SignalProcessor::stateCaptures == captures);

  SignalProcessor::preparations.clear();
  f.mixer.prepareToPlay(96000, 1024);
  REQUIRE(SignalProcessor::preparations.size() == 5);
  for (const auto &prepared : SignalProcessor::preparations)
    REQUIRE(prepared.first == 96000 && prepared.second == 1024);
  f.noteOn(1); f.noteOn(2);
  for (int i = 0; i < 30; ++i) {
    juce::AudioBuffer<float> audio(2, 1024); audio.clear();
    f.mixer.processBlock(audio, f.now);
    f.now += 1000.0 * 1024 / 96000;
    REQUIRE(std::abs(audio.getSample(0, 1023) - 0.3f) < 0.00001f);
  }
  rows = f.mixer.pluginTimings(juce::Time::getMillisecondCounterHiRes());
  for (const auto &row : *rows.getArray()) {
    REQUIRE(static_cast<int>(row["blockSize"]) == 1024);
    REQUIRE(static_cast<double>(row["sampleRate"]) == 96000);
  }
  REQUIRE(f.mixer.getStrip(a)->audioEngine().setBypassed("strip-timed", true));
  rows = f.mixer.pluginTimings(f.now);
  bool bypassFound = false;
  for (const auto &row : *rows.getArray())
    if (row["id"].toString() == "strip-timed") bypassFound = static_cast<bool>(row["bypassed"]);
  REQUIRE(bypassFound);
  f.mixer.removeStrip(b);
  REQUIRE(f.mixer.pluginTimings(f.now).size() == 4);
}

void testProductionRoutingAndAudibility() {
  MixerFixture f;
  const auto a = f.instrument(0.1f, 1);
  const auto b = f.instrument(0.2f, 2);
  const auto c = f.instrument(0.4f, 3);
  REQUIRE(f.commands.addGroupBus("Strings", {a, b}));
  const auto bus = f.mixer.getAllGroupBuses().front()->id;
  addEffect(f.mixer.getGroupBus(bus)->audioEngine(), "double", 2.0f);
  for (int channel = 1; channel <= 3; ++channel)
    f.noteOn(channel);
  f.expectLevel(1.0f); // (0.1 + 0.2) * 2 + 0.4: no duplicate direct path.
  REQUIRE(f.commands.setChairsOutput({a, b}, ""));
  REQUIRE(f.mixer.stripOutputBusId(a).isEmpty());
  REQUIRE(f.mixer.stripOutputBusId(b).isEmpty());
  f.expectLevel(0.7f);
  REQUIRE(f.undo.undo());
  REQUIRE(f.mixer.stripOutputBusId(a) == bus);
  REQUIRE(f.mixer.stripOutputBusId(b) == bus);
  f.expectLevel(1.0f);
  REQUIRE(f.undo.redo());
  f.expectLevel(0.7f);
  REQUIRE(f.undo.undo());
  f.expectLevel(1.0f);
  REQUIRE(!f.commands.setChairsOutput({a, "missing"}, ""));
  REQUIRE(!f.commands.setChairsOutput({a, a}, ""));
  REQUIRE(f.mixer.stripOutputBusId(a) == bus);
  REQUIRE(!f.commands.setChairOutput(a, "nonexistent"));
  REQUIRE(f.mixer.stripOutputBusId(a) == bus);
  REQUIRE(f.commands.setGroupBusMute(bus, true));
  f.expectLevel(0.4f);
  REQUIRE(f.commands.setGroupBusMute(bus, false));
  REQUIRE(f.commands.setGroupBusSolo(bus, true));
  f.expectLevel(0.6f);
  REQUIRE(f.commands.setGroupBusSolo(bus, false));
  f.mixer.getStrip(a)->setSoloed(true);
  f.expectLevel(0.2f);
  f.mixer.getStrip(a)->setSoloed(false);
  f.mixer.getStrip(b)->setActive(false);
  f.expectLevel(0.6f);
  f.mixer.getStrip(b)->setActive(true);
  f.mixer.getStrip(a)->setMuted(true);
  f.expectLevel(0.8f);
  f.mixer.getStrip(a)->setMuted(false);
  f.mixer.masterAudio().setGainDb(juce::Decibels::gainToDecibels(0.5f));
  f.expectLevel(0.5f);
  REQUIRE(f.mixer.stripOutputBusId(c).isEmpty());
}

void testBusRemovalThroughUiCommandsAndUndo() {
  MixerFixture f;
  const auto a = f.instrument(0.1f, 1);
  const auto b = f.instrument(0.2f, 2);
  REQUIRE(f.commands.addGroupBus("First", {}));
  REQUIRE(f.commands.addGroupBus("Strings", {a, b}));
  const auto bus = f.mixer.getAllGroupBuses().back()->id;
  addEffect(f.mixer.getGroupBus(bus)->audioEngine(), "double", 2.0f);
  f.noteOn(1);
  f.noteOn(2);
  f.expectLevel(0.6f);
  // Exercise the same message -> handler -> service -> undo action used by UI.
  for (int iteration = 0; iteration < 20; ++iteration) {
    juce::Array<juce::var> args{bus};
    REQUIRE(f.router.handleMessage("removeGroupBus", juce::var(args)));
    REQUIRE(f.changes == iteration + 1);
    REQUIRE(f.mixer.getGroupBus(bus) == nullptr);
    REQUIRE(f.mixer.stripOutputBusId(a).isEmpty());
    REQUIRE(f.mixer.stripOutputBusId(b).isEmpty());
    f.expectLevel(0.3f);
    REQUIRE(f.undo.undo());
    REQUIRE(f.mixer.groupBusIndex(bus) == 1);
    REQUIRE(f.mixer.stripOutputBusId(a) == bus);
    REQUIRE(f.mixer.stripOutputBusId(b) == bus);
    REQUIRE(f.mixer.getGroupBus(bus)->audioEngine().snapshot("double").has_value());
    f.expectLevel(0.6f);
    REQUIRE(f.undo.redo());
    f.expectLevel(0.3f);
    REQUIRE(f.undo.undo());
    f.expectLevel(0.6f);
  }
}

void testPostFaderSends(int workers) {
  MixerFixture f;
  f.mixer.setRenderWorkerCount(workers);
  const auto a = f.instrument(0.1f, 1), b = f.instrument(0.2f, 2);
  const auto group = f.mixer.addGroupBus("Strings");
  const auto reverb = f.mixer.addGroupBus("Reverb");
  REQUIRE(f.commands.setChairOutput(a, group));
  addEffect(f.mixer.getGroupBus(reverb)->audioEngine(), "wet", 2.0f);
  addEffect(f.mixer.getStrip(a)->audioEngine(), "post", 2.0f, 0, fiddle::StripInsertPosition::postFader);
  auto *strip = f.mixer.getStrip(a);
  strip->setGainDb(juce::Decibels::gainToDecibels(0.5f));
  REQUIRE(f.router.handleMessage("addChairSend", juce::var(juce::Array<juce::var>{a, reverb})));
  const auto send = f.mixer.stripSends(a).front().id;
  REQUIRE(!f.mixer.stripSends(a).front().showOnStrip);
  REQUIRE(!f.commands.setChairSendVisible(a, "missing", true));
  REQUIRE(f.commands.setChairSendVisible(a, send, true));
  REQUIRE(f.mixer.stripSends(a).front().showOnStrip);
  REQUIRE(f.undo.undo() && !f.mixer.stripSends(a).front().showOnStrip);
  REQUIRE(f.undo.redo() && f.mixer.stripSends(a).front().showOnStrip);
  REQUIRE(!f.commands.setChairSendVisible(a, send, true));
  REQUIRE(f.commands.updateChairSend(a, send, reverb, 0, true));
  REQUIRE(f.mixer.stripSends(a).front().showOnStrip);
  REQUIRE(f.commands.addChairSend(b, reverb));
  REQUIRE(f.commands.updateChairSend(b, f.mixer.stripSends(b).front().id, reverb, 0, true));
  f.noteOn(1); f.noteOn(2);
  f.expectLevel(0.9f); // dry .1 + .2, wet (.1 + .2) * 2; strip FX applied once.
  REQUIRE(f.commands.setGroupBusSolo(group, true));
  f.expectLevel(0.3f); // solo-safe return, but no leakage from the other source.
  REQUIRE(f.commands.setGroupBusSolo(group, false));
  REQUIRE(f.commands.setGroupBusSolo(reverb, true));
  f.expectLevel(0.6f); // wet-only audition.
  REQUIRE(f.commands.setGroupBusSolo(reverb, false));
  strip->setSoloed(true); f.expectLevel(0.3f);
  strip->setSoloed(false);
  strip->setMuted(true); f.expectLevel(0.6f);
  strip->setMuted(false);
  strip->setActive(false); f.expectLevel(0.6f);
  strip->setActive(true);
  REQUIRE(f.commands.updateChairSend(a, send, reverb, 0, false));
  f.expectLevel(0.7f);
  REQUIRE(f.undo.undo()); f.expectLevel(0.9f);
  REQUIRE(f.undo.redo()); f.expectLevel(0.7f);
  REQUIRE(f.undo.undo());
  REQUIRE(f.commands.setGroupBusMute(reverb, true)); f.expectLevel(0.3f);
  REQUIRE(f.commands.setGroupBusMute(reverb, false));
  REQUIRE(f.commands.removeGroupBus(reverb));
  REQUIRE(f.mixer.stripSends(a).empty() && f.mixer.stripSends(b).empty());
  REQUIRE(f.mixer.stripOutputBusId(a) == group);
  f.expectLevel(0.3f);
  REQUIRE(f.undo.undo()); f.expectLevel(0.9f);
  REQUIRE(f.mixer.stripSends(a).front().id == send);
  REQUIRE(f.mixer.stripSends(a).front().showOnStrip);
  REQUIRE(!f.commands.addChairSend(a, reverb));
  REQUIRE(!f.commands.addChairSend(a, "missing"));
  REQUIRE(!f.commands.updateChairSend(a, send, "missing", 0, true));
  REQUIRE(!f.commands.updateChairSend(a, send, reverb, std::numeric_limits<float>::quiet_NaN(), true));
  REQUIRE(!f.commands.updateChairSend(a, send, reverb, 13, true));
  REQUIRE(!f.commands.removeChairSend(a, "missing"));
  REQUIRE(f.commands.removeChairSend(a, send)); f.expectLevel(0.7f);
  REQUIRE(f.undo.undo()); f.expectLevel(0.9f);
  REQUIRE(f.commands.updateChairSend(a, send, group, -120, true)); f.expectLevel(0.7f);
  REQUIRE(f.undo.undo()); f.expectLevel(0.9f);
  f.undo.clear();
  REQUIRE(f.commands.updateChairSend(a, send, reverb, -4, true));
  REQUIRE(f.commands.updateChairSend(a, send, reverb, -9, true));
  REQUIRE(f.undo.undo() && f.mixer.stripSends(a).front().gainDb == 0);
  REQUIRE(!f.undo.canUndo());
}

void testPreFaderSends(int workers) {
  MixerFixture f;
  f.mixer.setRenderWorkerCount(workers);
  const auto a = f.instrument(0.1f, 1), b = f.instrument(0.2f, 2);
  // Sends belong to the chair bus, so the pre-fader tap is after the chair's
  // pre-fader FX and before its fader and post-fader FX.
  auto *strip = f.mixer.getStrip(a);
  auto *chair = f.mixer.chairBusFor(a);
  const auto group = f.mixer.addGroupBus("Dry"), aux = f.mixer.addGroupBus("Aux");
  REQUIRE(f.commands.setChairOutput(a, group));
  addEffect(chair->audioEngine(), "pre", 2);
  addEffect(chair->audioEngine(), "post", 3, 0, fiddle::StripInsertPosition::postFader);
  addEffect(f.mixer.getGroupBus(aux)->audioEngine(), "return", 2);
  f.mixer.refreshAudioRouting();
  chair->setGainDb(juce::Decibels::gainToDecibels(0.5f));
  REQUIRE(f.mixer.setStripSends(a, {{"send", aux, 0, true, true}}));
  f.noteOn(1); f.noteOn(2);
  f.expectLevel(1.1f); // Post: .3 dry + .6 wet + .2 other.
  REQUIRE(!chair->sends.front().preFader);
  REQUIRE(f.router.handleMessage("setChairSendPreFader", juce::var(juce::Array<juce::var>{a, "send", true})));
  REQUIRE(chair->sends.front().preFader && chair->sends.front().showOnStrip);
  f.expectLevel(0.9f); // Pre: .3 dry + .4 wet + .2 other.
  REQUIRE(f.undo.undo()); f.expectLevel(1.1f);
  REQUIRE(f.undo.redo()); f.expectLevel(0.9f);
  REQUIRE(!f.commands.setChairSendPreFader(a, "send", true));
  REQUIRE(!f.commands.setChairSendPreFader(a, "missing", true));
  REQUIRE(!f.commands.setChairSendPreFader("missing", "send", true));
  chair->setGainDb(-120); f.expectLevel(0.6f); // Pre tap survives fader silence.
  chair->setMuted(true); f.expectLevel(0.2f); // A muted chair sends nothing.
  chair->setMuted(false); f.expectLevel(0.6f);
  strip->setActive(false); f.expectLevel(0.2f);
  strip->setActive(true); f.expectLevel(0.6f);
  f.mixer.getStrip(b)->setSoloed(true); f.expectLevel(0.2f);
  f.mixer.getStrip(b)->setSoloed(false);
  strip->setSoloed(true); f.expectLevel(0.4f);
  strip->setSoloed(false);
  REQUIRE(f.commands.setGroupBusSolo(group, true)); f.expectLevel(0.4f);
  REQUIRE(f.commands.setGroupBusSolo(group, false));
  REQUIRE(f.commands.setGroupBusSolo(aux, true)); f.expectLevel(0.4f);
  REQUIRE(f.commands.setGroupBusSolo(aux, false));
  REQUIRE(f.commands.setGroupBusMute(aux, true)); f.expectLevel(0.2f);
  REQUIRE(f.commands.setGroupBusMute(aux, false));
  REQUIRE(f.commands.updateChairSend(a, "send", aux, 0, false)); f.expectLevel(0.2f);
  REQUIRE(f.undo.undo()); f.expectLevel(0.6f);
  REQUIRE(f.commands.removeGroupBus(aux)); f.expectLevel(0.2f);
  REQUIRE(f.undo.undo()); f.expectLevel(0.6f);
  REQUIRE(chair->sends.front().preFader && chair->sends.front().showOnStrip);
  REQUIRE(f.commands.updateChairSend(a, "send", group, 0, true));
  REQUIRE(chair->sends.front().preFader && chair->sends.front().showOnStrip);
  f.expectLevel(0.4f);
  REQUIRE(f.undo.undo()); f.expectLevel(0.6f);
  chair->setGainDb(0); f.expectLevel(1.2f);
  strip->unloadPlugin(); f.expectLevel(0.2f); // No stale tap when the instrument disappears.
}

void testBalanceRoutingAndHistory(int workers) {
  MixerFixture f;
  f.mixer.setRenderWorkerCount(workers);
  const auto id = f.instrument(0.2f, 1);
  f.instrument(0.0f, 2); // Keep multiple independent strips in the parallel path.
  const auto dry = f.mixer.addGroupBus("Dry"), pre = f.mixer.addGroupBus("Pre"), post = f.mixer.addGroupBus("Post");
  REQUIRE(f.commands.setChairOutput(id, dry));
  REQUIRE(f.mixer.setStripSends(id, {{"pre", pre, 0, true, false, true}, {"post", post, 0, true}}));
  // Sends leave from the chair bus: its balance follows the pre-fader tap.
  const auto chair = f.mixer.chairBusFor(id)->id;
  f.noteOn(1);
  const auto check = [&](float left, float right) {
    for (int i = 0; i < 16; ++i) f.render(); // Complete the 10 ms control ramp.
    const auto audio = f.render();
    for (int i = 0; i < audio.getNumSamples(); ++i) {
      REQUIRE(std::abs(audio.getSample(0, i) - left) < 1e-5f);
      REQUIRE(std::abs(audio.getSample(1, i) - right) < 1e-5f);
    }
  };
  check(0.6f, 0.6f);
  f.undo.clear();
  const auto controls = fiddle::AudioProcessingGate::controlCount();
  f.undo.beginGesture();
  REQUIRE(f.commands.setGroupBusBalance(chair, -0.5f));
  REQUIRE(f.commands.setGroupBusBalance(chair, -1));
  f.undo.endGesture();
  REQUIRE(fiddle::AudioProcessingGate::controlCount() == controls);
  check(0.6f, 0.2f); // Only the pre-fader return retains the original right side.
  REQUIRE(f.undo.undo()); check(0.6f, 0.6f);
  REQUIRE(!f.undo.canUndo()); // One drag = one edit.
  REQUIRE(f.undo.redo()); check(0.6f, 0.2f);
  REQUIRE(f.commands.setGroupBusBalance(pre, 1)); check(0.4f, 0.2f);
  REQUIRE(f.commands.setGroupBusBalance(dry, 0.5f)); check(0.3f, 0.2f);
  REQUIRE(f.commands.setGroupBusBalance(post, 1)); check(0.1f, 0.2f);
  REQUIRE(f.commands.removeGroupBus(pre)); check(0.1f, 0);
  REQUIRE(f.undo.undo()); check(0.1f, 0.2f);
  REQUIRE(f.mixer.getGroupBus(pre)->audioEngine().balance() == 1);
  REQUIRE(!f.commands.setGroupBusBalance(chair, -1));
  REQUIRE(!f.commands.setStripBalance(id, 2));
  REQUIRE(!f.commands.setGroupBusBalance(pre, std::numeric_limits<float>::quiet_NaN()));
  REQUIRE(!f.commands.setGroupBusBalance("missing", 0));
  REQUIRE(!f.commands.setStripBalance("missing", 0));
  REQUIRE(f.commands.setGroupBusBalance(chair, 0)); check(0.1f, 0.6f);
  // A layer's balance comes before its chair bus, so it moves every path.
  REQUIRE(f.commands.setStripBalance(id, -1)); check(0.1f, 0);
  f.mixer.getStrip(id)->setMuted(true); check(0, 0);
}

void testPreFaderSendLatency(int workers, int preBusLatency) {
  MixerFixture f;
  f.mixer.setRenderWorkerCount(workers);
  const auto a = f.instrument(0.1f, 1);
  f.instrument(0.4f, 2);
  const auto dry = f.mixer.addGroupBus("Dry"), pre = f.mixer.addGroupBus("Pre"), post = f.mixer.addGroupBus("Post");
  REQUIRE(f.commands.setChairOutput(a, dry));
  // The pre-fader tap is on the chair bus: after its pre-fader FX, before its
  // fader and post-fader FX.
  auto *chair = f.mixer.chairBusFor(a);
  addEffect(chair->audioEngine(), "pre-fx", 2, 4);
  addEffect(chair->audioEngine(), "post-fx", 3, 20, fiddle::StripInsertPosition::postFader);
  addEffect(f.mixer.getGroupBus(dry)->audioEngine(), "dry-fx", 1, 8);
  addEffect(f.mixer.getGroupBus(pre)->audioEngine(), "pre-return", 2, preBusLatency);
  addEffect(f.mixer.getGroupBus(post)->audioEngine(), "post-return", 3, 7);
  chair->setGainDb(juce::Decibels::gainToDecibels(0.5f));
  REQUIRE(f.mixer.setStripSends(a, {{"pre-send", pre, juce::Decibels::gainToDecibels(0.5f), true, true, true},
                                  {"post-send", post, juce::Decibels::gainToDecibels(0.25f), true}}));
  auto &engine = chair->audioEngine();
  f.mixer.refreshAudioRouting();
  engine.setOnChanged([&] { f.mixer.refreshAudioRouting(); });
  for (int pass = 0; pass < 4; ++pass) {
    float expected = 0.725f;
    int longest = std::max(32, 4 + preBusLatency);
    if (pass == 2) {
      REQUIRE(engine.setBypassed("post-fx", true));
      longest = std::max(12, 4 + preBusLatency);
      expected = 0.375f;
    } else if (pass == 3) {
      REQUIRE(engine.setBypassed("post-fx", false));
      REQUIRE(engine.move("post-fx", fiddle::StripInsertPosition::preFader, 1));
      longest = 24 + std::max(8, preBusLatency);
      expected = 1.125f; // The pre send now includes both effects.
    }
    REQUIRE(std::abs(f.mixer.maximumPathLatencyMs() - 1000.0 * longest / 48000) < 1e-6);
    if (pass) f.mixer.prepareToPlay(48000, 64); // Clear tap/delay histories on device reprepare.
    f.noteOn(1, 10);
    f.mixer.routeNoteEvent(0, 1, juce::MidiMessage::noteOff(1, 60), f.now + 13);
    int frame = 0, iteration = 0;
    for (int length : {64, 23, 64, 1, 39, 64, 64, 64, 64, 23, 64, 64, 64, 64, 64}) {
      if (++iteration == 9) f.mixer.addGroupBus("Unrelated edit");
      juce::AudioBuffer<float> audio(2, length); audio.clear();
      f.mixer.processBlock(audio, f.now);
      f.now += 1000.0 * length / 48000;
      for (int i = 0; i < length; ++i, ++frame)
        for (int ch = 0; ch < 2; ++ch)
          REQUIRE(std::abs(audio.getSample(ch, i) - (frame >= 480 && frame < 624 ? expected : 0)) < 1e-5f);
    }
  }
}

void testSendTapSerialization() {
  std::vector<fiddle::AudioSend> sends{{"send", "bus", 0, true}};
  auto json = fiddle::audioSendsToJson(sends);
  REQUIRE(!json[0].hasProperty("preFader")); // Preserve existing post-fader hashes.
  REQUIRE(fiddle::audioSendsFromJson(json, sends) && !sends.front().preFader);
  sends.front().preFader = true;
  json = fiddle::audioSendsToJson(sends);
  REQUIRE(bool(json[0]["preFader"]));
  std::vector<fiddle::AudioSend> restored;
  REQUIRE(fiddle::audioSendsFromJson(json, restored) && restored == sends);
  json[0].getDynamicObject()->setProperty("preFader", "true");
  REQUIRE(!fiddle::audioSendsFromJson(json, restored));
  REQUIRE(restored == sends); // Invalid input never partially applies.
}

void testSendLatencyAndContinuity(int workers) {
  MixerFixture f;
  f.mixer.setRenderWorkerCount(workers);
  const auto a = f.instrument(0.1f, 1);
  f.instrument(0.4f, 2); // exercise parallel execution without a sounding note
  const auto dry = f.mixer.addGroupBus("Dry");
  const auto slow = f.mixer.addGroupBus("Slow");
  const auto fast = f.mixer.addGroupBus("Fast");
  REQUIRE(f.commands.setChairOutput(a, dry));
  addEffect(f.mixer.getStrip(a)->audioEngine(), "strip-delay", 1, 4);
  addEffect(f.mixer.getGroupBus(dry)->audioEngine(), "dry-delay", 1, 8);
  addEffect(f.mixer.getGroupBus(slow)->audioEngine(), "slow-delay", 2, 120);
  addEffect(f.mixer.getGroupBus(fast)->audioEngine(), "fast-delay", 3, 7);
  REQUIRE(f.mixer.setStripSends(a, {{"slow-send", slow, juce::Decibels::gainToDecibels(0.5f), true},
                                  {"fast-send", fast, juce::Decibels::gainToDecibels(0.25f), true}}));
  REQUIRE(std::abs(f.mixer.maximumPathLatencyMs() - 1000.0 * 124 / 48000) < 1e-6);
  f.noteOn(1, 10); // all three paths must start at sample 480
  f.mixer.routeNoteEvent(0, 1, juce::MidiMessage::noteOff(1, 60), f.now + 13);
  int frame = 0, iteration = 0;
  for (int length : {64, 23, 64, 1, 39, 64, 64, 64, 64, 23, 64, 64, 64, 64, 64}) {
    if (++iteration == 9) f.mixer.addGroupBus("Unrelated edit during delayed audio");
    juce::AudioBuffer<float> audio(2, length); audio.clear();
    f.mixer.processBlock(audio, f.now);
    f.now += 1000.0 * length / 48000;
    for (int i = 0; i < length; ++i, ++frame)
      for (int ch = 0; ch < 2; ++ch)
        REQUIRE(std::abs(audio.getSample(ch, i) - (frame >= 480 && frame < 624 ? 0.275f : 0)) < 1e-5f);
  }
}

void testSendReturnTails() {
  MixerFixture f;
  const auto a = f.instrument(0.1f, 1);
  const auto bus = f.mixer.addGroupBus("Tail");
  addEffect(f.mixer.getGroupBus(bus)->audioEngine(), "tail", 1, 160);
  REQUIRE(f.mixer.setStripSends(a, {{"send", bus, 0, true}}));
  f.noteOn(1);
  f.render(); // 64 samples now inside the return effect
  REQUIRE(f.commands.updateChairSend(a, "send", bus, 0, false));
  f.render();
  const auto tail = f.render();
  // Already-fed return samples are processed even after disabling the send.
  REQUIRE(std::abs(tail.getSample(0, 40) - 0.2f) < 1e-5f);
  REQUIRE(std::abs(f.render().getSample(0, 63) - 0.1f) < 1e-5f);
}

void testRealSampleLatencyAcrossDirectAndBusRoutes() {
  MixerFixture f;
  f.instrument(0.1f, 1);
  const auto b = f.instrument(0.2f, 1);
  REQUIRE(f.commands.addGroupBus("Delayed", {b}));
  const auto bus = f.mixer.getAllGroupBuses().front()->id;
  addEffect(f.mixer.getStrip(b)->audioEngine(), "strip-delay", 1.0f, 4);
  addEffect(f.mixer.getGroupBus(bus)->audioEngine(), "bus-delay", 1.0f, 8);
  f.mixer.refreshAudioRouting();
  f.noteOn(1, 1.0); // Sample 48, after compensation on the delayed route.
  const auto audio = f.render();
  for (int channel = 0; channel < 2; ++channel)
    for (int sample = 0; sample < MixerFixture::blockSize; ++sample)
      REQUIRE(std::abs(audio.getSample(channel, sample) -
                       (sample < 48 ? 0.0f : 0.3f)) < 0.00001f);
}

void testPanicClearsSoundingAndFutureNotes() {
  MixerFixture f;
  const auto a = f.instrument(0.1f, 1);
  REQUIRE(f.commands.addGroupBus("Strings", {a}));
  for (int iteration = 0; iteration < 40; ++iteration) {
    f.noteOn(1);
    f.expectLevel(0.1f);
    f.noteOn(1, 5.0);
    f.mixer.allNotesOff();
    for (int block = 0; block < 8; ++block)
      f.expectLevel(0.0f);
  }
}

void testGracefulStopWithIncompleteNoteTracking() {
  MixerFixture f;
  const auto a = f.instrument(0.1f, 1);
  REQUIRE(f.commands.addGroupBus("Strings", {a}));
  for (int iteration = 0; iteration < 40; ++iteration) {
    f.noteOn(1);
    f.expectLevel(0.1f);
    f.noteOn(1, 500.0); // A delayed note must not sound after stopping.
    std::vector<fiddle::Note> tracked;
    if (iteration % 2 == 0) {
      fiddle::Note note;
      note.set_port(0);
      note.set_channel(2); // Note protobuf is 1-based; strip input is 0-based.
      note.set_note_number(60);
      tracked.push_back(note);
    }
    f.mixer.gracefulStop(tracked, 20.0);
    // Advance simulated audio time past the release, hard-kill, and queued
    // note deadlines. No wall-clock sleeping or human listening is needed.
    f.now = std::max(f.now, juce::Time::getMillisecondCounterHiRes()) + 1000.0;
    for (int block = 0; block < 8; ++block)
      f.expectLevel(0.0f);
  }
}

struct Sandbox {
  juce::File directory = juce::File::getSpecialLocation(juce::File::tempDirectory)
      .getChildFile("fiddle-integration-" + juce::Uuid().toString());
  Sandbox() { REQUIRE(directory.createDirectory().wasOk()); }
  ~Sandbox() { directory.deleteRecursively(); }
};

juce::String expressionMapXml(const juce::String &name,
                              const juce::String &entityId) {
  return "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
         "<kScoreLibrary><expressionMapDefinitions><entities array=\"true\">"
         "<ExpressionMapDefinition><name>" + name + "</name><entityID>" +
         entityId +
         "</entityID><playingTechniqueCombinations array=\"true\">"
         "<playingTechniqueCombination><name>Natural</name>"
         "<baseSwitchID>1</baseSwitchID><techniqueIDs>pt.natural</techniqueIDs>"
         "<switchOnActions array=\"true\"/><switchOffActions array=\"true\"/>"
         "</playingTechniqueCombination></playingTechniqueCombinations>"
         "</ExpressionMapDefinition></entities></expressionMapDefinitions>"
         "</kScoreLibrary>";
}

juce::String detailedExpressionMapXml() {
  return R"xml(<?xml version="1.0" encoding="utf-8"?>
<kScoreLibrary><expressionMapDefinitions><entities array="true">
<ExpressionMapDefinition>
  <name>Catalog map</name><entityID>map.catalog</entityID>
  <creator>Fiddle tests</creator><description>Serialization fixture</description>
  <version>7</version><autoMutualExclusion>false</autoMutualExclusion>
  <pitchBendRange>12</pitchBendRange>
  <playingTechniqueCombinations array="true">
    <playingTechniqueCombination>
      <name>Legato muted</name><baseSwitchID>17</baseSwitchID>
      <techniqueIDs>pt.legato+pt.muted</techniqueIDs>
      <switchOnActions array="true">
        <switchOnAction><type>kKeySwitch</type><param1>24</param1><param2>100</param2></switchOnAction>
        <switchOnAction><type>kNoteVelocity</type><param1>25</param1><param2>101</param2></switchOnAction>
        <switchOnAction><type>kCC</type><param1>32</param1><param2>2</param2></switchOnAction>
        <switchOnAction><type>kControlChange</type><param1>33</param1><param2>3</param2></switchOnAction>
        <switchOnAction><type>kChannelSwitch</type><param1>4</param1><param2>0</param2></switchOnAction>
        <switchOnAction><type>kProgramChange</type><param1>7</param1><param2>0</param2></switchOnAction>
      </switchOnActions>
      <switchOffActions array="true">
        <switchOffAction><type>kCC</type><param1>32</param1><param2>0</param2></switchOffAction>
      </switchOffActions>
      <ticksBefore>30</ticksBefore><millisecondsBefore>12</millisecondsBefore>
      <conditionString>NoteLength &gt; kShort</conditionString>
      <velocityFactor>0.75</velocityFactor><lengthFactor>0.8</lengthFactor>
      <monophonic>true</monophonic><velocityRange>3,118</velocityRange>
      <pitchRange>24,96</pitchRange><transpose>-12</transpose>
      <volumeType><type>kCC</type><param1>11</param1></volumeType>
      <volumeType2><type>kCC</type><param1>1</param1></volumeType2>
    </playingTechniqueCombination>
  </playingTechniqueCombinations>
  <techniqueAddOns array="true">
    <playingTechniqueCombination>
      <name>Harmonic</name><techniqueIDs>pt.harmonic</techniqueIDs>
      <switchOnActions array="true"><switchOnAction><type>kCC</type><param1>35</param1><param2>1</param2></switchOnAction></switchOnActions>
      <switchOffActions array="true"/>
    </playingTechniqueCombination>
  </techniqueAddOns>
  <playbackOptionsOverrides array="true">
    <playbackOptionsOverride><option>timingOptions.noteDurationPercent</option><value>int: 88</value></playbackOptionsOverride>
    <playbackOptionsOverride><option>timingOptions.staccatoDurationPercent</option><value>int: 42</value></playbackOptionsOverride>
  </playbackOptionsOverrides>
  <mutualExclusionGroups array="true">
    <mutualExclusionGroup><name>Mute</name><techniqueIDs>pt.open, pt.muted</techniqueIDs><defaultID>pt.open</defaultID></mutualExclusionGroup>
  </mutualExclusionGroups>
</ExpressionMapDefinition></entities></expressionMapDefinitions></kScoreLibrary>)xml";
}

void testExpressionMapUndoAndImportedPersistence() {
  Sandbox sandbox;
  const auto catalogFile = sandbox.directory.getChildFile("catalog.doricolib");
  const auto importedFile = sandbox.directory.getChildFile("imported.doricolib");
  const auto invalidFile = sandbox.directory.getChildFile("invalid.doricolib");
  const auto catalogXml = detailedExpressionMapXml();
  const auto importedXml = expressionMapXml("Imported map", "map.imported");
  REQUIRE(catalogFile.replaceWithText(catalogXml));
  REQUIRE(importedFile.replaceWithText(importedXml));
  REQUIRE(invalidFile.replaceWithText("not an expression map"));

  fiddle::ExpressionMapLibrary library;
  library.addFile(catalogFile);
  MixerFixture f;
  const auto firstId = f.mixer.addStrip();
  const auto secondId = f.mixer.addStrip();
  fiddle::ExpressionMapCommandService commands(f.mixer, library, f.undo);

  const auto mapDetails = commands.details("map.catalog");
  const auto *detailObject = mapDetails.getDynamicObject();
  REQUIRE(detailObject != nullptr);
  REQUIRE(static_cast<bool>(detailObject->getProperty("found")));
  REQUIRE(detailObject->getProperty("name").toString() == "Catalog map");
  REQUIRE(detailObject->getProperty("creator").toString() == "Fiddle tests");
  REQUIRE(detailObject->getProperty("description").toString() ==
          "Serialization fixture");
  REQUIRE(static_cast<int>(detailObject->getProperty("version")) == 7);
  REQUIRE(!static_cast<bool>(
      detailObject->getProperty("autoMutualExclusion")));
  REQUIRE(static_cast<int>(detailObject->getProperty("pitchBendRange")) == 12);
  REQUIRE(detailObject->getProperty("sourcePath").toString() ==
          catalogFile.getFullPathName());
  const auto *combinations =
      detailObject->getProperty("combinations").getArray();
  REQUIRE(combinations != nullptr);
  REQUIRE(combinations->size() == 2);
  const auto *base = combinations->getReference(0).getDynamicObject();
  REQUIRE(base != nullptr);
  REQUIRE(base->getProperty("name").toString() == "Legato muted");
  REQUIRE(static_cast<int>(base->getProperty("baseSwitchID")) == 17);
  REQUIRE(!static_cast<bool>(base->getProperty("isAddOn")));
  REQUIRE(base->getProperty("condition").toString() ==
          "NoteLength > kShort");
  REQUIRE(static_cast<int>(base->getProperty("ticksBefore")) == 30);
  REQUIRE(static_cast<int>(base->getProperty("millisecondsBefore")) == 12);
  REQUIRE(static_cast<bool>(base->getProperty("monophonic")));
  REQUIRE(static_cast<int>(base->getProperty("velocityMin")) == 3);
  REQUIRE(static_cast<int>(base->getProperty("velocityMax")) == 118);
  REQUIRE(static_cast<int>(base->getProperty("pitchMin")) == 24);
  REQUIRE(static_cast<int>(base->getProperty("pitchMax")) == 96);
  REQUIRE(static_cast<int>(base->getProperty("transpose")) == -12);
  REQUIRE(base->getProperty("volumeType").toString() == "cc");
  REQUIRE(static_cast<int>(base->getProperty("volumeCC")) == 11);
  REQUIRE(base->getProperty("volumeType2").toString() == "cc");
  REQUIRE(static_cast<int>(base->getProperty("volumeCC2")) == 1);

  const auto *techniqueIds = base->getProperty("techniqueIDs").getArray();
  REQUIRE(techniqueIds != nullptr && techniqueIds->size() == 2);
  REQUIRE(techniqueIds->getReference(0).toString() == "pt.legato");
  REQUIRE(techniqueIds->getReference(1).toString() == "pt.muted");
  const auto *switchOn = base->getProperty("switchOnActions").getArray();
  REQUIRE(switchOn != nullptr && switchOn->size() == 6);
  const std::array<juce::String, 6> expectedActionTypes{
      "keySwitch", "noteVelocity", "cc", "controlChange",
      "channelSwitch", "programChange"};
  for (int index = 0; index < switchOn->size(); ++index)
    REQUIRE(switchOn->getReference(index)
                .getDynamicObject()
                ->getProperty("type")
                .toString() == expectedActionTypes[static_cast<size_t>(index)]);
  REQUIRE(static_cast<int>(switchOn->getReference(0)
                               .getDynamicObject()
                               ->getProperty("param1")) == 24);
  const auto *switchOff = base->getProperty("switchOffActions").getArray();
  REQUIRE(switchOff != nullptr && switchOff->size() == 1);
  REQUIRE(switchOff->getReference(0)
              .getDynamicObject()
              ->getProperty("type")
              .toString() == "cc");

  const auto *addOn = combinations->getReference(1).getDynamicObject();
  REQUIRE(addOn != nullptr);
  REQUIRE(static_cast<bool>(addOn->getProperty("isAddOn")));
  REQUIRE(addOn->getProperty("name").toString() == "Harmonic");

  const auto *timing = detailObject->getProperty("timing").getDynamicObject();
  REQUIRE(timing != nullptr);
  REQUIRE(static_cast<int>(timing->getProperty("natural")) == 88);
  REQUIRE(static_cast<int>(timing->getProperty("staccato")) == 42);
  REQUIRE(static_cast<int>(timing->getProperty("legato")) == 105);

  const auto *megs =
      detailObject->getProperty("mutualExclusionGroups").getArray();
  REQUIRE(megs != nullptr && megs->size() == 1);
  const auto *meg = megs->getReference(0).getDynamicObject();
  REQUIRE(meg != nullptr);
  REQUIRE(meg->getProperty("name").toString() == "Mute");
  REQUIRE(meg->getProperty("defaultID").toString() == "pt.open");
  REQUIRE(meg->getProperty("techniqueIDs").getArray()->size() == 2);
  const auto missingDetails = commands.details("map.missing");
  REQUIRE(!static_cast<bool>(
      missingDetails.getDynamicObject()->getProperty("found")));

  REQUIRE(commands.assign(firstId, "map.catalog"));
  auto *first = f.mixer.getStrip(firstId);
  const auto catalogMap = first->expressionMap;
  REQUIRE(catalogMap && catalogMap->name == "Catalog map");
  REQUIRE(first->expressionMapPath.isEmpty());
  f.undo.markSavePoint();

  REQUIRE(commands.importFile(firstId, importedFile));
  const auto importedMap = first->expressionMap;
  REQUIRE(importedMap && importedMap->name == "Imported map");
  REQUIRE(first->expressionMapPath == importedFile.getFullPathName());
  REQUIRE(first->expressionMapSourceXml == importedXml);
  REQUIRE(!commands.importFile(firstId, importedFile));

  // History owns both sides. Neither Undo nor Redo may consult source files or
  // a changed catalog after the command has been accepted.
  REQUIRE(catalogFile.deleteFile());
  REQUIRE(importedFile.deleteFile());
  REQUIRE(f.undo.undo());
  REQUIRE(first->expressionMap == catalogMap);
  REQUIRE(first->expressionMapPath.isEmpty());
  REQUIRE(first->expressionMapSourceXml.isEmpty());
  REQUIRE(f.undo.isAtSavePoint());
  REQUIRE(f.undo.redo());
  REQUIRE(first->expressionMap == importedMap);
  REQUIRE(first->expressionMapPath.endsWith("imported.doricolib"));
  REQUIRE(first->expressionMapSourceXml == importedXml);

  REQUIRE(commands.clear(firstId));
  REQUIRE(!first->expressionMap && first->expressionMapPath.isEmpty() &&
          first->expressionMapSourceXml.isEmpty());
  REQUIRE(f.undo.undo());
  REQUIRE(first->expressionMap == importedMap);
  REQUIRE(first->expressionMapSourceXml == importedXml);

  // Parse failures and an invalid group target are atomic: no state or history
  // moves, including when another selected strip would otherwise be changed.
  f.undo.clear();
  REQUIRE(!commands.importFile(firstId, invalidFile));
  REQUIRE(!f.undo.canUndo() && first->expressionMap == importedMap);
  REQUIRE(!commands.assignGroup({firstId, "missing-strip"}, ""));
  REQUIRE(first->expressionMap == importedMap);
  REQUIRE(!f.undo.canUndo());
  REQUIRE(commands.assignGroup({firstId, secondId}, ""));
  REQUIRE(!first->expressionMap && !f.mixer.getStrip(secondId)->expressionMap);
  REQUIRE(f.undo.undo());
  REQUIRE(first->expressionMap == importedMap);

  // Session rows, compatibility blobs, and versioned strip blobs all retain
  // the original XML. Restoration therefore succeeds after the file is gone.
  const auto databaseFile = sandbox.directory.getChildFile("maps.sqlite");
  fiddle::FiddleDatabase db;
  REQUIRE(db.open(databaseFile));
  db.saveStrip(*first, 0);
  db.close();
  REQUIRE(db.open(databaseFile));
  const auto rows = db.loadAllStrips();
  REQUIRE(rows.size() == 1);
  REQUIRE(rows[0].expressionMapPath == first->expressionMapPath);
  REQUIRE(rows[0].expressionMapSourceXml == importedXml);

  fiddle::versioning::VersionStore versions(*db.getVersionStorage());
  const auto root = versions.initializeEmpty();
  const auto branch = versions.getVersion(root)->branchId;
  fiddle::StateManager state;
  state.setVersionStore(&versions);
  state.initialize(sandbox.directory.getChildFile("state.bin"));
  const auto saved = state.saveCurrentState(f.mixer, branch, root);
  REQUIRE(saved.kind == fiddle::versioning::ProjectSaveResult::Kind::Committed);
  const auto version = versions.getVersion(saved.versionId);
  REQUIRE(version.has_value());
  const auto savedState = versions.getState(version->stateHash);
  REQUIRE(savedState.has_value() && !savedState->stripHashes.empty());
  const auto blob = versions.getStripBlob(savedState->stripHashes.front());
  REQUIRE(blob.has_value());
  REQUIRE(blob->expressionMapPath == first->expressionMapPath.toStdString());
  REQUIRE(blob->expressionMapSourceXml == importedXml.toStdString());

  const auto compatibility = state.buildStateBlob(f.mixer);
  const auto decoded = fiddle::deserializeStateBlob(
      compatibility.getData(), compatibility.getSize());
  REQUIRE(decoded.has_value() && !decoded->strips.empty());
  REQUIRE(decoded->strips.front().expressionMapPath == first->expressionMapPath);
  REQUIRE(decoded->strips.front().expressionMapSourceXml == importedXml);

  MixerFixture restored;
  int finished = 0;
  fiddle::ProjectRestoreService::Callbacks callbacks;
  callbacks.loadMap = [&library](const std::string &id,
                                 const juce::String &sourceXml) {
    return library.loadPersisted(id, sourceXml);
  };
  callbacks.finished = [&finished] { ++finished; };
  fiddle::ProjectRestoreService restore(restored.mixer, versions, nullptr,
                                        std::move(callbacks));
  REQUIRE(restore.restore(*savedState).accepted);
  pumpUntil([&] { return !restore.isLoading(); });
  REQUIRE(finished == 1 && restored.mixer.size() == 2);
  auto *restoredFirst = restored.mixer.getAllStrips().front();
  REQUIRE(restoredFirst->expressionMap);
  REQUIRE(restoredFirst->expressionMap->name == "Imported map");
  REQUIRE(restoredFirst->expressionMapPath.endsWith("imported.doricolib"));
  REQUIRE(restoredFirst->expressionMapSourceXml == importedXml);
}

float stateAmount(const juce::MemoryBlock &state) {
  REQUIRE(state.getSize() == sizeof(float));
  float result = 0; std::memcpy(&result, state.getData(), sizeof(result));
  return result;
}

void testProgramSelectionUndo() {
  MixerFixture f;
  const auto id = f.mixer.addStrip();
  auto *strip = f.mixer.getStrip(id);
  auto processor = std::make_unique<SignalProcessor>(true, 0.2f, 0, 3);
  auto *live = processor.get();
  juce::String error;
  REQUIRE(strip->installInstrumentProcessor(description(true),
                                             std::move(processor), error));

  std::vector<juce::String> applied;
  fiddle::MixerCommandService commands(
      f.mixer, f.undo,
      [&](const juce::String &stripId) { applied.push_back(stripId); });
  f.undo.markSavePoint();

  REQUIRE(commands.setProgram(id, 1));
  REQUIRE(live->getCurrentProgram() == 1);
  REQUIRE(stateAmount(strip->cachedPluginState()) == 0.4f);
  REQUIRE(applied == std::vector<juce::String>{id});
  REQUIRE(!f.undo.isAtSavePoint());

  // Vendor edits made while either side is live remain attached to that side
  // across repeated cycles; Redo never asks the current program to recreate
  // a patch from its index alone.
  float selectedEdit = 0.45f;
  live->setStateInformation(&selectedEdit, sizeof(selectedEdit));
  REQUIRE(f.undo.undo());
  REQUIRE(live->getCurrentProgram() == 0);
  REQUIRE(stateAmount(strip->cachedPluginState()) == 0.2f);
  REQUIRE(f.undo.isAtSavePoint());

  float originalEdit = 0.25f;
  live->setStateInformation(&originalEdit, sizeof(originalEdit));
  REQUIRE(f.undo.redo());
  REQUIRE(live->getCurrentProgram() == 1);
  REQUIRE(stateAmount(strip->cachedPluginState()) == selectedEdit);
  selectedEdit = 0.5f;
  live->setStateInformation(&selectedEdit, sizeof(selectedEdit));
  REQUIRE(f.undo.undo());
  REQUIRE(live->getCurrentProgram() == 0);
  REQUIRE(stateAmount(strip->cachedPluginState()) == originalEdit);
  REQUIRE(applied.size() == 4);

  // Re-selecting the current program and invalid host indices do not disturb
  // the redo entry or manufacture project history.
  REQUIRE(!commands.setProgram(id, 0));
  REQUIRE(!commands.setProgram(id, 99));
  REQUIRE(f.undo.canRedo());
}

void testLuaHistoryAndMissingRestore() {
  Sandbox sandbox;
  const auto valid = sandbox.directory.getChildFile("retained.lua");
  REQUIRE(valid.replaceWithText(
      "return { name = 'Retained', on_note = function(note, ctx) end }"));

  fiddle::LuaPluginCatalog catalog;
  catalog.scanDirectory(sandbox.directory.getFullPathName().toStdString());
  MixerFixture f;
  const auto id = f.mixer.addStrip();
  auto *strip = f.mixer.getStrip(id);
  REQUIRE(f.undo.perform(std::make_unique<fiddle::AddLuaPluginAction>(
      f.mixer, catalog, id, valid.getFullPathName().toStdString())));
  REQUIRE(strip->luaPlugins.size() == 1 && strip->luaPlugins[0]->isLoaded());
  const auto retained = strip->luaPlugins[0];

  REQUIRE(valid.deleteFile());
  REQUIRE(f.undo.undo() && strip->luaPlugins.empty());
  REQUIRE(f.undo.redo());
  REQUIRE(strip->luaPlugins.size() == 1 && strip->luaPlugins[0] == retained);
  REQUIRE(f.undo.perform(
      std::make_unique<fiddle::RemoveLuaPluginAction>(f.mixer, id, 0)));
  REQUIRE(strip->luaPlugins.empty());
  REQUIRE(f.undo.undo());
  REQUIRE(strip->luaPlugins.size() == 1 && strip->luaPlugins[0] == retained);

  // Version restore runs the script's saved copy, even though its file is
  // gone (docs/lua-scripts.md).
  fiddle::FiddleDatabase db;
  REQUIRE(db.open(sandbox.directory.getChildFile("lua.sqlite")));
  fiddle::versioning::VersionStore versions(*db.getVersionStorage());
  const auto root = versions.initializeEmpty();
  const auto branch = versions.getVersion(root)->branchId;
  fiddle::StateManager state;
  state.setVersionStore(&versions);
  state.initialize(sandbox.directory.getChildFile("lua-state.bin"));
  const auto saved = state.saveCurrentState(f.mixer, branch, root);
  REQUIRE(saved.succeeded());
  const auto version = versions.getVersion(saved.versionId);
  REQUIRE(version.has_value());
  const auto savedState = versions.getState(version->stateHash);
  REQUIRE(savedState.has_value());

  MixerFixture restored;
  int finished = 0;
  fiddle::ProjectRestoreService::Callbacks callbacks;
  callbacks.resolveLua = [](const std::string &) { return std::string{}; };
  callbacks.finished = [&] { ++finished; };
  fiddle::ProjectRestoreService restore(restored.mixer, versions, nullptr,
                                        std::move(callbacks));
  REQUIRE(restore.restore(*savedState).accepted);
  pumpUntil([&] { return !restore.isLoading(); });
  REQUIRE(finished == 1 && restored.mixer.size() == 1);
  auto *restoredStrip = restored.mixer.getAllStrips().front();
  REQUIRE(restoredStrip->luaPlugins.size() == 1);
  REQUIRE(restoredStrip->luaPlugins[0]->isLoaded());
  REQUIRE(restoredStrip->luaPlugins[0]->source() == retained->source());
  REQUIRE(restoredStrip->luaPlugins[0]->fileStatus() == fiddle::LuaPlugin::FileStatus::missing);
  REQUIRE(restoredStrip->getLuaPluginFileNames() ==
          std::vector<std::string>{"retained.lua"});

  // A version saved before copies were kept, with its file missing, keeps an
  // inert, visible placeholder, so the next save doesn't erase the entry.
  const auto placeholder = fiddle::restoreLuaPlugin("retained.lua", "", "");
  REQUIRE(!placeholder->isLoaded() && placeholder->source().empty());
  restoredStrip->addLuaPlugin(placeholder);
  REQUIRE(restoredStrip->getLuaPluginFileNames() ==
          (std::vector<std::string>{"retained.lua", "retained.lua"}));
  REQUIRE(restoredStrip->getLuaPluginSources() ==
          (std::vector<std::string>{retained->source(), ""}));

  // Catalog probing accepts this table, but full activation must reject its
  // failing lifecycle callback without touching the chain or Undo stack.
  const auto broken = sandbox.directory.getChildFile("broken.lua");
  REQUIRE(broken.replaceWithText(
      "return { name = 'Broken', on_reset = function(ctx) error('boom') end }"));
  catalog.scanDirectory(sandbox.directory.getFullPathName().toStdString());
  f.undo.clear();
  const auto originalSize = strip->luaPlugins.size();
  REQUIRE(!f.undo.perform(std::make_unique<fiddle::AddLuaPluginAction>(
      f.mixer, catalog, id, broken.getFullPathName().toStdString())));
  REQUIRE(strip->luaPlugins.size() == originalSize && !f.undo.canUndo());
  REQUIRE(!f.undo.perform(
      std::make_unique<fiddle::RemoveLuaPluginAction>(f.mixer, id, 99)));
  REQUIRE(strip->luaPlugins.size() == originalSize && !f.undo.canUndo());
}

// A layer plays the copy of its script saved with the version, not the file
// as it is now; "Use new file" switches every layer to the file, undoably
// (docs/lua-scripts.md).
void testLuaParameters() {
  using Value = fiddle::LuaParamValue;
  const std::string source = R"lua(
local plugin = {
  name = "Params",
  params = {
    { name = "velocity", label = "Velocity", type = "int", min = 0, max = 40, default = 8, unit = "vel" },
    { name = "timing", type = "float", min = 0, max = 50, step = 0.5, default = 15 },
    { name = "on_beat", type = "bool" },
    { name = "mode", type = "enum", options = { "soft", "hard" }, default = "hard" },
    { name = "seed", type = "int", min = 0, max = 99999, control = "field", zero_label = "Auto", randomize = true },
    { name = "no_range", type = "int", default = 3 },
    { name = "too_big", type = "float", min = 0, max = 1, default = 2 },
    { name = "velocity", type = "bool" },
    { name = "strange", type = "colour" },
    { name = "empty", type = "enum", options = {} },
  },
}
function plugin.on_reset(ctx)
  local c = ctx.params
  print(string.format("reset velocity=%s timing=%s on_beat=%s mode=%s seed=%s",
    tostring(c.velocity), tostring(c.timing), tostring(c.on_beat), c.mode, tostring(c.seed)))
end
function plugin.on_note(note, ctx) end
return plugin
)lua";
  std::vector<std::string> lines;
  const auto lastLine = [&] { return lines.empty() ? std::string() : lines.back(); };

  fiddle::LuaPlugin plugin("params.lua");
  plugin.setLogCallback([&](const std::string &msg, bool) { lines.push_back(msg); });
  // Saved values are in place for the first on_reset; ones that don't fit are dropped.
  plugin.setParamOverrides({{"velocity", Value(std::int64_t{20})}, {"mode", Value(std::string("loud"))},
                            {"gone", Value(true)}, {"timing", Value(std::int64_t{15})}});
  REQUIRE(plugin.loadSaved(source));

  const auto &params = plugin.meta().params;
  REQUIRE(params.size() == 5);
  REQUIRE(params[0].name == "velocity" && params[1].name == "timing" && params[2].name == "on_beat" &&
          params[3].name == "mode" && params[4].name == "seed");
  REQUIRE(params[0].label == "Velocity" && params[0].unit == "vel" && params[0].step == 1);
  REQUIRE(params[1].label == "Timing" && params[1].step == 0.5);
  REQUIRE(params[2].label == "On beat" && params[2].defaultValue == Value(false) && params[2].control.empty());
  REQUIRE(params[3].defaultValue == Value(std::string("hard")));
  REQUIRE(params[4].control == "field" && params[4].defaultValue == Value(std::int64_t{0}));
  REQUIRE(params[4].zeroLabel == "Auto" && params[4].randomize && params[0].zeroLabel.empty());
  const auto json = fiddle::luaParamsToVar(plugin);
  REQUIRE(json[4]["control"].toString() == "field" && json[4]["zeroLabel"].toString() == "Auto" &&
          static_cast<bool>(json[4]["randomize"]) && !json[0].hasProperty("zeroLabel"));
  REQUIRE(plugin.meta().paramErrors.size() == 5);

  bool sawLoad = false;
  for (const auto &line : lines)
    sawLoad = sawLoad || line.find("reset velocity=20 timing=15.0 on_beat=false mode=hard seed=0") != std::string::npos;
  REQUIRE(sawLoad);
  // Only the velocity survives: mode isn't an option, gone isn't declared,
  // and the timing equals the default.
  REQUIRE(plugin.paramOverrides().size() == 1);
  REQUIRE(plugin.paramValue("velocity") == Value(std::int64_t{20}));

  // Changes are clamped and rounded, and the default removes the user's value.
  REQUIRE(plugin.setParamValue("velocity", Value(99.6)));
  REQUIRE(plugin.paramValue("velocity") == Value(std::int64_t{40}));
  REQUIRE(plugin.setParamValue("timing", Value(std::int64_t{-3})));
  REQUIRE(plugin.paramValue("timing") == Value(0.0));
  REQUIRE(plugin.setParamValue("on_beat", Value(true)));
  REQUIRE(plugin.setParamValue("mode", Value(std::string("soft"))));
  REQUIRE(!plugin.setParamValue("mode", Value(std::string("loud"))));
  REQUIRE(!plugin.setParamValue("on_beat", Value(std::int64_t{1})));
  REQUIRE(!plugin.setParamValue("velocity", Value(std::string("10"))));
  REQUIRE(!plugin.setParamValue("velocity", Value(std::nan(""))));
  REQUIRE(!plugin.setParamValue("unknown", Value(true)));
  plugin.reset();
  REQUIRE(lastLine().find("reset velocity=40 timing=0.0 on_beat=true mode=soft seed=0") != std::string::npos);
  REQUIRE(plugin.paramOverrides().size() == 4);
  REQUIRE(plugin.setParamValue("velocity", Value(std::int64_t{8})));
  REQUIRE(plugin.paramOverrides().count("velocity") == 0);

  // A script that doesn't load keeps the values it was given, untouched.
  fiddle::LuaPlugin broken("broken.lua");
  broken.setLogCallback([](const std::string &, bool) {});
  broken.setParamOverrides({{"anything", Value(std::string("kept"))}});
  REQUIRE(!broken.loadSaved("return {"));
  REQUIRE(broken.paramOverrides().size() == 1 && broken.meta().params.empty());
  REQUIRE(!broken.setParamValue("anything", Value(std::string("x"))));

  // Nor does one whose first on_reset fails after its params were read.
  fiddle::LuaPlugin failing("failing.lua");
  failing.setLogCallback([](const std::string &, bool) {});
  failing.setParamOverrides({{"level", Value(std::int64_t{3})}, {"gone", Value(true)}});
  REQUIRE(!failing.loadSaved("return { params = { { name = 'level', type = 'int', min = 0, max = 9 } },"
                             " on_reset = function() error('boom') end }"));
  REQUIRE(failing.paramOverrides().size() == 2 && failing.meta().params.empty());
  REQUIRE(!failing.setParamValue("level", Value(std::int64_t{4})));

  // Ranges a double can't hold exactly are refused for ints.
  fiddle::LuaPlugin huge("huge.lua");
  huge.setLogCallback([](const std::string &, bool) {});
  REQUIRE(huge.loadSaved("return { params = { { name = 'n', type = 'int', min = 0, max = math.maxinteger } } }"));
  REQUIRE(huge.meta().params.empty() && huge.meta().paramErrors.size() == 1);

  // The catalog reads the same declaration, in order.
  Sandbox sandbox;
  REQUIRE(sandbox.directory.getChildFile("params.lua").replaceWithText(source));
  fiddle::LuaPluginCatalog catalog;
  catalog.scanDirectory(sandbox.directory.getFullPathName().toStdString());
  const auto *meta = catalog.findByFileName("params.lua");
  REQUIRE(meta && meta->params.size() == 5 && meta->params[1].name == "timing" &&
          meta->params[3].defaultValue == Value(std::string("hard")));
}

void testLuaParamChangesAndUndo() {
  using Value = fiddle::LuaParamValue;
  Sandbox sandbox;
  const auto file = sandbox.directory.getChildFile("knobs.lua");
  REQUIRE(file.replaceWithText(
      "return { name = 'Knobs', params = {"
      " { name = 'amount', label = 'Amount', type = 'float', min = 0, max = 10, default = 2, unit = 'ms' },"
      " { name = 'on', type = 'bool', default = true } },"
      " on_note = function(note, ctx) end }"));
  fiddle::LuaPluginCatalog catalog;
  catalog.scanDirectory(sandbox.directory.getFullPathName().toStdString());
  MixerFixture f;
  const auto id = f.mixer.addStrip();
  REQUIRE(f.undo.perform(std::make_unique<fiddle::AddLuaPluginAction>(
      f.mixer, catalog, id, file.getFullPathName().toStdString())));
  auto *strip = f.mixer.getStrip(id);
  const auto plugin = strip->luaPlugins[0];
  const auto amount = [&] { return std::get<double>(*plugin->paramValue("amount")); };

  // A knob drag is one Undo step, named after the script and the label.
  f.undo.beginGesture();
  for (double v : {3.0, 4.5, 7.25})
    REQUIRE(f.undo.perform(fiddle::SetLuaParamsAction::one(f.mixer, id, 0, "amount", Value(v))));
  f.undo.endGesture();
  REQUIRE(amount() == 7.25);
  REQUIRE(f.undo.undoDescription() == "Knobs: Amount");
  REQUIRE(f.undo.undo() && amount() == 2.0 && plugin->paramOverrides().empty());
  REQUIRE(f.undo.redo() && amount() == 7.25);

  // Values that don't fit make no step; out-of-range ones are clamped.
  REQUIRE(!f.undo.perform(fiddle::SetLuaParamsAction::one(f.mixer, id, 0, "amount", Value(std::string("x")))));
  REQUIRE(!f.undo.perform(fiddle::SetLuaParamsAction::one(f.mixer, id, 0, "missing", Value(1.0))));
  REQUIRE(!f.undo.perform(fiddle::SetLuaParamsAction::one(f.mixer, id, 3, "amount", Value(1.0))));
  REQUIRE(!f.undo.perform(fiddle::SetLuaParamsAction::one(f.mixer, id, 0, "amount", Value(7.25))));
  // A switch flipped back at once is two steps; it doesn't coalesce.
  f.undo.breakCoalescing();
  REQUIRE(f.undo.perform(fiddle::SetLuaParamsAction::one(f.mixer, id, 0, "on", Value(false))));
  REQUIRE(f.undo.perform(fiddle::SetLuaParamsAction::one(f.mixer, id, 0, "on", Value(true))));
  REQUIRE(f.undo.undo() && plugin->paramValue("on") == Value(false));
  REQUIRE(f.undo.undo() && plugin->paramValue("on") == Value(true));
  REQUIRE(f.undo.redo());
  REQUIRE(f.undo.perform(fiddle::SetLuaParamsAction::one(f.mixer, id, 0, "amount", Value(std::int64_t{40}))));
  REQUIRE(amount() == 10.0);

  // The mixer JSON carries the parameters with their values.
  const auto json = strip->toJson();
  const auto params = json["luaPlugins"][0]["params"];
  REQUIRE(params.size() == 2 && params[0]["name"].toString() == "amount");
  REQUIRE(static_cast<double>(params[0]["value"]) == 10.0 && static_cast<double>(params[0]["default"]) == 2.0);
  REQUIRE(params[0]["unit"].toString() == "ms" && !static_cast<bool>(params[1]["value"]));
  REQUIRE(params[0]["control"].toString() == "knob" && !params[0].hasProperty("zeroLabel") &&
          !params[0].hasProperty("randomize") && !params[1].hasProperty("control"));
  REQUIRE(static_cast<bool>(json["luaPlugins"][0]["enabled"]));

  // Reset to defaults is one step.
  f.undo.breakCoalescing();
  REQUIRE(f.undo.perform(fiddle::SetLuaParamsAction::resetAll(f.mixer, id, 0)));
  REQUIRE(plugin->paramOverrides().empty() && amount() == 2.0);
  REQUIRE(!f.undo.perform(fiddle::SetLuaParamsAction::resetAll(f.mixer, id, 0)));
  REQUIRE(f.undo.undo() && amount() == 10.0 && plugin->paramOverrides().size() == 2);

  // Bypass.
  REQUIRE(f.undo.perform(std::make_unique<fiddle::SetLuaEnabledAction>(f.mixer, id, 0, false)));
  REQUIRE(!plugin->isEnabled() && f.undo.undoDescription() == "Bypass Knobs");
  REQUIRE(!f.undo.perform(std::make_unique<fiddle::SetLuaEnabledAction>(f.mixer, id, 0, false)));
  REQUIRE(f.undo.undo() && plugin->isEnabled());

  // A step made for a script that has since left the layer fails without
  // touching it, or the script now in its place.
  f.undo.breakCoalescing();
  REQUIRE(f.undo.perform(fiddle::SetLuaParamsAction::one(f.mixer, id, 0, "amount", Value(5.0))));
  auto stale = fiddle::SetLuaParamsAction::one(f.mixer, id, 0, "amount", Value(1.0));
  auto staleBypass = std::make_unique<fiddle::SetLuaEnabledAction>(f.mixer, id, 0, false);
  REQUIRE(f.undo.perform(std::make_unique<fiddle::RemoveLuaPluginAction>(f.mixer, id, 0)));
  REQUIRE(f.undo.perform(std::make_unique<fiddle::AddLuaPluginAction>(
      f.mixer, catalog, id, file.getFullPathName().toStdString())));
  const auto replacement = strip->luaPlugins[0];
  REQUIRE(replacement != plugin);
  REQUIRE(!f.undo.perform(std::move(stale)));
  REQUIRE(!f.undo.perform(std::move(staleBypass)));
  REQUIRE(amount() == 5.0 && plugin->isEnabled());
  REQUIRE(replacement->paramOverrides().empty() && replacement->isEnabled());

  // A bypassed script caps no note, though it did before.
  const auto staccato = std::make_shared<fiddle::LuaPlugin>("staccato.lua");
  REQUIRE(staccato->loadSaved("return { on_note = function(note, ctx) note.max_length_ms = 80 end }"));
  fiddle::LuaAnnotator annotator(staccato);
  fiddle::Note note;
  note.set_note_number(60);
  note.set_start_velocity(90);
  annotator.onNoteStart(note, fiddle::AnnotatorContext{});
  REQUIRE(annotator.scheduledNoteOffMs() == 80.0);
  staccato->setEnabled(false);
  annotator.onNoteStart(note, fiddle::AnnotatorContext{});
  REQUIRE(annotator.scheduledNoteOffMs() < 0);

  // Values from the UI keep their kind; anything else is refused.
  REQUIRE(fiddle::luaParamFromVar(juce::var(true)) == Value(true));
  REQUIRE(fiddle::luaParamFromVar(juce::var(3)) == Value(std::int64_t{3}));
  REQUIRE(fiddle::luaParamFromVar(juce::var(2.5)) == Value(2.5));
  REQUIRE(fiddle::luaParamFromVar(juce::var("soft")) == Value(std::string("soft")));
  REQUIRE(!fiddle::luaParamFromVar(juce::var()));

  // A script whose file can no longer be read has no parameters to set.
  REQUIRE(file.deleteFile());
  REQUIRE(!replacement->reload());
  REQUIRE(replacement->meta().params.empty() && !replacement->setParamValue("amount", Value(1.0)));
}

void testLuaSettingsSaved() {
  using Value = fiddle::LuaParamValue;
  // The saved text round-trips every kind of value exactly.
  const std::string declared =
      "return { name = 'Saved', params = {"
      " { name = 'amount', type = 'float', min = 0, max = 10, default = 2 },"
      " { name = 'count', type = 'int', min = -5, max = 5, default = 0 },"
      " { name = 'on', type = 'bool', default = true },"
      " { name = 'mode', type = 'enum', options = { 'a', 'b:1;' }, default = 'a' } },"
      " on_note = function(note, ctx) end }";
  fiddle::LuaPlugin plugin("saved.lua");
  REQUIRE(plugin.loadSaved(declared));
  REQUIRE(plugin.savedState().empty());
  REQUIRE(plugin.setParamValue("amount", Value(0.1)));
  REQUIRE(plugin.setParamValue("count", Value(std::int64_t{-3})));
  REQUIRE(plugin.setParamValue("on", Value(false)));
  REQUIRE(plugin.setParamValue("mode", Value(std::string("b:1;"))));
  plugin.setEnabled(false);
  const auto state = plugin.savedState();
  REQUIRE(state.front() == '!');
  fiddle::LuaPlugin copy("saved.lua");
  REQUIRE(copy.restoreSavedState(state));
  REQUIRE(copy.loadSaved(declared));
  REQUIRE(!copy.isEnabled() && copy.savedState() == state);
  REQUIRE(copy.paramValue("amount") == Value(0.1) && copy.paramValue("count") == Value(std::int64_t{-3}));
  REQUIRE(copy.paramValue("mode") == Value(std::string("b:1;")) && copy.paramValue("on") == Value(false));
  // A damaged text changes nothing.
  for (const std::string bad : {"x", "3:abc", "6:amountf12", "6:amountq", "5:counti;", "5:countiz;", "2:onb2", "4:modes9:a"}) {
    fiddle::LuaPlugin damaged("saved.lua");
    REQUIRE(!damaged.restoreSavedState(bad));
    REQUIRE(damaged.isEnabled() && damaged.paramOverrides().empty());
  }
  // A placeholder keeps the saved text exactly, so a later save keeps it.
  const auto placeholder = fiddle::restoreLuaPlugin("gone.lua", "", "", state);
  REQUIRE(!placeholder->isLoaded() && placeholder->savedState() == state);

  // Through a version and back, with the working setup's table too.
  Sandbox sandbox;
  const auto file = sandbox.directory.getChildFile("saved.lua");
  REQUIRE(file.replaceWithText(declared));
  fiddle::LuaPluginCatalog catalog;
  catalog.scanDirectory(sandbox.directory.getFullPathName().toStdString());
  MixerFixture f;
  const auto id = f.mixer.addStrip();
  REQUIRE(f.undo.perform(std::make_unique<fiddle::AddLuaPluginAction>(
      f.mixer, catalog, id, file.getFullPathName().toStdString())));
  REQUIRE(f.undo.perform(fiddle::SetLuaParamsAction::one(f.mixer, id, 0, "count", Value(std::int64_t{4}))));
  REQUIRE(f.undo.perform(std::make_unique<fiddle::SetLuaEnabledAction>(f.mixer, id, 0, false)));
  const auto liveState = f.mixer.getStrip(id)->luaPlugins[0]->savedState();
  REQUIRE(!liveState.empty());

  fiddle::FiddleDatabase db;
  REQUIRE(db.open(sandbox.directory.getChildFile("settings.sqlite")));
  db.clearStrips();
  db.saveStrip(*f.mixer.getStrip(id), 0);
  const auto rows = db.loadAllStrips();
  REQUIRE(rows.size() == 1 && rows[0].luaPluginStates == std::vector<std::string>{liveState});

  fiddle::versioning::VersionStore versions(*db.getVersionStorage());
  const auto root = versions.initializeEmpty();
  const auto branch = versions.getVersion(root)->branchId;
  fiddle::StateManager stateManager;
  stateManager.setVersionStore(&versions);
  stateManager.initialize(sandbox.directory.getChildFile("settings-state.bin"));
  const auto saved = stateManager.saveCurrentState(f.mixer, branch, root);
  REQUIRE(saved.succeeded());
  const auto savedState = versions.getState(versions.getVersion(saved.versionId)->stateHash);
  REQUIRE(savedState.has_value());
  const auto blob = stateManager.buildStateBlob(f.mixer, false);
  const auto fromBlob = fiddle::StateManager::deserializeBlob(blob.getData(), blob.getSize());
  REQUIRE(fromBlob.has_value() && fromBlob->strips.size() == 1 &&
          fromBlob->strips[0].luaPluginStates == std::vector<std::string>{liveState});

  // The file then loses a parameter: Use new file keeps what it still has.
  REQUIRE(file.replaceWithText(
      "return { name = 'Saved', params = {"
      " { name = 'amount', type = 'float', min = 0, max = 10, default = 2 } },"
      " on_note = function(note, ctx) end }"));

  MixerFixture restored;
  fiddle::ProjectRestoreService::Callbacks callbacks;
  const auto path = file.getFullPathName().toStdString();
  callbacks.resolveLua = [path](const std::string &) { return path; };
  fiddle::ProjectRestoreService restore(restored.mixer, versions, nullptr, std::move(callbacks));
  REQUIRE(restore.restore(*savedState).accepted);
  pumpUntil([&] { return !restore.isLoading(); });
  REQUIRE(restored.mixer.size() == 1);
  auto *strip = restored.mixer.getAllStrips()[0];
  const auto restoredPlugin = strip->luaPlugins[0];
  REQUIRE(restoredPlugin->isLoaded() && !restoredPlugin->isEnabled());
  REQUIRE(restoredPlugin->paramValue("count") == Value(std::int64_t{4}));
  REQUIRE(restoredPlugin->savedState() == liveState);

  REQUIRE(restored.undo.perform(fiddle::SetLuaParamsAction::one(restored.mixer, strip->id, 0, "amount", Value(7.0))));
  REQUIRE(restored.undo.perform(std::make_unique<fiddle::UseLuaFileAction>(restored.mixer, "saved.lua")));
  const auto fresh = strip->luaPlugins[0];
  REQUIRE(fresh != restoredPlugin && !fresh->isEnabled()); // still bypassed
  REQUIRE(fresh->paramValue("amount") == Value(7.0) && !fresh->paramValue("count"));
  REQUIRE(fresh->paramNotes().size() == 1 && fresh->paramNotes()[0].find("count") != std::string::npos);
  REQUIRE(restored.undo.undo() && strip->luaPlugins[0] == restoredPlugin);
  REQUIRE(restoredPlugin->paramValue("count") == Value(std::int64_t{4}));
}

// Fiddle's own scripts load, and declare their parameters without mistakes.
void testBundledLuaScripts() {
  const auto plugins = juce::File(__FILE__).getParentDirectory().getParentDirectory()
                           .getParentDirectory().getParentDirectory().getChildFile("scripts/plugins");
  REQUIRE(plugins.isDirectory());
  fiddle::LuaPluginCatalog catalog;
  catalog.scanDirectory(plugins.getFullPathName().toStdString());
  // Every script file and package is in the catalog: none failed to probe.
  int expected = plugins.getNumberOfChildFiles(juce::File::findFiles, "*.lua");
  for (const auto &dir : plugins.findChildFiles(juce::File::findDirectories, false))
    expected += dir.getChildFile("init.lua").existsAsFile() ? 1 : 0;
  REQUIRE(expected >= 3 && catalog.plugins().size() == static_cast<std::size_t>(expected));
  for (const auto &meta : catalog.plugins()) {
    fiddle::LuaPlugin plugin(meta.filePath);
    plugin.setLogCallback([](const std::string &, bool) {});
    REQUIRE(plugin.load());
    REQUIRE(plugin.meta().paramErrors.empty());
    // Its callbacks run without errors, on defaults and with every value changed.
    const auto play = [&] {
      plugin.reset();
      fiddle::Note note;
      note.set_note_number(60);
      note.set_start_velocity(80);
      (void)plugin.onNote(note, fiddle::LuaContext{});
      (void)plugin.onCC(1, 64, 1, fiddle::LuaContext{});
    };
    play();
    for (const auto &param : plugin.meta().params) {
      if (param.type == "bool")
        REQUIRE(plugin.setParamValue(param.name, fiddle::LuaParamValue(!std::get<bool>(param.defaultValue))));
      else if (param.type == "enum")
        REQUIRE(plugin.setParamValue(param.name, fiddle::LuaParamValue(param.options.back())));
      else
        REQUIRE(plugin.setParamValue(param.name, fiddle::LuaParamValue(param.max)));
    }
    play();
    REQUIRE(plugin.lastError().empty());
  }
  const auto *humanize = catalog.findByFileName("humanize.lua");
  REQUIRE(humanize && humanize->params.size() == 4);
  REQUIRE(humanize->params[1].label == "Timing" && humanize->params[1].unit == "ms");
  REQUIRE(humanize->params[3].control == "field" && humanize->params[3].zeroLabel == "Auto" &&
          humanize->params[3].randomize);

  // What they do: humanize moves and lengthens or shortens notes within its
  // ranges; force_staccato caps them.
  fiddle::Note note;
  note.set_note_number(60);
  note.set_start_velocity(80);
  fiddle::LuaPlugin human(humanize->filePath);
  human.setLogCallback([](const std::string &, bool) {});
  REQUIRE(human.load());
  bool moved = false, resized = false;
  for (int i = 0; i < 8; ++i) {
    const auto change = human.onNote(note, {});
    REQUIRE(change && std::abs(change->startOffsetMs) <= 15 && std::abs(change->lengthDeltaMs) <= 10 &&
            std::abs(change->velocity - 80) <= 8);
    moved = moved || change->startOffsetMs != 0;
    resized = resized || change->lengthDeltaMs != 0;
  }
  REQUIRE(moved && resized);
  fiddle::LuaPlugin staccato(catalog.findByFileName("force_staccato.lua")->filePath);
  staccato.setLogCallback([](const std::string &, bool) {});
  REQUIRE(staccato.load() && staccato.onNote(note, {})->maxLengthMs == 80);

  // Beat Emphasis: defaults keep Fiddle's beat stress; amount=0 flattens it;
  // per-beat offsets add directly in dynamic levels.
  const auto *beatMeta = catalog.findByFileName("beat_emphasis.lua");
  REQUIRE(beatMeta && beatMeta->params.size() == 5);
  fiddle::LuaPlugin beatEmphasis(beatMeta->filePath);
  beatEmphasis.setLogCallback([](const std::string &, bool) {});
  REQUIRE(beatEmphasis.load());
  fiddle::Note downbeat;
  downbeat.set_note_number(60);
  downbeat.set_start_velocity(80);
  downbeat.set_beat_prominence(0);
  (*downbeat.mutable_notation_dimensions())[fiddle::kPinnedPlaybackDimension] = 1.0f;
  (*downbeat.mutable_notation_dimensions())[fiddle::kPinnedBeatStressDimension] = 1.0f;
  const auto pass = beatEmphasis.onNote(downbeat, {});
  REQUIRE(pass && !pass->beatStress.has_value());
  REQUIRE(beatEmphasis.setParamValue("amount", fiddle::LuaParamValue(0.0)));
  const auto flat = beatEmphasis.onNote(downbeat, {});
  REQUIRE(flat && flat->beatStress.has_value() && std::abs(*flat->beatStress) < 1e-6);
  REQUIRE(beatEmphasis.setParamValue("downbeat", fiddle::LuaParamValue(0.6)));
  const auto lifted = beatEmphasis.onNote(downbeat, {});
  REQUIRE(lifted && lifted->beatStress.has_value() && std::abs(*lifted->beatStress - 0.6) < 1e-6);
  fiddle::Note offbeat = downbeat;
  offbeat.set_beat_prominence(3);
  REQUIRE(beatEmphasis.setParamValue("offbeat", fiddle::LuaParamValue(-0.3)));
  const auto dipped = beatEmphasis.onNote(offbeat, {});
  REQUIRE(dipped && dipped->beatStress.has_value() && std::abs(*dipped->beatStress - (-0.3)) < 1e-6);
}

void testLuaSavedCopies() {
  Sandbox sandbox;
  const auto file = sandbox.directory.getChildFile("shape.lua");
  const juce::String first = "return { name = 'Shape', version = '1', on_note = function(note, ctx) end }";
  const juce::String second = "return { name = 'Shape', version = '2', on_note = function(note, ctx) end }";
  REQUIRE(file.replaceWithText(first));
  fiddle::LuaPluginCatalog catalog;
  catalog.scanDirectory(sandbox.directory.getFullPathName().toStdString());

  MixerFixture f;
  const auto a = f.mixer.addStrip();
  const auto b = f.mixer.addStrip();
  for (const auto &id : {a, b})
    REQUIRE(f.undo.perform(std::make_unique<fiddle::AddLuaPluginAction>(
        f.mixer, catalog, id, file.getFullPathName().toStdString())));
  REQUIRE(f.mixer.getStrip(a)->luaPlugins[0]->fileStatus() == fiddle::LuaPlugin::FileStatus::unchanged);

  fiddle::FiddleDatabase db;
  REQUIRE(db.open(sandbox.directory.getChildFile("copies.sqlite")));
  fiddle::versioning::VersionStore versions(*db.getVersionStorage());
  const auto root = versions.initializeEmpty();
  const auto branch = versions.getVersion(root)->branchId;
  fiddle::StateManager state;
  state.setVersionStore(&versions);
  state.initialize(sandbox.directory.getChildFile("copies-state.bin"));
  const auto saved = state.saveCurrentState(f.mixer, branch, root);
  REQUIRE(saved.succeeded());
  const auto savedState = versions.getState(versions.getVersion(saved.versionId)->stateHash);
  REQUIRE(savedState.has_value());

  // The file is edited after the save.
  REQUIRE(file.replaceWithText(second));
  REQUIRE(f.mixer.getStrip(a)->luaPlugins[0]->fileStatus() == fiddle::LuaPlugin::FileStatus::changed);

  MixerFixture restored;
  fiddle::ProjectRestoreService::Callbacks callbacks;
  const auto path = file.getFullPathName().toStdString();
  callbacks.resolveLua = [path](const std::string &) { return path; };
  fiddle::ProjectRestoreService restore(restored.mixer, versions, nullptr, std::move(callbacks));
  REQUIRE(restore.restore(*savedState).accepted);
  pumpUntil([&] { return !restore.isLoading(); });
  REQUIRE(restored.mixer.size() == 2);
  for (auto *strip : restored.mixer.getAllStrips()) {
    REQUIRE(strip->luaPlugins.size() == 1 && strip->luaPlugins[0]->isLoaded());
    REQUIRE(strip->luaPlugins[0]->source() == first.toStdString());
    REQUIRE(strip->luaPlugins[0]->meta().version == "1");
    REQUIRE(strip->luaPlugins[0]->fileStatus() == fiddle::LuaPlugin::FileStatus::changed);
  }

  // Use new file: both layers switch, and Undo puts both copies back.
  const auto sourceOf = [&](int index) {
    return restored.mixer.getAllStrips()[static_cast<std::size_t>(index)]->luaPlugins[0]->source();
  };
  REQUIRE(restored.undo.perform(std::make_unique<fiddle::UseLuaFileAction>(restored.mixer, "shape.lua")));
  REQUIRE(sourceOf(0) == second.toStdString() && sourceOf(1) == second.toStdString());
  REQUIRE(restored.mixer.getAllStrips()[0]->luaPlugins[0]->fileStatus() == fiddle::LuaPlugin::FileStatus::unchanged);
  REQUIRE(restored.undo.undo());
  REQUIRE(sourceOf(0) == first.toStdString() && sourceOf(1) == first.toStdString());
  REQUIRE(restored.undo.redo());
  REQUIRE(sourceOf(0) == second.toStdString());
  // Nothing differs now, so there's nothing to do.
  REQUIRE(!restored.undo.perform(std::make_unique<fiddle::UseLuaFileAction>(restored.mixer, "shape.lua")));

  // A file that doesn't load changes nothing and says why on the layers.
  REQUIRE(file.replaceWithText("return { name = 'Shape', on_note = function(note, ctx) end"));
  auto broken = std::make_unique<fiddle::UseLuaFileAction>(restored.mixer, "shape.lua");
  REQUIRE(!broken->error().empty());
  REQUIRE(!restored.undo.perform(std::move(broken)));
  REQUIRE(sourceOf(0) == second.toStdString() && sourceOf(1) == second.toStdString());
  for (auto *strip : restored.mixer.getAllStrips())
    REQUIRE(!strip->luaPlugins[0]->fileError().empty());

  // A file that doesn't run isn't kept as a copy, so a later save can't
  // store the broken text in place of the file.
  fiddle::LuaPlugin brokenFile(file.getFullPathName().toStdString());
  REQUIRE(!brokenFile.load() && brokenFile.source().empty());

  // Fixing the file clears the error, and using it then works.
  const juce::String third = "return { name = 'Shape', version = '3', on_note = function(note, ctx) end }";
  REQUIRE(file.replaceWithText(third));
  auto *first0 = restored.mixer.getAllStrips()[0];
  REQUIRE(first0->luaPlugins[0]->fileStatus() == fiddle::LuaPlugin::FileStatus::changed);
  REQUIRE(first0->luaPlugins[0]->fileError().empty());
  REQUIRE(restored.undo.perform(std::make_unique<fiddle::UseLuaFileAction>(restored.mixer, "shape.lua")));
  REQUIRE(sourceOf(0) == third.toStdString() && sourceOf(1) == third.toStdString());

  // The working setup (strips table) and the state blob keep the copies too.
  db.saveStrip(*first0, 0);
  const auto rows = db.loadAllStrips();
  REQUIRE(rows.size() == 1);
  REQUIRE(rows[0].luaPluginFileNames == std::vector<std::string>{"shape.lua"});
  REQUIRE(rows[0].luaPluginSources == std::vector<std::string>{third.toStdString()});
  const auto blob = state.buildStateBlob(restored.mixer, false);
  const auto fromBlob = fiddle::StateManager::deserializeBlob(blob.getData(), blob.getSize());
  REQUIRE(fromBlob.has_value() && fromBlob->strips.size() == 2);
  for (const auto &strip : fromBlob->strips)
    REQUIRE(strip.luaPluginSources == std::vector<std::string>{third.toStdString()});
}

// Script randomness repeats: each layer has its own seed, and every pass
// (transport start) begins from it (docs/lua-scripts.md).
void testLuaRandomnessRepeatsEachPass() {
  Sandbox sandbox;
  const auto file = sandbox.directory.getChildFile("jitter.lua");
  REQUIRE(file.replaceWithText(
      "return { name = 'Jitter', on_note = function(note, ctx) "
      "note.velocity = math.random(1, 127) end }"));
  // A script that picks its own seed in on_reset, after Fiddle's reseed.
  const auto pinned = sandbox.directory.getChildFile("pinned.lua");
  REQUIRE(pinned.replaceWithText(
      "return { name = 'Pinned', on_reset = function() math.randomseed(7) end, "
      "on_note = function(note, ctx) note.velocity = math.random(1, 127) end }"));
  fiddle::LuaPluginCatalog catalog;
  catalog.scanDirectory(sandbox.directory.getFullPathName().toStdString());
  MixerFixture f;
  std::vector<juce::String> ids;
  for (int channel = 0; channel < 4; ++channel) {
    const auto id = f.mixer.addStrip();
    f.mixer.getStrip(id)->setInputAssignment(0, channel); // transport start reaches assigned layers
    REQUIRE(f.undo.perform(std::make_unique<fiddle::AddLuaPluginAction>(
        f.mixer, catalog, id, (channel < 2 ? file : pinned).getFullPathName().toStdString())));
    ids.push_back(id);
  }
  const auto draw = [&](int index) {
    auto &strip = *f.mixer.getStrip(ids[static_cast<std::size_t>(index)]);
    std::vector<int> velocities;
    for (int i = 0; i < 8; ++i) {
      fiddle::Note note;
      note.set_start_velocity(64);
      velocities.push_back(strip.luaPlugins[0]->onNote(note, {})->velocity);
    }
    return velocities;
  };
  // Each pass starts at the transport start, through the mixer's chain.
  f.mixer.transportStarted(f.now);
  const auto once = draw(0);
  const auto other = draw(1);
  const auto pinnedOnce = draw(2);
  REQUIRE(other != once);                 // layers have their own seeds
  REQUIRE(draw(3) == pinnedOnce);         // on_reset's own seed wins on both
  f.mixer.transportStarted(f.now + 1000);
  REQUIRE(draw(0) == once);
  REQUIRE(draw(1) == other);
  REQUIRE(draw(2) == pinnedOnce);

  // A fresh load of the same layer (as after reopening) plays the same.
  auto &first = *f.mixer.getStrip(ids[0]);
  auto again = fiddle::restoreLuaPlugin("jitter.lua", first.luaPlugins[0]->source(), "");
  REQUIRE(again->isLoaded());
  REQUIRE(first.replaceLuaPlugin(first.luaPlugins[0], again));
  f.mixer.transportStarted(f.now + 2000);
  REQUIRE(draw(0) == once);
}

// The script API (docs/lua-scripts.md): one on_note per note, whose
// decisions Fiddle carries to the note-off; checked fields; on_cc; on_reset
// with ctx.params and ctx.state.
void testLuaScriptApi() {
  std::vector<std::string> errors;
  const auto load = [&](const std::string &source) {
    auto plugin = std::make_shared<fiddle::LuaPlugin>("api.lua");
    plugin->setLogCallback([&](const std::string &msg, bool error) {
      if (error)
        errors.push_back(msg);
    });
    REQUIRE(plugin->loadSaved(source));
    return plugin;
  };
  const auto makeNote = [](uint64_t id, int pitch) {
    fiddle::Note note;
    note.set_id(id);
    note.set_channel(2);
    note.set_note_number(static_cast<uint32_t>(pitch));
    note.set_start_velocity(90);
    note.set_beat_prominence(1);
    (*note.mutable_notation_techniques())["articulation"] = "pt.legato";
    (*note.mutable_notation_techniques())["base"] = "pt.natural";
    (*note.mutable_notation_is_default())["base"] = true;
    return note;
  };
  fiddle::AnnotatorContext at;
  at.currentTimeMs = 1000;

  // Changes reach the note; no return is needed. The note-off goes to the
  // pitch and channel the note-on used, with the same techniques.
  auto changer = load(R"lua(return { on_note = function(note, ctx)
    assert(note.pitch == 60 and note.velocity == 90 and note.channel == 2 and note.beat == 1)
    assert(note.techniques.legato and not note.techniques.natural)
    note.pitch = note.pitch + 12.4
    note.velocity = 300
    note.channel = 5
    note.techniques.legato = nil
    note.techniques.staccato = true
    note.start_offset_ms = -20
    note.length_delta_ms = -30
    note:cc(11, 64)
    note:cc(64, 0, 5, "end")
  end })lua");
  fiddle::LuaAnnotator annotator(changer);
  auto start = makeNote(1, 60);
  annotator.onNoteStart(start, at);
  REQUIRE(errors.empty());
  REQUIRE(start.note_number() == 72 && start.start_velocity() == 127 && start.channel() == 5);
  REQUIRE(fiddle::collectInputTechniqueIds(start) == std::set<std::string>{"pt.staccato"});
  REQUIRE(start.notation_techniques().at("base") == "pt.natural"); // defaults stay
  REQUIRE(annotator.noteStartOffsetMs() == -20 && annotator.scheduledNoteOffMs() < 0);
  REQUIRE(start.during_note_size() == 1 && start.during_note(0).param1() == 11 &&
          start.during_note(0).param2() == 64 && start.post_note_size() == 0);
  auto end = makeNote(1, 60);
  at.currentTimeMs = 1500;
  annotator.onNoteEnd(end, at);
  REQUIRE(end.note_number() == 72 && end.channel() == 5 && !annotator.noteSuppressed());
  REQUIRE(fiddle::collectInputTechniqueIds(end) == std::set<std::string>{"pt.staccato"});
  REQUIRE(annotator.durationAdjustMs() == -50); // moved 20 earlier, 30 shorter
  REQUIRE(end.post_note_size() == 1 && end.post_note(0).param1() == 64 && end.post_note(0).delay_ms() == 5);

  // The expression map after it chooses from the script's techniques.
  auto map = std::make_shared<fiddle::ExpressionMapData>();
  map->combinations.push_back(fiddle::TechniqueCombination{.name = "Legato", .techniqueIDs = {"pt.legato"}});
  map->combinations.push_back(fiddle::TechniqueCombination{.name = "Staccato", .techniqueIDs = {"pt.staccato"}});
  fiddle::AnnotatorChain chain;
  chain.add(std::make_unique<fiddle::LuaAnnotator>(changer));
  auto expression = std::make_unique<fiddle::ExpressionMapAnnotator>(map);
  auto *mapAnnotator = expression.get();
  chain.add(std::move(expression));
  map->combinations.back().lengthFactor = 0.5f;
  auto chained = makeNote(2, 60);
  chain.onNoteStart(chained, at);
  REQUIRE(mapAnnotator->lastAnnotationRecord()->baseSwitchName == "Staccato");
  // At the note-off the map still finds the note the script changed.
  auto chainedEnd = makeNote(2, 60);
  chainedEnd.set_duration_samples(44100); // 1 s
  chain.onNoteEnd(chainedEnd, at);
  REQUIRE(chainedEnd.note_number() == 72 && chainedEnd.channel() == 5);
  REQUIRE(chain.durationAdjustMs() < -500); // the script's -50, and staccato's half length

  // Shortened no further than 10 ms; a note Dorico sent shorter isn't
  // lengthened.
  auto shortener = load("return { on_note = function(note) note.length_delta_ms = -1000 end }");
  fiddle::LuaAnnotator shortening(shortener);
  auto shortNote = makeNote(3, 60);
  at.currentTimeMs = 2000;
  shortening.onNoteStart(shortNote, at);
  at.currentTimeMs = 2100;
  shortNote = makeNote(3, 60);
  shortening.onNoteEnd(shortNote, at);
  REQUIRE(shortening.durationAdjustMs() == -90);
  shortNote = makeNote(4, 60);
  shortening.onNoteStart(shortNote, at);
  at.currentTimeMs = 2105;
  shortNote = makeNote(4, 60);
  shortening.onNoteEnd(shortNote, at);
  REQUIRE(shortening.durationAdjustMs() == 0);

  // A dropped note's note-off is dropped too, even if the script is
  // bypassed in between; caps are at least 10 ms; timing is clamped.
  auto dropper = load(R"lua(return { on_note = function(note)
    if note.pitch == 61 then note.drop = true end
    note.max_length_ms = 2
    note.start_offset_ms = 9000
  end })lua");
  fiddle::LuaAnnotator dropping(dropper);
  auto dropped = makeNote(5, 61);
  dropping.onNoteStart(dropped, at);
  REQUIRE(dropping.noteSuppressed());
  dropper->setEnabled(false);
  dropped = makeNote(5, 61);
  dropping.onNoteEnd(dropped, at);
  REQUIRE(dropping.noteSuppressed());
  dropper->setEnabled(true);
  auto capped = makeNote(6, 62);
  dropping.onNoteStart(capped, at);
  REQUIRE(!dropping.noteSuppressed() && dropping.scheduledNoteOffMs() == 10);
  REQUIRE(dropping.noteStartOffsetMs() == fiddle::kLuaMaxStartOffsetMs);

  // Mistakes are errors that name the field, and leave the note as it came.
  for (const std::string body : {"note.velcity = 3", "local v = note.velcity", "note.id = 3",
                                 "note.velocity = 'loud'", "note.drop = 1", "note.techniques = 'staccato'",
                                 "note:cc(200, 1)", "note:cc(1, 2, 0, 'middle')", "note:cc(1, 2, 0/0)",
                                 "note:cc(1, 2, math.huge)", "note.cc(11, 64, 10)", "local x = ctx.params.typo",
                                 "ctx.params.step = 3", "note.pitch = nil"}) {
    errors.clear();
    auto wrong = load("return { params = { { name = 'step', type = 'int', min = 1, max = 4 } },"
                      " on_note = function(note, ctx) note.velocity = 1; " + body + " end }");
    fiddle::LuaAnnotator checking(wrong);
    auto untouched = makeNote(7, 60);
    checking.onNoteStart(untouched, at);
    REQUIRE(untouched.start_velocity() == 90 && untouched.during_note_size() == 0);
    REQUIRE(errors.size() == 1);
  }
  errors.clear();
  REQUIRE(load("return { on_note = function(note) note.techniques = { 'staccato', '' } end }")
              ->onNote(makeNote(8, 60), {})->techniques == std::set<std::string>{"pt.staccato"});
  // drop may be cleared like any field; controllers keep the order sent.
  const auto ordered = load(R"lua(return { on_note = function(note)
    note.drop = nil
    assert(not note.drop and note.max_length_ms == nil)
    for i = 1, 20 do note:cc(i, i) end
  end })lua")->onNote(makeNote(8, 60), {});
  REQUIRE(ordered && !ordered->drop && ordered->controllers.size() == 20);
  for (int i = 0; i < 20; ++i)
    REQUIRE(ordered->controllers[static_cast<std::size_t>(i)].number == i + 1);
  REQUIRE(errors.empty());

  // on_cc changes or drops live controllers.
  auto controllers = load(R"lua(return { on_cc = function(cc, ctx)
    if cc.number == 64 then cc.drop = true end
    if cc.number == 1 then cc.number = 11; cc.value = cc.value // 2; cc.channel = 3 end
  end })lua");
  fiddle::LuaAnnotator ccs(controllers);
  int number = 1, value = 100, channel = 2;
  REQUIRE(ccs.transformCC(number, value, channel, at) && number == 11 && value == 50 && channel == 3);
  number = 64;
  REQUIRE(!ccs.transformCC(number, value, channel, at));
  number = 7, value = 90, channel = 2;
  REQUIRE(ccs.transformCC(number, value, channel, at) && number == 7 && value == 90 && channel == 2);
  // A mistake in on_cc leaves the controller as it came.
  auto badCc = load("return { on_cc = function(cc) cc.number = 3; cc.value = 'x' end }");
  fiddle::LuaAnnotator badCcs(badCc);
  number = 1, value = 100, channel = 2;
  errors.clear();
  REQUIRE(badCcs.transformCC(number, value, channel, at) && number == 1 && value == 100);
  REQUIRE(errors.size() == 1);
  errors.clear();

  // ctx: params, state (emptied by every reset), tempo and time.
  auto counting = load(R"lua(return {
    params = { { name = 'step', type = 'int', min = 1, max = 4, default = 2 } },
    on_reset = function(ctx) assert(ctx.state.count == nil) ctx.state.count = 0 end,
    on_note = function(note, ctx)
      ctx.state.count = ctx.state.count + ctx.params.step
      note.velocity = ctx.state.count
      assert(ctx.harmony == nil)
      assert(ctx.tempo_bpm == 90 and ctx.time_ms == 2105)
    end })lua");
  fiddle::LuaContext context;
  context.tempoBpm = 90;
  context.timeMs = 2105;
  REQUIRE(counting->onNote(makeNote(9, 60), context)->velocity == 2);
  REQUIRE(counting->onNote(makeNote(9, 60), context)->velocity == 4);
  counting->setEnabled(false);
  counting->reset(); // bypassed scripts start over too
  counting->setEnabled(true);
  REQUIRE(counting->onNote(makeNote(9, 60), context)->velocity == 2);
  REQUIRE(errors.empty());

  // A script loads again and again from its file (each run a fresh state).
  Sandbox files;
  const auto again = files.directory.getChildFile("again.lua");
  REQUIRE(again.replaceWithText("return { params = { { name = 'v', type = 'int', min = 1, max = 127, default = 33 } },"
                                " on_note = function(note, ctx) note.velocity = ctx.params.v end }"));
  fiddle::LuaPlugin reloading(again.getFullPathName().toStdString());
  reloading.setLogCallback([](const std::string &, bool) {});
  REQUIRE(reloading.load() && reloading.load() && reloading.reload());
  REQUIRE(reloading.onNote(makeNote(10, 60), {})->velocity == 33);

  // A script for the earlier API doesn't run, says why, and isn't offered.
  fiddle::LuaPlugin old("old.lua");
  old.setLogCallback([](const std::string &, bool) {});
  REQUIRE(!old.loadSaved("return { on_note_start = function(note, ctx) return note end }"));
  REQUIRE(old.lastError().find("earlier script API") != std::string::npos);
  Sandbox sandbox;
  REQUIRE(sandbox.directory.getChildFile("old.lua").replaceWithText(
      "return { on_note_start = function(note, ctx) return note end }"));
  fiddle::LuaPluginCatalog catalog;
  catalog.scanDirectory(sandbox.directory.getFullPathName().toStdString());
  REQUIRE(catalog.plugins().empty());

  // A version's copy for the earlier API: its card says why it doesn't run
  // and, once the file is updated, offers it; Use new file keeps the values,
  // and Undo brings the old copy back.
  using Value = fiddle::LuaParamValue;
  const auto file = sandbox.directory.getChildFile("migrate.lua");
  REQUIRE(file.replaceWithText("return { params = { { name = 'amount', type = 'float', min = 0, max = 10, default = 2 } },"
                               " on_note = function(note, ctx) end }"));
  MixerFixture f;
  REQUIRE(f.mixer.tempoBpm() == 120.0);
  f.mixer.setTempoBpm(96.0);
  REQUIRE(f.mixer.tempoBpm() == 96.0);
  f.mixer.setTempoBpm(0.0);
  REQUIRE(f.mixer.tempoBpm() == 120.0);
  f.mixer.setTempoBpm(-10.0);
  REQUIRE(f.mixer.tempoBpm() == 120.0);
  const auto id = f.mixer.addStrip();
  auto *strip = f.mixer.getStrip(id);
  auto copy = std::make_shared<fiddle::LuaPlugin>(file.getFullPathName().toStdString());
  copy->setLogCallback([](const std::string &, bool) {});
  copy->setParamOverrides({{"amount", Value(7.0)}});
  REQUIRE(!copy->loadSaved("return { params = { { name = 'amount', type = 'float', min = 0, max = 10, default = 2 } },"
                           " on_note_start = function(note, ctx) return note end }"));
  strip->addLuaPlugin(copy);
  const auto card = strip->toJson()["luaPlugins"][0];
  REQUIRE(!static_cast<bool>(card["loaded"]) && card["loadError"].toString().contains("earlier script API"));
  REQUIRE(card["fileStatus"].toString() == "changed");
  REQUIRE(f.undo.perform(std::make_unique<fiddle::UseLuaFileAction>(f.mixer, "migrate.lua")));
  REQUIRE(strip->luaPlugins[0] != copy && strip->luaPlugins[0]->isLoaded());
  REQUIRE(strip->luaPlugins[0]->paramValue("amount") == Value(7.0));
  REQUIRE(!strip->toJson()["luaPlugins"][0].hasProperty("loadError"));
  REQUIRE(f.undo.undo() && strip->luaPlugins[0] == copy);

  // A version saved before copies were kept, whose file doesn't run: the
  // file counts as unchanged (nothing new to offer) until it's edited.
  fiddle::LuaPlugin legacy(sandbox.directory.getChildFile("old.lua").getFullPathName().toStdString());
  legacy.setLogCallback([](const std::string &, bool) {});
  REQUIRE(!legacy.load() && legacy.fileStatus() == fiddle::LuaPlugin::FileStatus::unchanged);
}

void testLuaBeatStressAndDynamicApi() {
  std::vector<std::string> errors;
  const auto load = [&](const std::string &source) {
    auto plugin = std::make_shared<fiddle::LuaPlugin>("beat_api.lua");
    plugin->setLogCallback([&](const std::string &msg, bool err) {
      if (err) errors.push_back(msg);
    });
    REQUIRE(plugin->loadSaved(source));
    return plugin;
  };
  const fiddle::DoricoDynamics bridgeLinear{0.5, 1.0, 1.0, fiddle::kBridgeDynamicsMinLevel,
                                            fiddle::kBridgeDynamicsMaxLevel, 0, 0, 0, 0};
  const auto pinned = [&](uint64_t id, const char *pt, double level, bool cc, int beat, bool pinnedBeat) {
    fiddle::Note note;
    note.set_id(id);
    note.set_channel(2);
    note.set_note_number(60);
    note.set_beat_prominence(beat);
    note.set_dynamics_mode(cc ? fiddle::Note::CC : fiddle::Note::VELOCITY);
    (*note.mutable_notation_techniques())["base"] = pt;
    (*note.mutable_notation_dimensions())[fiddle::kPinnedPlaybackDimension] = 1.0f;
    if (pinnedBeat)
      (*note.mutable_notation_dimensions())[fiddle::kPinnedBeatStressDimension] = 1.0f;
    const int encoded = bridgeLinear.midiValue(level);
    if (cc) {
      note.set_start_velocity(100);
      auto *point = (*note.mutable_cc_automation())[1].add_points();
      point->set_value(static_cast<uint32_t>(encoded));
    } else {
      note.set_start_velocity(static_cast<uint32_t>(encoded));
    }
    return note;
  };

  // note.dynamic is read-only (number when pinned, nil when unpinned),
  // note.beat_stress is seeded from Fiddle's beat stress, and note.dynamic_delta
  // carries across chained scripts to both CC and velocity switches.
  auto inspectAndBoost = load(R"lua(return { on_note = function(note, ctx)
    assert(note.dynamic ~= nil and math.abs(note.dynamic - 0.5) < 0.15)
    assert(math.abs(note.beat_stress - 0.25) < 1e-6)
    assert(note.dynamic_delta == 0)
    note.beat_stress = 0.0
    note.dynamic_delta = 0.5
  end })lua");
  auto addMore = load(R"lua(return { on_note = function(note, ctx)
    assert(note.beat_stress == 0.0)
    assert(math.abs(note.dynamic_delta - 0.5) < 1e-6)
    note.dynamic_delta = note.dynamic_delta + 0.5
  end })lua");

  auto em = std::make_shared<fiddle::ExpressionMapData>();
  em->combinations.push_back(fiddle::TechniqueCombination{
      .name = "Long", .techniqueIDs = {"pt.natural"},
      .volumeType = fiddle::VolumeType::kCC, .volumeCC = 1});
  em->combinations.push_back(fiddle::TechniqueCombination{
      .name = "Short", .techniqueIDs = {"pt.staccato"},
      .volumeType = fiddle::VolumeType::kNoteVelocity});

  fiddle::AnnotatorChain chain;
  chain.add(std::make_unique<fiddle::LuaAnnotator>(inspectAndBoost));
  chain.add(std::make_unique<fiddle::LuaAnnotator>(addMore));
  chain.add(std::make_unique<fiddle::ExpressionMapAnnotator>(em));

  fiddle::AnnotatorContext at;
  const double encodedLevel = fiddle::bridgeDynamicLevel(bridgeLinear.midiValue(0.5));
  const int expectedValue = at.doricoDynamics.midiValue(encodedLevel + 1.0); // beat_stress=0, dynamic_delta=1.0

  auto ccNote = pinned(1, "pt.natural", 0.5, true, 0, true);
  chain.onNoteStart(ccNote, at);
  REQUIRE(errors.empty());
  REQUIRE(ccNote.during_note_size() == 1 && ccNote.during_note(0).param2() == expectedValue);

  auto velNote = pinned(2, "pt.staccato", 0.5, false, 0, true);
  chain.onNoteStart(velNote, at);
  REQUIRE(errors.empty());
  REQUIRE(static_cast<int>(velNote.start_velocity()) == expectedValue);

  // Unpinned note: note.dynamic is nil; writing note.dynamic always errors.
  auto checkUnpinned = load(R"lua(return { on_note = function(note)
    assert(note.dynamic == nil)
    assert(note.beat_stress == 0)
  end })lua");
  fiddle::Note unpinned;
  unpinned.set_id(3);
  unpinned.set_note_number(60);
  unpinned.set_start_velocity(80);
  unpinned.set_beat_prominence(0);
  fiddle::LuaAnnotator unpinnedAnn(checkUnpinned);
  unpinnedAnn.onNoteStart(unpinned, at);
  REQUIRE(errors.empty());

  auto writeDynamic = load("return { on_note = function(note) note.dynamic = 1.0 end }");
  fiddle::LuaAnnotator badWrite(writeDynamic);
  auto n4 = pinned(4, "pt.natural", 0.5, true, 0, true);
  badWrite.onNoteStart(n4, at);
  REQUIRE(errors.size() == 1 && errors[0].find("can't be changed") != std::string::npos);
  errors.clear();
  auto n5 = unpinned;
  badWrite.onNoteStart(n5, at);
  REQUIRE(errors.size() == 1 && errors[0].find("can't be changed") != std::string::npos);
  errors.clear();

  // layerDynamics and isUnpitched in AnnotatorContext seed note.beat_stress.
  auto checkUnpitched = load(R"lua(return { on_note = function(note)
    assert(math.abs(note.beat_stress - 0.55) < 1e-6)
  end })lua");
  fiddle::AnnotatorContext unpAt;
  fiddle::DoricoDynamics customDyn;
  customDyn.unpitchedPrimaryBeatStress = 0.55;
  unpAt.layerDynamics = customDyn;
  unpAt.isUnpitched = true;
  auto n6 = pinned(6, "pt.staccato", 0.5, false, 0, true);
  fiddle::LuaAnnotator(checkUnpitched).onNoteStart(n6, unpAt);
  REQUIRE(errors.empty());

  // Legacy 15-override note (no kPinnedBeatStressDimension): note.beat_stress
  // starts at 0, and setting it explicitly overrides downstream dynamics.
  auto overrideLegacy = load(R"lua(return { on_note = function(note)
    assert(note.beat_stress == 0)
    note.beat_stress = 0.5
  end })lua");
  fiddle::AnnotatorChain legacyChain;
  legacyChain.add(std::make_unique<fiddle::LuaAnnotator>(overrideLegacy));
  legacyChain.add(std::make_unique<fiddle::ExpressionMapAnnotator>(em));
  auto legacyNote = pinned(7, "pt.natural", 0.5, true, 0, false);
  legacyChain.onNoteStart(legacyNote, at);
  REQUIRE(errors.empty());
  REQUIRE(legacyNote.during_note_size() == 1 &&
          legacyNote.during_note(0).param2() == at.doricoDynamics.midiValue(encodedLevel + 0.5));

  // ProjectSettings V4 serialization: default beat stress emits no extra line;
  // custom beat stress round-trips and out-of-range values are rejected.
  fiddle::ProjectSettings def;
  const std::string defSer = def.serialize();
  REQUIRE(fiddle::ProjectSettings::deserialize(defSer) == def);
  fiddle::ProjectSettings custom;
  custom.doricoDynamics.primaryBeatStress = 0.4;
  custom.doricoDynamics.beatStress = 0.15;
  custom.doricoDynamics.unpitchedPrimaryBeatStress = 0.5;
  custom.doricoDynamics.unpitchedBeatStress = 0.2;
  const std::string customSer = custom.serialize();
  REQUIRE(customSer != defSer);
  const auto roundTripped = fiddle::ProjectSettings::deserialize(customSer);
  REQUIRE(roundTripped == custom);
  // Out-of-range beat stress on the optional line falls back to defaults safely.
  const std::string badLine = defSer + "99.0 0.1 0.35 0.15\n";
  REQUIRE(fiddle::ProjectSettings::deserialize(badLine).doricoDynamics == fiddle::DoricoDynamics{});
}

void testMetronomeTempoTrackerSnapWindow() {
  fiddle::MetronomeTempoTracker tracker;
  tracker.setSampleRate(48000.0);
  // 120 BPM => 0.5 s/beat => 15% = 75 ms, clamped to 25 ms = 1200 samples.
  tracker.onBeat(83, 1000);
  tracker.onBeat(79, 25000);
  REQUIRE(std::abs(tracker.getCurrentBpm() - 120.0) < 0.5);
  REQUIRE(tracker.beatSnapSamples() == 1200);

  // 96 kHz scales the 25 ms cap to 2400 samples.
  tracker.reset();
  tracker.setSampleRate(96000.0);
  tracker.onBeat(83, 1000);
  tracker.onBeat(79, 49000);
  REQUIRE(tracker.beatSnapSamples() == 2400);

  // Fast tempo (480 BPM => 125 ms/beat => 15% = 18.75 ms = 900 samples at 48 kHz):
  // a 16th-note offset (31.25 ms = 1500 samples) must be classified as OffBeat,
  // not snapped to the beat!
  tracker.reset();
  tracker.setSampleRate(48000.0);
  tracker.onBeat(83, 1000);
  tracker.onBeat(79, 7000);  // 125 ms = 480 BPM
  tracker.onBeat(71, 13000); // compound subdivision click
  REQUIRE(tracker.beatSnapSamples() == 900);
  REQUIRE(tracker.getProminenceAt(7000) == fiddle::MetronomeTempoTracker::kProminenceMedium);
  REQUIRE(tracker.getProminenceAt(7000 + 1500) == fiddle::MetronomeTempoTracker::kProminenceOffBeat);
  REQUIRE(tracker.getProminenceAt(13000) == fiddle::MetronomeTempoTracker::kProminenceWeak);

  // Custom metronome MIDI note numbers work instead of hardcoded 83/79.
  tracker.reset();
  tracker.downbeatNote = 76;
  tracker.otherBeatNote = 77;
  tracker.onBeat(76, 1000);
  tracker.onBeat(77, 25000);
  REQUIRE(std::abs(tracker.getCurrentBpm() - 120.0) < 0.5);
  REQUIRE(tracker.getProminenceAt(1000) == fiddle::MetronomeTempoTracker::kProminenceStrong);
  REQUIRE(tracker.getProminenceAt(25000) == fiddle::MetronomeTempoTracker::kProminenceMedium);
}

void testMetronomeHealthTracker() {
  using Health = fiddle::MetronomeHealthTracker;
  Health health;
  REQUIRE(health.snapshot().status == Health::Status::Idle);
  REQUIRE(!health.snapshot().dismissed);

  // Auditioning notes in Write mode (transport stopped) never triggers Missing.
  health.onMusicalNote();
  REQUIRE(!health.tick(10000.0, 120.0));
  REQUIRE(health.snapshot().status == Health::Status::Idle);

  // Normal playback with a click transitions to Receiving and stays there after Stop.
  health.onTransportStart(1000.0);
  REQUIRE(health.onBeat());
  REQUIRE(!health.onBeat()); // repeated beats don't spam status updates
  REQUIRE(health.snapshot().status == Health::Status::Receiving);
  REQUIRE(!health.tick(5000.0, 120.0));
  REQUIRE(!health.onTransportStop(5000.0, 120.0));
  REQUIRE(health.snapshot().status == Health::Status::Receiving);

  // Short Play/Stop tap without clicks doesn't false-alarm.
  health.reset();
  health.onTransportStart(1000.0);
  health.onMusicalNote();
  REQUIRE(!health.onTransportStop(1800.0, 120.0));
  REQUIRE(health.snapshot().status == Health::Status::Idle);

  // Playback with musical notes flags Missing at 2s (120 BPM) and persists after Stop.
  health.onTransportStart(2000.0);
  health.onMusicalNote();
  REQUIRE(!health.tick(3999.0, 120.0));
  REQUIRE(health.tick(4000.0, 120.0));
  REQUIRE(health.snapshot().status == Health::Status::Missing);
  REQUIRE(!health.onTransportStop(4500.0, 120.0));
  REQUIRE(health.snapshot().status == Health::Status::Missing);

  // Dismiss hides the warning across further click-less playbacks.
  REQUIRE(health.dismiss());
  REQUIRE(!health.dismiss());
  REQUIRE(health.snapshot().dismissed);
  health.onTransportStart(5000.0);
  health.onMusicalNote();
  REQUIRE(!health.tick(9000.0, 120.0));
  REQUIRE(health.snapshot().status == Health::Status::Missing);
  REQUIRE(health.snapshot().dismissed);

  // Receiving a beat auto-clears Missing and clears dismissal; losing clicks later warns again.
  REQUIRE(health.onBeat());
  REQUIRE(health.snapshot().status == Health::Status::Receiving);
  REQUIRE(!health.snapshot().dismissed);
  REQUIRE(!health.onTransportStop(9500.0, 120.0));
  health.onTransportStart(10000.0);
  REQUIRE(!health.tick(12999.0, 120.0)); // silent playback waits 3s
  REQUIRE(health.tick(13000.0, 120.0));
  REQUIRE(health.snapshot().status == Health::Status::Missing);
  REQUIRE(!health.snapshot().dismissed);

  // Slow tempo (quarter=50 -> 1200 ms, e.g. 2/2 half-note = 2400 ms) scales
  // the note threshold to 3000 ms, and onTransportStop catches Missing if the
  // timer hasn't ticked yet.
  REQUIRE(health.reset());
  REQUIRE(health.snapshot().status == Health::Status::Idle);
  health.onTransportStart(0.0);
  health.onMusicalNote();
  REQUIRE(!health.tick(2500.0, 50.0)); // < 2.5 quarters (3000 ms)
  REQUIRE(health.onTransportStop(3100.0, 50.0));
  REQUIRE(health.snapshot().status == Health::Status::Missing);
}

void testFrozenSaveCapturesEachPluginOnce() {
  Sandbox sandbox;
  fiddle::FiddleDatabase db;
  REQUIRE(db.open(sandbox.directory.getChildFile("single-capture.sqlite")));
  fiddle::versioning::VersionStore versions(*db.getVersionStorage());
  const auto root = versions.initializeEmpty();
  const auto branch = versions.getVersion(root)->branchId;

  MixerFixture f;
  const auto first = f.instrument(0.1f, 1);
  (void)f.instrument(0.2f, 2);
  REQUIRE(f.commands.addGroupBus("Frozen", {first}));
  addEffect(f.mixer.getStrip(first)->audioEngine(), "strip-frozen", 2.0f);
  addEffect(f.mixer.getAllGroupBuses().front()->audioEngine(), "bus-frozen", 0.5f);
  fiddle::MasterInsertSnapshot master;
  master.slotId = "master-frozen";
  master.description = description(false);
  REQUIRE(f.mixer.masterAudio().insertProcessor(
      master, 0, std::make_unique<SignalProcessor>(false, 1.0f)));

  const auto before = SignalProcessor::stateCaptures;
  f.mixer.capturePluginStateCachesForSave();
  REQUIRE(SignalProcessor::stateCaptures == before + 5); // two instruments, three FX

  // Session/database serialization and the version commit both consume the
  // frozen caches. Neither may re-enter vendor getStateInformation().
  for (auto *strip : f.mixer.getAllStrips()) {
    REQUIRE(!strip->cachedPluginState().isEmpty());
    (void)strip->audioEngine().snapshotAll(false);
  }
  (void)f.mixer.getAllGroupBuses().front()->audioEngine().snapshotAll(false);
  (void)f.mixer.masterAudio().snapshotAll(false);
  fiddle::StateManager state;
  state.setVersionStore(&versions);
  state.initialize(sandbox.directory.getChildFile("state.bin"));
  const auto saved = state.saveCurrentState(
      f.mixer, branch, root, std::nullopt, false);
  REQUIRE(saved.kind == fiddle::versioning::ProjectSaveResult::Kind::Committed);
  REQUIRE(SignalProcessor::stateCaptures == before + 5);
  // A balance-only edit publishes host compatibility state using frozen
  // plug-in bytes, without taking control of the audio render thread.
  REQUIRE(f.commands.setStripBalance(first, -0.25f));
  REQUIRE(f.commands.setGroupBusBalance(f.mixer.getAllGroupBuses().front()->id, 0.5f));
  const auto controls = fiddle::AudioProcessingGate::controlCount();
  const auto blob = state.buildStateBlob(f.mixer, false);
  REQUIRE(SignalProcessor::stateCaptures == before + 5);
  REQUIRE(fiddle::AudioProcessingGate::controlCount() == controls);
  const auto decoded = fiddle::StateManager::deserializeBlob(blob.getData(), blob.getSize());
  REQUIRE(decoded && decoded->strips.size() == 2);
  const auto &audioBytes = decoded->strips.front().audioInsertState;
  REQUIRE(fiddle::deserializeStripAudioSnapshot(audioBytes.getData(), audioBytes.getSize()).balance == -0.25f);
}

void testSessionBalancePersistence() {
  Sandbox sandbox;
  const auto file = sandbox.directory.getChildFile("balance.sqlite");
  juce::String id;
  {
    fiddle::FiddleDatabase db;
    REQUIRE(db.open(file));
    MixerFixture f;
    id = f.instrument(0.1f, 1);
    auto *strip = f.mixer.getStrip(id);
    REQUIRE(strip->audioEngine().setBalance(-0.75f));
    db.saveStrip(*strip, 0);
    db.saveStripAudio(id, strip->audioEngine().snapshotAll(false));
    strip->setGainDb(-3);
    db.saveStrip(*strip, 0); // Later gain edits must not reset the balance column.
  }
  {
    fiddle::FiddleDatabase db;
    REQUIRE(db.open(file));
    const auto rows = db.loadAllStrips();
    REQUIRE(rows.size() == 1 && rows.front().id == id);
    REQUIRE(rows.front().audio.balance == -0.75f);
  }
}

void testLibraryCatalogHistory() {
  Sandbox sandbox;
  fiddle::FiddleDatabase db;
  REQUIRE(db.open(sandbox.directory.getChildFile("catalog-history.sqlite")));
  auto &repository = *db.getLibraryRoutingRepository();
  fiddle::UndoManager libraryHistory, projectHistory;
  fiddle::LibraryCatalogSnapshot snapshot;
  snapshot.id = "catalog"; snapshot.name = "Catalog"; snapshot.vendor = "Vendor";
  snapshot.exists = true;
  fiddle::LibraryPatchRow patch;
  patch.id = "patch"; patch.libraryId = snapshot.id; patch.pluginUid = 101;
  patch.pluginState = {1, 2, 3}; patch.name = "Original";
  snapshot.patches = {patch};
  REQUIRE(libraryHistory.perform(std::make_unique<fiddle::LibraryCatalogAction>(repository, snapshot)));
  REQUIRE(!libraryHistory.perform(std::make_unique<fiddle::LibraryCatalogAction>(repository, snapshot)));
  REQUIRE(libraryHistory.undo());
  REQUIRE(!repository.captureLibrary("catalog")->exists);
  REQUIRE(libraryHistory.redo());
  REQUIRE(repository.getPatch("patch")->pluginState == patch.pluginState);
  snapshot.patches[0].pluginState = {4, 5, 6};
  REQUIRE(libraryHistory.perform(std::make_unique<fiddle::LibraryCatalogAction>(repository, snapshot)));
  const auto savedRevision = repository.getPatch("patch")->revision;
  REQUIRE(libraryHistory.undo());
  REQUIRE(repository.getPatch("patch")->pluginState == patch.pluginState);
  REQUIRE(libraryHistory.redo());
  REQUIRE(repository.getPatch("patch")->revision == savedRevision);
  fiddle::LibraryCatalogSnapshot removed; removed.id = "catalog";
  REQUIRE(libraryHistory.perform(std::make_unique<fiddle::LibraryCatalogAction>(repository, removed)));
  REQUIRE(libraryHistory.undo());
  fiddle::ChairRow chair;
  chair.id = "chair"; chair.instrumentEntityId = "violin"; chair.name = "Violin"; chair.flatIndex = 1;
  REQUIRE(repository.upsertChair(chair));
  REQUIRE(repository.createLayerFromPatch("layer", "chair", "patch", 0));
  REQUIRE(!libraryHistory.redo());
  REQUIRE(libraryHistory.canRedo());
  REQUIRE(repository.getLayer("layer")->sourcePatchRevision == savedRevision);
  REQUIRE(repository.deleteLayer("layer"));
  REQUIRE(libraryHistory.redo());
  REQUIRE(libraryHistory.undo());
  REQUIRE(repository.getPatch("patch")->pluginState == snapshot.patches[0].pluginState);
  REQUIRE(!projectHistory.canUndo() && projectHistory.isAtSavePoint());
}

void testRetainedLibraryPreviews() {
  juce::AudioPluginFormatManager manager;
  auto *factory = new TestPluginFormat();
  manager.addFormat(std::unique_ptr<juce::AudioPluginFormat>(factory));
  fiddle::LibraryPatchPreviewHost host(manager);
  const float original = 0.125f;
  juce::MemoryBlock initial(&original, sizeof(original));
  bool completed = false;
  REQUIRE(host.open("a", "Test A", description(true), initial,
    [&](bool success, const juce::String &) { REQUIRE(success); completed = true; }));
  pumpUntil([&] { return completed; });
  auto *processor = SignalProcessor::lastCreated.load();
  const float edited = 0.75f;
  processor->setStateInformation(&edited, sizeof(edited));
  std::vector<std::uint8_t> captured;
  REQUIRE(host.captureState("a", 101, captured));
  REQUIRE(stateAmount(juce::MemoryBlock(captured.data(), captured.size())) == edited);
  host.seedState("copy", 101, captured);
  host.showOnly({"copy"}); // A deleted/replaced row is hidden, not destroyed.
  REQUIRE(host.size() == 1);
  completed = false;
  REQUIRE(host.open("a", "Restored A", description(true), {},
    [&](bool success, const juce::String &) { REQUIRE(success); completed = true; }));
  REQUIRE(completed && SignalProcessor::lastCreated.load() == processor);
  REQUIRE(host.captureState("a", 101, captured));
  REQUIRE(stateAmount(juce::MemoryBlock(captured.data(), captured.size())) == edited);
  const float later = 0.5f;
  processor->setStateInformation(&later, sizeof(later));
  REQUIRE(host.captureState("copy", 101, captured));
  REQUIRE(stateAmount(juce::MemoryBlock(captured.data(), captured.size())) == edited);
  REQUIRE(!host.captureState("a", 102, captured));
  host.seedState("empty", 101, {});
  REQUIRE(host.captureState("empty", 101, captured) && captured.empty());
  factory->defer = true;
  completed = false;
  REQUIRE(host.open("pending", "Pending", description(true), initial,
    [&](bool success, const juce::String &) { REQUIRE(success); completed = true; }));
  pumpUntil([&] { return !factory->pending.empty(); });
  REQUIRE(host.isLoading());
  REQUIRE(host.captureState("pending", 101, captured));
  REQUIRE(stateAmount(juce::MemoryBlock(captured.data(), captured.size())) == original);
  host.showOnly({"a"});
  REQUIRE(!host.isLoading());
  factory->completeAll();
  pumpUntil([&] { return completed; });
  REQUIRE(host.captureState("pending", 101, captured));
  REQUIRE(stateAmount(juce::MemoryBlock(captured.data(), captured.size())) == original);
  host.retainOnly({"a"});
  REQUIRE(host.size() == 1 && !host.captureState("copy", 101, captured));
  host.closeAll();
  REQUIRE(host.size() == 0 && !host.captureState("copy", 101, captured));
}

void testLayerLibrarySetupUndo() {
  Sandbox sandbox;
  fiddle::FiddleDatabase db;
  REQUIRE(db.open(sandbox.directory.getChildFile("layer-refresh.sqlite")));
  auto &repository = *db.getLibraryRoutingRepository();
  MixerFixture f;
  auto format = std::make_unique<TestPluginFormat>();
  auto *factory = format.get();
  f.mixer.getFormatManager().addFormat(std::move(format));
  const auto a = f.instrument(0.125f, 1), b = f.instrument(0.25f, 2);
  const auto unrelated = f.instrument(0.375f, 3);
  auto *first = f.mixer.getStrip(a);
  auto *second = f.mixer.getStrip(b);
  std::vector<fiddle::LayerLibrarySetup> targets;
  for (const auto &id : {a, b}) {
    fiddle::ChairRow chair;
    chair.id = "chair-" + id.toStdString(); chair.name = "Violin";
    chair.instrumentEntityId = "test.violin";
    REQUIRE(repository.insertChairWithStableAssignment(chair));
    auto *strip = f.mixer.getStrip(id);
    strip->chairId = chair.id; strip->patchId = "patch";
    strip->layerName = "Original " + id; strip->library = "Original library";
    fiddle::LayerRow row;
    row.id = id.toStdString(); row.chairId = chair.id; row.patchId = "patch";
    row.patchName = strip->layerName.toStdString(); row.sourcePatchRevision = 1;
    row.pluginUid = 101; row.pluginStateEdited = true;
    REQUIRE(repository.upsertLayer(row)); // Deliberately no cached plugin bytes.
    fiddle::LayerLibrarySetup target;
    target.row = row; target.row.patchName = "Updated patch";
    target.row.libraryName = "Updated library"; target.row.sourcePatchRevision = 2;
    target.row.pluginStateEdited = false;
    target.instrument.description = description(true);
    float amount = 0.5f;
    target.instrument.state.append(&amount, sizeof(amount));
    const auto *bytes = static_cast<const uint8_t *>(target.instrument.state.getData());
    target.row.pluginState.assign(bytes, bytes + sizeof(amount));
    targets.push_back(target);
  }
  first->setExpressionMap(std::make_shared<fiddle::ExpressionMapData>());
  const auto originalMap = first->expressionMap;
  first->expressionMapPath = "/historical/imported.doricolib";
  first->setGainDb(-7); first->setMuted(true); second->setActive(false);
  addEffect(first->audioEngine(), "unchanged-fx", 2.0f);
  REQUIRE(f.commands.addGroupBus("Strings", {a}));
  const auto output = f.mixer.stripOutputBusId(first->id);
  f.undo.clear();
  int settled = 0;
  auto action = [&](std::vector<fiddle::LayerLibrarySetup> rows) {
    return std::make_unique<fiddle::LayerLibrarySetupAction>(repository, f.mixer,
        std::move(rows), "Update layers", [&](const juce::String &) { ++settled; });
  };
  REQUIRE(f.undo.perform(action(targets)));
  REQUIRE(settled == 2 && first == f.mixer.getStrip(a));
  REQUIRE(stateAmount(first->cachedPluginState()) == 0.5f);
  REQUIRE(stateAmount(second->cachedPluginState()) == 0.5f);
  REQUIRE(!first->expressionMap && first->expressionMapPath.isEmpty());
  REQUIRE(first->gainDb() == -7 && first->isMuted() && !second->isActive());
  REQUIRE(f.mixer.stripOutputBusId(first->id) == output && first->audioEngine().snapshot("unchanged-fx"));
  REQUIRE(repository.getLayer(a.toStdString())->sourcePatchRevision == 2);
  REQUIRE(f.undo.undo() && !f.undo.canUndo() && f.undo.isAtSavePoint());
  REQUIRE(stateAmount(first->cachedPluginState()) == 0.125f);
  REQUIRE(stateAmount(second->cachedPluginState()) == 0.25f);
  REQUIRE(first->expressionMap == originalMap && first->expressionMapPath == "/historical/imported.doricolib");
  REQUIRE(repository.getLayer(a.toStdString())->pluginStateEdited);
  REQUIRE(repository.getLayer(a.toStdString())->sourcePatchRevision == 1);
  // Redo never consults the source catalog. The action also captures departing
  // vendor edits afresh, rather than freezing the first Undo snapshot forever.
  float edited = 0.1875f;
  REQUIRE(first->applyPluginState(&edited, sizeof(edited)));
  REQUIRE(f.undo.redo());
  REQUIRE(stateAmount(first->cachedPluginState()) == 0.5f);
  edited = 0.625f;
  REQUIRE(second->applyPluginState(&edited, sizeof(edited)));
  REQUIRE(f.undo.undo());
  REQUIRE(stateAmount(first->cachedPluginState()) == 0.1875f);
  REQUIRE(f.undo.redo());
  REQUIRE(stateAmount(second->cachedPluginState()) == 0.625f);
  REQUIRE(stateAmount(f.mixer.getStrip(unrelated)->snapshotInstrument().state) == 0.375f);

  // Preflight rejects the whole command when one target disappeared.
  auto bad = targets;
  bad.back().row.id = "absent";
  const auto beforeRejected = first->snapshotInstrument().state;
  const int previousSettled = settled;
  REQUIRE(!f.undo.perform(action(bad)));
  REQUIRE(settled == previousSettled && first->snapshotInstrument().state == beforeRejected);
  REQUIRE(!f.undo.perform(action({})));

  // A failure on the second SQL update rolls back the first and never applies
  // either live preset, including when the failing operation is Undo.
  sqlite3 *raw = nullptr;
  REQUIRE(sqlite3_open(sandbox.directory.getChildFile("layer-refresh.sqlite")
                          .getFullPathName().toRawUTF8(), &raw) == SQLITE_OK);
  std::unique_ptr<sqlite3, decltype(&sqlite3_close)> connection(raw, sqlite3_close);
  const auto trigger = "CREATE TRIGGER reject_setup BEFORE UPDATE ON layers WHEN NEW.id = '" +
      b.toStdString() + "' BEGIN SELECT RAISE(ABORT, 'test failure'); END";
  REQUIRE(sqlite3_exec(raw, trigger.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
  const auto otherBeforeRejected = second->snapshotInstrument().state;
  REQUIRE(!f.undo.undo());
  REQUIRE(f.undo.canUndo() && !f.undo.canRedo() && !f.undo.isAtSavePoint());
  REQUIRE(!f.undo.perform(action(targets)));
  REQUIRE(settled == previousSettled);
  REQUIRE(first->snapshotInstrument().state == beforeRejected);
  REQUIRE(second->snapshotInstrument().state == otherBeforeRejected);
  REQUIRE(repository.getLayer(a.toStdString())->sourcePatchRevision == 2);
  REQUIRE(repository.getLayer(b.toStdString())->sourcePatchRevision == 2);
  REQUIRE(sqlite3_exec(raw, "DROP TRIGGER reject_setup", nullptr, nullptr, nullptr) == SQLITE_OK);
  REQUIRE(f.undo.undo() && f.undo.isAtSavePoint());
  REQUIRE(f.undo.redo());

  // Changing player type uses real asynchronous hosting, with pending state
  // preserved when Undo arrives before instantiation completes.
  f.undo.clear();
  factory->defer = true;
  auto replacement = targets.front();
  replacement.instrument.description.uniqueId = 303;
  replacement.row.pluginUid = 303;
  REQUIRE(f.undo.perform(action({replacement})));
  pumpUntil([&] { return !factory->pending.empty(); });
  REQUIRE(first->requestedPluginUid() == 303);
  REQUIRE(f.undo.undo());
  pumpUntil([&] { return factory->pending.size() == 2; });
  factory->completeAll();
  pumpUntil([&] { return first->hasPlugin(); });
  REQUIRE(first->pluginUid == 101 && stateAmount(first->snapshotInstrument().state) == 0.5f);
  factory->defer = false;
  REQUIRE(f.undo.redo());
  pumpUntil([&] { return first->pluginStatus() != fiddle::HostedPluginStatus::loading; });
  REQUIRE(first->pluginUid == 303 && stateAmount(first->snapshotInstrument().state) == 0.5f);
  REQUIRE(f.undo.undo());
  pumpUntil([&] { return first->hasPlugin(); });
  // Failed plugin creation is an undoable missing placeholder, not state loss.
  factory->missingInstruments = true;
  REQUIRE(f.undo.redo());
  pumpUntil([&] { return first->pluginStatus() != fiddle::HostedPluginStatus::loading; });
  REQUIRE(!first->hasPlugin() && first->requestedPluginUid() == 303);
  REQUIRE(stateAmount(first->snapshotInstrument().state) == 0.5f);
  factory->missingInstruments = false;
  REQUIRE(f.undo.undo());
  pumpUntil([&] { return first->hasPlugin(); });
  REQUIRE(first->pluginUid == 101);

  // An update that intentionally clears the instrument remains reversible.
  f.undo.clear();
  auto empty = targets.front();
  empty.instrument = {};
  empty.row.pluginUid = 0;
  empty.row.pluginState.clear();
  REQUIRE(f.undo.perform(action({empty})));
  REQUIRE(!first->hasPlugin() && first->requestedPluginUid() == 0);
  REQUIRE(first->cachedPluginState().isEmpty());
  REQUIRE(f.undo.undo());
  pumpUntil([&] { return first->hasPlugin(); });
  REQUIRE(first->pluginUid == 101 && stateAmount(first->snapshotInstrument().state) == 0.5f);

  // Bypass remains a live layer control even while its new player is loading.
  f.undo.clear();
  factory->defer = true;
  REQUIRE(f.undo.perform(action({replacement})));
  pumpUntil([&] { return !factory->pending.empty(); });
  first->setPluginBypassed(true);
  factory->completeAll();
  pumpUntil([&] { return first->hasPlugin(); });
  REQUIRE(first->isPluginBypassed());
  factory->defer = false;
  REQUIRE(f.undo.undo());
  pumpUntil([&] { return first->hasPlugin(); });
  REQUIRE(!first->isPluginBypassed());
  REQUIRE(f.undo.redo());
  pumpUntil([&] { return first->hasPlugin(); });
  REQUIRE(first->isPluginBypassed());
}

void testInstrumentReplacementStateUndo() {
  MixerFixture f;
  auto format = std::make_unique<TestPluginFormat>();
  auto *factory = format.get();
  f.mixer.getFormatManager().addFormat(std::move(format));
  f.scanner.getKnownPluginListMutable().addType(description(true));
  const auto id = f.instrument(0.1f, 1);
  auto *strip = f.mixer.getStrip(id);
  strip->setPluginBypassed(true);
  auto settle = [&] { pumpUntil([&] { return strip->pluginStatus() != fiddle::HostedPluginStatus::loading; }); };
  REQUIRE(f.undo.perform(std::make_unique<fiddle::SetPluginAction>(f.mixer, f.scanner, id, 101, 0)));
  REQUIRE(!strip->hasPlugin());
  REQUIRE(f.undo.undo()); settle();
  REQUIRE(stateAmount(strip->cachedPluginState()) == 0.1f && strip->isPluginBypassed());
  float edited = 0.25f;
  REQUIRE(strip->applyPluginState(&edited, sizeof(edited)));
  REQUIRE(f.undo.redo() && !strip->hasPlugin());
  REQUIRE(f.undo.undo()); settle();
  REQUIRE(stateAmount(strip->cachedPluginState()) == edited);

  // Replacing with another UID preserves both independently edited sides.
  auto other = description(true); other.uniqueId = 201; other.name = "Other instrument";
  f.scanner.getKnownPluginListMutable().addType(other);
  REQUIRE(f.undo.perform(std::make_unique<fiddle::SetPluginAction>(f.mixer, f.scanner, id, 101, 201)));
  settle();
  float otherAmount = 0.375f;
  REQUIRE(strip->applyPluginState(&otherAmount, sizeof(otherAmount)));
  REQUIRE(f.undo.undo()); settle();
  REQUIRE(stateAmount(strip->cachedPluginState()) == edited);
  edited = 0.5f; REQUIRE(strip->applyPluginState(&edited, sizeof(edited)));
  REQUIRE(f.undo.redo()); settle();
  REQUIRE(stateAmount(strip->cachedPluginState()) == otherAmount);
  REQUIRE(f.undo.undo()); settle();
  REQUIRE(stateAmount(strip->cachedPluginState()) == edited);
  REQUIRE(strip->pluginUid == 101);
  REQUIRE(!f.undo.perform(std::make_unique<fiddle::SetPluginAction>(f.mixer, f.scanner, id, 101, 101)));
  REQUIRE(!f.undo.perform(std::make_unique<fiddle::SetPluginAction>(f.mixer, f.scanner, id, 101, 999)));
  REQUIRE(stateAmount(strip->cachedPluginState()) == edited);

  // Capture a pending restoration, cancel it, and complete stale callbacks.
  REQUIRE(f.undo.perform(std::make_unique<fiddle::SetPluginAction>(f.mixer, f.scanner, id, 101, 0)));
  factory->defer = true;
  REQUIRE(f.undo.undo());
  pumpUntil([&] { return !factory->pending.empty(); });
  REQUIRE(stateAmount(strip->cachedPluginState()) == edited);
  REQUIRE(f.undo.redo() && !strip->hasPlugin());
  factory->completeAll();
  REQUIRE(strip->pluginUid == 0 && !strip->hasPlugin());
  factory->defer = false;
  factory->missingInstruments = true;
  REQUIRE(f.undo.undo()); settle();
  REQUIRE(strip->pluginStatus() == fiddle::HostedPluginStatus::missing);
  REQUIRE(strip->pluginError() == "Intentionally unavailable test plug-in");
  const auto missingJson = strip->toJson();
  REQUIRE(missingJson.getProperty("pluginError", {}).toString() ==
          "Intentionally unavailable test plug-in");
  REQUIRE(stateAmount(strip->cachedPluginState()) == edited);

  // Retrying the selected UID restores the cached state instead of loading the
  // player's default preset.
  factory->missingInstruments = false;
  REQUIRE(f.undo.perform(std::make_unique<fiddle::SetPluginAction>(
      f.mixer, f.scanner, id, 101, 101)));
  settle();
  REQUIRE(strip->hasPlugin());
  REQUIRE(stateAmount(strip->cachedPluginState()) == edited);
}

void testFxStateUndo() {
  // Same production add/remove contract on layers, group buses and Master.
  for (int kind = 0; kind < 3; ++kind) {
    MixerFixture f;
    auto format = std::make_unique<TestPluginFormat>();
    auto *factory = format.get();
    f.mixer.getFormatManager().addFormat(std::move(format));
    const auto id = f.instrument(0.1f, 1);
    REQUIRE(f.commands.addGroupBus("Bus", {}));
    const auto bus = f.mixer.getAllGroupBuses().front()->id;
    f.undo.clear();
    auto *engine = kind == 0 ? &f.mixer.getStrip(id)->audioEngine() : &f.mixer.getGroupBus(bus)->audioEngine();
    auto snapshots = [&] {
      return kind == 2 ? f.mixer.masterAudio().snapshotAll().inserts : engine->snapshotAll().preFaderInserts;
    };
    std::unique_ptr<fiddle::UndoableAction> add;
    if (kind == 0) add = std::make_unique<fiddle::AddStripInsertAction>(f.mixer, id, description(false), fiddle::StripInsertPosition::preFader);
    if (kind == 1) add = std::make_unique<fiddle::AddGroupBusInsertAction>(f.mixer, bus, description(false), fiddle::StripInsertPosition::preFader);
    if (kind == 2) add = std::make_unique<fiddle::AddMasterInsertAction>(f.mixer, description(false));
    REQUIRE(f.undo.perform(std::move(add)));
    auto settle = [&] { pumpUntil([&] {
      return (kind == 2 ? f.mixer.masterAudio().toJson()["inserts"][0]["status"].toString() :
                         engine->toJson()["preFaderInserts"][0]["status"].toString()) == "loaded";
    }); };
    settle();
    const auto slot = snapshots()[0].slotId;
    float edited = 0.25f;
    SignalProcessor::lastCreated.load()->setStateInformation(&edited, sizeof(edited));
    REQUIRE(f.undo.undo() && snapshots().empty());
    REQUIRE(f.undo.redo());
    // Cached input bytes are present even BEFORE the async reload completes.
    REQUIRE(stateAmount(snapshots()[0].pluginState) == edited);
    settle();
    REQUIRE(stateAmount(snapshots()[0].pluginState) == edited);
    edited = 0.375f;
    SignalProcessor::lastCreated.load()->setStateInformation(&edited, sizeof(edited));
    REQUIRE(f.undo.undo() && snapshots().empty());
    REQUIRE(f.undo.redo()); settle();
    REQUIRE(stateAmount(snapshots()[0].pluginState) == edited);

    std::unique_ptr<fiddle::UndoableAction> remove;
    if (kind == 0) remove = std::make_unique<fiddle::RemoveStripInsertAction>(f.mixer, id, slot);
    if (kind == 1) remove = std::make_unique<fiddle::RemoveGroupBusInsertAction>(f.mixer, bus, slot);
    if (kind == 2) remove = std::make_unique<fiddle::RemoveMasterInsertAction>(f.mixer, slot);
    REQUIRE(f.undo.perform(std::move(remove)));
    REQUIRE(f.undo.undo());
    // Wait on the test factory's actual completion by draining message work.
    settle();
    edited = 0.5f;
    SignalProcessor::lastCreated.load()->setStateInformation(&edited, sizeof(edited));
    REQUIRE(f.undo.redo() && snapshots().empty());
    factory->defer = true;
    REQUIRE(f.undo.undo());
    pumpUntil([&] { return !factory->pending.empty(); });
    REQUIRE(stateAmount(snapshots()[0].pluginState) == edited);
    REQUIRE(f.undo.redo()); // Remove again while restoration is still loading.
    factory->completeAll();
    REQUIRE(snapshots().empty());
    factory->defer = false;
    REQUIRE(f.undo.undo());
    REQUIRE(stateAmount(snapshots()[0].pluginState) == edited);
    settle();
    REQUIRE(f.undo.redo());
    factory->missingEffects = true;
    REQUIRE(f.undo.undo());
    pumpUntil([&] {
      return (kind == 2 ? f.mixer.masterAudio().toJson()["inserts"][0]["status"].toString() :
                         engine->toJson()["preFaderInserts"][0]["status"].toString()) == "missing";
    });
    REQUIRE(stateAmount(snapshots()[0].pluginState) == edited);
    REQUIRE(f.undo.redo());
    factory->missingEffects = false;
    factory->defer = true;
    REQUIRE(f.undo.undo());
    pumpUntil([&] { return !factory->pending.empty(); });
    REQUIRE(kind == 2 ? f.mixer.masterAudio().setBypassed(slot, true) : engine->setBypassed(slot, true));
    factory->completeAll(); settle();
    REQUIRE(snapshots()[0].bypassed && stateAmount(snapshots()[0].pluginState) == edited);
  }
}

void testFallbackSnapshotKeepsPluginMidiChannel() {
  // A layer with no live strip is saved from its routing row; its plug-in
  // channel must survive that too (docs/plugin-midi-channel.md).
  Sandbox sandbox;
  fiddle::FiddleDatabase db;
  REQUIRE(db.open(sandbox.directory.getChildFile("fallback-channel.sqlite")));
  auto &repository = *db.getLibraryRoutingRepository();
  fiddle::ChairRow chair;
  chair.id = "chair"; chair.name = "Violin"; chair.instrumentEntityId = "test.violin";
  chair.family = "strings"; chair.role = fiddle::DoricoRole::solo; chair.flatIndex = 14;
  REQUIRE(repository.upsertChair(chair));
  fiddle::LayerRow layer;
  layer.id = "layer"; layer.chairId = chair.id; layer.patchId = "patch";
  layer.pluginMidiChannel = 1;
  REQUIRE(repository.upsertLayer(layer));
  fiddle::versioning::VersionStore versions(*db.getVersionStorage());
  const auto root = versions.initializeEmpty();
  fiddle::StateManager state;
  state.setVersionStore(&versions);
  state.setRoutingRepository(&repository);
  MixerFixture f; // no strip for the layer
  const auto saved = state.commitCurrentState(f.mixer, versions.getVersion(root)->branchId);
  const auto snapshot = versions.getState(versions.getVersion(saved)->stateHash);
  REQUIRE(snapshot && snapshot->stripHashes.size() == 1);
  REQUIRE(versions.getStripBlob(snapshot->stripHashes.front())->pluginMidiChannel == 1);
}

void testChairCommandsUndo() {
  Sandbox sandbox;
  fiddle::FiddleDatabase db;
  REQUIRE(db.open(sandbox.directory.getChildFile("chair-undo.sqlite")));
  auto &repository = *db.getLibraryRoutingRepository();
  MixerFixture f;
  int successes = 0, failures = 0;
  auto changed = [&](bool success) {
    if (success) ++successes; else ++failures;
  };
  auto add = [&](const std::string &id, fiddle::DoricoRole role) {
    fiddle::ChairRow row;
    row.id = id; row.name = id; row.instrumentEntityId = "test.violin";
    row.family = "strings"; row.role = role;
    REQUIRE(f.undo.perform(std::make_unique<fiddle::AddChairAction>(repository, f.mixer, row, changed)));
    return *repository.getChair(id);
  };
  const auto solo = add("solo", fiddle::DoricoRole::solo);
  const auto section = add("section", fiddle::DoricoRole::section);
  const auto second = add("section-2", fiddle::DoricoRole::section);
  REQUIRE(f.undo.undo() && !repository.getChair(second.id));
  REQUIRE(f.undo.redo());
  REQUIRE(repository.getChair(second.id)->flatIndex == second.flatIndex);
  REQUIRE(repository.getChair(second.id)->ordinal == second.ordinal);
  REQUIRE(repository.getChair(second.id)->displayOrder == second.displayOrder);
  // A restored chair must have consumed its tombstone, not collide with the
  // next new chair which asks for the same instrument and player type.
  const auto third = add("section-3", fiddle::DoricoRole::section);
  REQUIRE(third.flatIndex != second.flatIndex && third.ordinal > second.ordinal);

  // Empty chairs still belong to saved project topology. A rename creates a
  // distinct version; Undo returns to the exact original saved identity.
  fiddle::versioning::VersionStore versions(*db.getVersionStorage());
  const auto root = versions.initializeEmpty();
  const auto branch = versions.getVersion(root)->branchId;
  fiddle::StateManager state;
  state.setVersionStore(&versions);
  state.setRoutingRepository(&repository);
  const auto saved = state.commitCurrentState(f.mixer, branch);
  REQUIRE(f.undo.perform(std::make_unique<fiddle::EditChairsAction>(repository, f.mixer,
      std::vector<fiddle::EditChairsAction::Edit>{{section.id, "Temporary name", std::nullopt}}, changed)));
  REQUIRE(state.commitCurrentState(f.mixer, branch) != saved);
  REQUIRE(f.undo.undo());
  REQUIRE(state.saveCurrentState(f.mixer, branch, saved).kind ==
          fiddle::versioning::ProjectSaveResult::Kind::Unchanged);

  const auto id = f.instrument(0.1f, section.flatIndex % 16);
  auto *original = f.mixer.getStrip(id);
  original->chairId = section.id;
  original->isSolo = false;
  original->setGainDb(-7);
  original->setMuted(true);
  addEffect(original->audioEngine(), "unchanged-fx", 2.0f);
  f.undo.clear();
  using Edit = fiddle::EditChairsAction::Edit;
  REQUIRE(f.undo.perform(std::make_unique<fiddle::EditChairsAction>(repository, f.mixer,
      std::vector<Edit>{{section.id, "Renamed", fiddle::DoricoRole::solo},
                        {second.id, std::nullopt, fiddle::DoricoRole::solo}}, changed)));
  REQUIRE(repository.getChair(section.id)->ordinal == 2);
  REQUIRE(repository.getChair(second.id)->ordinal == 3);
  REQUIRE(repository.getChair(section.id)->flatIndex == section.flatIndex);
  REQUIRE(original->isSolo && original->gainDb() == -7 && original->isMuted());
  REQUIRE(f.mixer.getStrip(id) == original && original->audioEngine().snapshot("unchanged-fx"));
  REQUIRE(f.undo.undo() && !f.undo.canUndo()); // Both roles/name in one step.
  REQUIRE(repository.getChair(section.id)->name == section.name);
  REQUIRE(repository.getChair(section.id)->ordinal == section.ordinal);
  REQUIRE(repository.getChair(second.id)->ordinal == second.ordinal);
  REQUIRE(!original->isSolo && original->gainDb() == -7);
  REQUIRE(f.undo.redo() && repository.getChair(section.id)->name == "Renamed");
  const auto count = successes;
  REQUIRE(!f.undo.perform(std::make_unique<fiddle::EditChairsAction>(repository, f.mixer,
      std::vector<Edit>{{section.id, "Renamed", fiddle::DoricoRole::solo}}, changed)));
  REQUIRE(successes == count); // No-op does not dirty/persist or enter history.
  REQUIRE(!f.undo.perform(std::make_unique<fiddle::EditChairsAction>(repository, f.mixer,
      std::vector<Edit>{{section.id, "Should not apply", std::nullopt},
                        {"absent", std::nullopt, fiddle::DoricoRole::solo}}, changed)));
  REQUIRE(failures == 1 && repository.getChair(section.id)->name == "Renamed");
  REQUIRE(repository.getChair(solo.id)->flatIndex == solo.flatIndex);
}

// A percussion kit is a group of ordinary chairs sharing a kit ID
// (docs/percussion-kits.md): adding, renaming and deleting it are single
// undoable steps, and the kit survives a project save and restore.
void testKitCommandsUndo() {
  Sandbox sandbox;
  fiddle::FiddleDatabase db;
  REQUIRE(db.open(sandbox.directory.getChildFile("kit-undo.sqlite")));
  auto &repository = *db.getLibraryRoutingRepository();
  MixerFixture f;
  int successes = 0, failures = 0;
  auto changed = [&](bool success) { if (success) ++successes; else ++failures; };
  const auto chair = [](const std::string &id, const std::string &entity) {
    fiddle::ChairRow row;
    row.id = id; row.name = id; row.instrumentEntityId = entity; row.family = "wood";
    row.role = fiddle::DoricoRole::solo; row.kitId = "kit-a"; row.kitName = "Wood Blocks";
    return row;
  };
  // A standalone high block first, so the kit's high block is the second.
  fiddle::ChairRow standalone = chair("standalone", "test.block.high");
  standalone.kitId.clear(); standalone.kitName.clear();
  REQUIRE(f.undo.perform(std::make_unique<fiddle::AddChairAction>(repository, f.mixer, standalone, changed)));

  REQUIRE(f.undo.perform(std::make_unique<fiddle::AddKitAction>(repository, f.mixer,
      std::vector<fiddle::ChairRow>{chair("high", "test.block.high"), chair("low", "test.block.low")}, changed)));
  const auto kitChairs = [&] {
    std::vector<fiddle::ChairRow> result;
    for (const auto &row : repository.listChairs()) if (row.kitId == "kit-a") result.push_back(row);
    return result;
  };
  REQUIRE(kitChairs().size() == 2);
  REQUIRE(kitChairs()[0].id == "high" && kitChairs()[1].id == "low"); // kit order
  REQUIRE(kitChairs()[0].displayOrder + 1 == kitChairs()[1].displayOrder);
  REQUIRE(repository.getChair("high")->ordinal == 2); // counts with the standalone block
  REQUIRE(repository.getChair("high")->kitName == "Wood Blocks");
  REQUIRE(repository.getChair("standalone")->kitId.empty());

  REQUIRE(f.undo.undo() && kitChairs().empty() && repository.getChair("standalone"));
  REQUIRE(f.undo.redo() && kitChairs().size() == 2);

  using Edit = fiddle::EditChairsAction::Edit;
  REQUIRE(f.undo.perform(std::make_unique<fiddle::EditChairsAction>(repository, f.mixer,
      std::vector<Edit>{{"high", std::nullopt, std::nullopt, std::string("Blocks")},
                        {"low", std::nullopt, std::nullopt, std::string("Blocks")}}, changed)));
  REQUIRE(repository.getChair("high")->kitName == "Blocks" && repository.getChair("low")->kitName == "Blocks");
  REQUIRE(f.undo.undo() && repository.getChair("low")->kitName == "Wood Blocks");
  // A kit name can't be given to a chair outside a kit.
  REQUIRE(!f.undo.perform(std::make_unique<fiddle::EditChairsAction>(repository, f.mixer,
      std::vector<Edit>{{"standalone", std::nullopt, std::nullopt, std::string("Blocks")}}, changed)));
  REQUIRE(repository.getChair("standalone")->kitName.empty());

  // Saving and restoring keeps the kit.
  fiddle::versioning::VersionStore versions(*db.getVersionStorage());
  const auto root = versions.initializeEmpty();
  const auto branch = versions.getVersion(root)->branchId;
  fiddle::StateManager state;
  state.setVersionStore(&versions);
  state.setRoutingRepository(&repository);
  const auto saved = state.commitCurrentState(f.mixer, branch);
  const auto version = versions.getVersion(saved);
  REQUIRE(version);
  const auto snapshot = versions.getState(version->stateHash);
  REQUIRE(snapshot && snapshot->routingState.schemaVersion == 3);
  int kitSnapshots = 0;
  for (const auto &row : snapshot->routingState.chairs)
    if (row.kitId == "kit-a" && row.kitName == "Wood Blocks") ++kitSnapshots;
  REQUIRE(kitSnapshots == 2);

  const auto flats = std::make_pair(repository.getChair("high")->flatIndex, repository.getChair("low")->flatIndex);
  REQUIRE(f.undo.perform(std::make_unique<fiddle::RemoveKitAction>(repository, f.mixer, "kit-a", changed)));
  REQUIRE(kitChairs().empty() && repository.getChair("standalone"));
  REQUIRE(f.undo.undo() && kitChairs().size() == 2);
  REQUIRE(repository.getChair("high")->flatIndex == flats.first && repository.getChair("low")->flatIndex == flats.second);
  REQUIRE(repository.getChair("low")->kitName == "Wood Blocks");
  REQUIRE(f.undo.redo() && kitChairs().empty());
  REQUIRE(f.undo.undo());

  // A kit that can't be added completely isn't added at all.
  const auto before = repository.listChairs().size();
  fiddle::ChairRow broken = chair("broken", "");
  REQUIRE(!f.undo.perform(std::make_unique<fiddle::AddKitAction>(repository, f.mixer,
      std::vector<fiddle::ChairRow>{chair("ok", "test.block.medium"), broken}, changed)));
  REQUIRE(repository.listChairs().size() == before && !repository.getChair("ok"));
  REQUIRE(!f.undo.perform(std::make_unique<fiddle::RemoveKitAction>(repository, f.mixer, "absent", changed)));
}

// Kit layers (docs/percussion-kits.md): the same patch added to, or removed
// from, every chair of a kit is one undoable step that reports once, and a
// member that fails leaves nothing behind.
void testKitLayerGroupUndo() {
  Sandbox sandbox;
  fiddle::FiddleDatabase db;
  REQUIRE(db.open(sandbox.directory.getChildFile("kit-layers.sqlite")));
  REQUIRE(db.saveLibraryMetadata({"library", "Test percussion", "Test", ""}));
  auto &repository = *db.getLibraryRoutingRepository();
  for (const auto &[id, flat] : {std::make_pair(std::string("high"), 20), std::make_pair(std::string("low"), 21)}) {
    fiddle::ChairRow chair;
    chair.id = id; chair.name = id; chair.instrumentEntityId = "test.block." + id;
    chair.flatIndex = flat; chair.kitId = "kit"; chair.kitName = "Blocks";
    REQUIRE(repository.upsertChair(chair));
  }
  fiddle::LibraryPatchRow patch;
  patch.id = "blocks-patch"; patch.libraryId = "library"; patch.name = "Woodblocks";
  REQUIRE(repository.upsertPatch(patch));
  MixerFixture f;
  bool failLow = false;
  auto instantiate = [&](const fiddle::LayerRow &layer) {
    if (failLow && layer.chairId == "low") return false;
    auto strip = std::make_shared<fiddle::MixerStrip>();
    strip->id = layer.id; strip->chairId = layer.chairId; strip->patchId = layer.patchId;
    f.mixer.insertStripAt(strip, f.mixer.size());
    return true;
  };
  int notifications = 0, failures = 0;
  auto changed = [&](bool success) { success ? ++notifications : ++failures; };
  const auto addToKit = [&] {
    std::vector<std::unique_ptr<fiddle::UndoableAction>> members;
    for (const auto *id : {"high", "low"})
      members.push_back(std::make_unique<fiddle::AddChairLayerAction>(repository, f.mixer, id, patch.id, 0,
                                                                      instantiate, [](bool) {}));
    return std::make_unique<fiddle::GroupedLayerAction>("Add layer to kit", std::move(members), changed);
  };
  REQUIRE(f.undo.perform(addToKit()));
  REQUIRE(notifications == 1);
  REQUIRE(repository.listLayers("high").size() == 1 && repository.listLayers("low").size() == 1);
  const auto highLayer = repository.listLayers("high").front();
  const auto lowLayer = repository.listLayers("low").front();
  auto *highStrip = f.mixer.getStrip(juce::String(highLayer.id));
  REQUIRE(highStrip && f.mixer.getStrip(juce::String(lowLayer.id)));
  REQUIRE(f.undo.undo() && notifications == 2);
  REQUIRE(repository.listLayers().empty() && !f.mixer.getStrip(juce::String(highLayer.id)));
  REQUIRE(f.undo.redo() && notifications == 3);
  REQUIRE(f.mixer.getStrip(juce::String(highLayer.id)) == highStrip); // the same live strip, not a copy

  // Removing the linked layers is one step too.
  std::vector<std::unique_ptr<fiddle::UndoableAction>> removals;
  for (const auto &layer : {highLayer, lowLayer})
    removals.push_back(std::make_unique<fiddle::RemoveChairLayerAction>(repository, f.mixer, layer, [](bool) {}));
  REQUIRE(f.undo.perform(std::make_unique<fiddle::GroupedLayerAction>("Remove layer from kit", std::move(removals), changed)));
  REQUIRE(repository.listLayers().empty() && notifications == 4);
  REQUIRE(f.undo.undo() && repository.listLayers().size() == 2 && f.mixer.getStrip(juce::String(highLayer.id)) == highStrip);

  // A failing member undoes the ones before it.
  REQUIRE(f.undo.undo() && repository.listLayers().empty());
  f.undo.clear();
  failLow = true;
  REQUIRE(!f.undo.perform(addToKit()));
  REQUIRE(failures == 1 && repository.listLayers().empty());
  for (auto *strip : f.mixer.getAllStrips()) REQUIRE(strip->chairId != "high" && strip->chairId != "low");
}

void testChairDeletionRetainsLayers() {
  Sandbox sandbox;
  fiddle::FiddleDatabase db;
  REQUIRE(db.open(sandbox.directory.getChildFile("chair-delete.sqlite")));
  auto &repository = *db.getLibraryRoutingRepository();
  MixerFixture f;
  fiddle::ChairRow chair;
  chair.id = "violin"; chair.name = "Violin"; chair.instrumentEntityId = "test.violin";
  REQUIRE(repository.insertChairWithStableAssignment(chair));
  std::vector<juce::String> ids;
  std::vector<fiddle::MixerStrip *> originals;
  for (int i = 0; i < 3; ++i) {
    const auto id = f.instrument(0.1f, 1);
    ids.push_back(id);
    originals.push_back(f.mixer.getStrip(id));
    if (i == 1) continue; // An unrelated strip interleaved in mixer order.
    auto *strip = originals.back();
    strip->chairId = chair.id;
    strip->setGainDb(-6);
    fiddle::LayerRow layer;
    layer.id = id.toStdString(); layer.chairId = chair.id;
    layer.position = i; layer.patchId = "missing-catalog"; layer.patchName = "Historical violin";
    REQUIRE(repository.upsertLayer(layer));
    addEffect(strip->audioEngine(), "fx", 2.0f);
  }
  REQUIRE(f.commands.addGroupBus("Strings", {ids[0], ids[2]}));
  const auto busId = f.mixer.stripOutputBusId(originals[0]->id);
  auto settings = f.mixer.projectSettings();
  settings.lockedChairIds.insert(chair.id); settings.playbackDelayMs = 850;
  settings.chairLevels[chair.id] = f.mixer.captureChairLevel(chair.id);
  f.mixer.setProjectSettings(settings);
  f.undo.clear();
  auto changed = [&](bool success) { REQUIRE(success); };
  f.noteOn(1);
  const auto preparations = SignalProcessor::preparations.size();
  REQUIRE(f.undo.perform(std::make_unique<fiddle::RemoveChairAction>(repository, f.mixer, chair.id, changed)));
  for (int cycle = 0; cycle < 3; ++cycle) {
    REQUIRE(!repository.getChair(chair.id) && repository.listLayers(chair.id).empty());
    REQUIRE(f.mixer.size() == 1 && f.mixer.getStrip(ids[1]) == originals[1]);
    REQUIRE(!f.mixer.projectSettings().lockedChairIds.count(chair.id));
    REQUIRE(!f.mixer.projectSettings().chairLevels.count(chair.id));
    f.expectLevel(0.1f);
    REQUIRE(f.undo.undo() && f.undo.isAtSavePoint());
    REQUIRE(repository.getChair(chair.id)->flatIndex == chair.flatIndex);
    REQUIRE(repository.listLayers(chair.id).size() == 2);
    REQUIRE(f.mixer.projectSettings() == settings);
    for (int i : {0, 2}) {
      REQUIRE(f.mixer.getStrip(ids[i]) == originals[i]);
      REQUIRE(f.mixer.stripIndex(ids[i]) == i);
      REQUIRE(f.mixer.stripOutputBusId(originals[i]->id) == busId && originals[i]->gainDb() == -6);
      REQUIRE(originals[i]->audioEngine().snapshot("fx"));
    }
    REQUIRE(SignalProcessor::preparations.size() == preparations);
    f.expectLevel(0.1f); // Undo does not resurrect held or future notes.
    f.noteOn(1);
    f.expectLevel(0.1f + 0.4f * juce::Decibels::decibelsToGain(-6.0f));
    if (cycle != 2) REQUIRE(f.undo.redo());
  }
  // The next matching chair uses a new MIDI assignment, not the restored one.
  auto next = chair; next.id = "new-violin";
  REQUIRE(repository.insertChairWithStableAssignment(next));
  REQUIRE(next.flatIndex != chair.flatIndex);
}

void testChairLayerRemovalUndo() {
  Sandbox sandbox;
  const auto file = sandbox.directory.getChildFile("layer-undo.sqlite");
  juce::String removedId;
  {
    fiddle::FiddleDatabase db;
    REQUIRE(db.open(file));
    auto &repository = *db.getLibraryRoutingRepository();
    MixerFixture f;
    fiddle::ChairRow chair;
    chair.id = "violin-1";
    chair.name = "Violin 1";
    chair.instrumentEntityId = "test.violin";
    chair.family = "strings";
    chair.role = fiddle::DoricoRole::section;
    chair.flatIndex = 1;
    REQUIRE(repository.upsertChair(chair));
    std::vector<juce::String> ids;
    for (int i = 0; i < 3; ++i) {
      const auto id = f.instrument(0.2f, 1);
      ids.push_back(id);
      fiddle::LayerRow layer;
      layer.id = id.toStdString();
      layer.chairId = chair.id;
      layer.patchId = "historical-patch-" + std::to_string(i);
      layer.patchName = "Violin layer " + std::to_string(i);
      layer.libraryName = "Test strings";
      layer.position = i;
      layer.sourcePatchRevision = 7;
      layer.pluginStateEdited = true;
      REQUIRE(repository.upsertLayer(layer));
      auto *strip = f.mixer.getStrip(id);
      strip->chairId = chair.id;
      strip->patchId = layer.patchId;
      strip->layerName = layer.patchName;
      strip->library = layer.libraryName;
    }
    removedId = ids[1];
    auto *original = f.mixer.getStrip(removedId);
    const float gain = juce::Decibels::gainToDecibels(0.5f);
    original->setGainDb(gain); // Live edit newer than the database row.
    addEffect(original->audioEngine(), "retained-fx", 2.0f);
    REQUIRE(f.commands.addGroupBus("Strings", {removedId}));
    const auto busId = f.mixer.stripOutputBusId(original->id);
    f.undo.clear();
    f.undo.markSavePoint();
    int notifications = 0;
    auto changed = [&](bool success) {
      REQUIRE(success);
      ++notifications;
      // Same persistence contract as the UI callback: the restored instance
      // is authoritative, not the stale catalog/database defaults.
      db.clearStrips();
      int index = 0;
      for (auto *strip : f.mixer.getAllStrips()) {
        db.saveStrip(*strip, index++);
        db.saveStripAudio(strip->id, strip->audioEngine().snapshotAll());
        auto row = repository.getLayer(strip->id.toStdString());
        REQUIRE(row);
        row->gainDb = strip->gainDb();
        REQUIRE(repository.upsertLayer(*row));
      }
    };
    const auto preparationCount = SignalProcessor::preparations.size();
    f.noteOn(1);
    f.expectLevel(0.6f);
    f.undo.perform(std::make_unique<fiddle::RemoveChairLayerAction>(
        repository, f.mixer, *repository.getLayer(removedId.toStdString()), changed));
    for (int cycle = 0; cycle < 3; ++cycle) {
      REQUIRE(!repository.getLayer(removedId.toStdString()));
      REQUIRE(!f.mixer.getStrip(removedId));
      REQUIRE(repository.listLayers(chair.id).size() == 2);
      REQUIRE(db.loadAllStrips().size() == 2);
      REQUIRE(!f.undo.isAtSavePoint());
      f.expectLevel(0.4f);
      REQUIRE(f.undo.undo());
      REQUIRE(f.undo.isAtSavePoint());
      REQUIRE(f.mixer.getStrip(removedId) == original);
      REQUIRE(f.mixer.stripIndex(removedId) == 1);
      REQUIRE(original->hasPlugin());
      REQUIRE(original->gainDb() == gain);
      REQUIRE(f.mixer.stripOutputBusId(original->id) == busId);
      REQUIRE(original->audioEngine().snapshotAll().preFaderInserts.size() == 1);
      const auto rows = repository.listLayers(chair.id);
      REQUIRE(rows.size() == 3 && rows[1].id == removedId.toStdString());
      REQUIRE(rows[1].sourcePatchRevision == 7 && rows[1].pluginStateEdited);
      REQUIRE(rows[1].gainDb == gain);
      REQUIRE(SignalProcessor::preparations.size() == preparationCount);
      f.expectLevel(0.4f); // No resurrected held note on the restored player.
      f.noteOn(1);
      f.expectLevel(0.6f); // It plays again, including its retained FX/gain.
      if (cycle < 2)
        REQUIRE(f.undo.redo());
    }
    REQUIRE(notifications == 6);
    REQUIRE(db.loadAllStrips().size() == 3);
  }
  fiddle::FiddleDatabase reopened;
  REQUIRE(reopened.open(file));
  const auto layer = reopened.getLibraryRoutingRepository()->getLayer(removedId.toStdString());
  REQUIRE(layer && layer->position == 1 && layer->sourcePatchRevision == 7);
  REQUIRE(reopened.loadAllStrips().size() == 3);
}

void testChairLayerAdditionUndo() {
  // Exercise ordinary loading, Undo before async creation finishes, and an
  // unavailable player. None may cause Redo to make a fresh catalog copy.
  for (int mode = 0; mode < 4; ++mode) {
    Sandbox sandbox;
    fiddle::FiddleDatabase db;
    REQUIRE(db.open(sandbox.directory.getChildFile("layer-add.sqlite")));
    REQUIRE(db.saveLibraryMetadata({"library", "Test strings", "Test", ""}));
    auto &repository = *db.getLibraryRoutingRepository();
    fiddle::ChairRow chair;
    chair.id = "violin-1";
    chair.name = "Violin 1";
    chair.instrumentEntityId = "test.violin";
    chair.flatIndex = 1;
    REQUIRE(repository.upsertChair(chair));
    fiddle::LibraryPatchRow patch;
    patch.id = "violin-patch";
    patch.libraryId = "library";
    patch.name = "Original violin";
    patch.pluginUid = description(true).uniqueId;
    const float amount = 0.2f;
    patch.pluginState.resize(sizeof(amount));
    std::memcpy(patch.pluginState.data(), &amount, sizeof(amount));
    REQUIRE(repository.upsertPatch(patch));
    MixerFixture f;
    auto ownedFormat = std::make_unique<TestPluginFormat>();
    auto *format = ownedFormat.get();
    format->defer = mode == 1 || mode == 3;
    format->missingInstruments = mode == 2;
    f.mixer.getFormatManager().addFormat(std::move(ownedFormat));
    const auto existingId = f.instrument(0.1f, 2);
    f.mixer.getStrip(existingId)->setGainDb(-7.0f);
    REQUIRE(f.commands.addGroupBus("Strings", {}));
    const auto busId = f.mixer.getAllGroupBuses().front()->id;
    f.undo.clear();
    f.undo.markSavePoint();
    int creations = 0, notifications = 0;
    bool completed = false;
    juce::String id;
    fiddle::MixerStrip *original = nullptr;
    auto instantiate = [&](const fiddle::LayerRow &layer) {
      ++creations;
      id = layer.id;
      auto strip = std::make_shared<fiddle::MixerStrip>();
      original = strip.get();
      strip->id = id;
      strip->chairId = layer.chairId;
      strip->patchId = layer.patchId;
      strip->layerName = layer.patchName;
      strip->library = layer.libraryName;
      strip->setInputAssignment(0, 1);
      f.mixer.insertStripAt(strip, f.mixer.size());
      juce::MemoryBlock initialState(layer.pluginState.data(), layer.pluginState.size());
      strip->loadPlugin(description(true), f.mixer.getFormatManager(),
                        [&](bool success) {
                          REQUIRE(success == (mode != 2));
                          completed = true;
                        }, initialState);
      return true;
    };
    auto changed = [&](bool success) {
      REQUIRE(success);
      ++notifications;
      db.clearStrips();
      int index = 0;
      for (auto *strip : f.mixer.getAllStrips()) {
        db.saveStrip(*strip, index++);
        db.saveStripAudio(strip->id, strip->audioEngine().snapshotAll());
        if (auto layer = repository.getLayer(strip->id.toStdString())) {
          layer->gainDb = strip->gainDb();
          REQUIRE(repository.upsertLayer(*layer));
        }
      }
    };
    f.undo.perform(std::make_unique<fiddle::AddChairLayerAction>(
        repository, f.mixer, chair.id, patch.id, 0, instantiate, changed));
    REQUIRE(f.undo.canUndo() && !f.undo.isAtSavePoint());
    REQUIRE(repository.listLayers(chair.id).size() == 1);
    if (mode == 1 || mode == 3) {
      pumpUntil([&] { return !format->pending.empty(); });
      REQUIRE(!completed);
      if (mode == 3)
        REQUIRE(f.undo.perform(std::make_unique<fiddle::RemoveChairAction>(repository, f.mixer, chair.id, changed)));
      else
        REQUIRE(f.undo.undo());
      REQUIRE(!f.mixer.getStrip(id));
      format->completeAll(); // Apply saved state while retained only by undo.
      pumpUntil([&] { return completed; });
      if (mode == 3)
        REQUIRE(f.undo.undo()); // Restore the whole chair after its load completed off-mixer.
      else
        REQUIRE(f.undo.redo());
    } else {
      pumpUntil([&] { return completed; });
    }
    REQUIRE(original->cachedPluginState().getSize() == sizeof(amount));
    float restored = 0;
    std::memcpy(&restored, original->cachedPluginState().getData(), sizeof(restored));
    REQUIRE(restored == amount);
    const float gain = juce::Decibels::gainToDecibels(0.5f);
    original->setGainDb(gain);
    REQUIRE(f.mixer.setStripDirectOutput(id, busId));
    addEffect(original->audioEngine(), "added-layer-fx", 2.0f);
    const auto preparations = SignalProcessor::preparations.size();
    for (int cycle = 0; cycle < 3; ++cycle) {
      REQUIRE(f.undo.undo());
      REQUIRE(f.undo.isAtSavePoint());
      REQUIRE(!f.mixer.getStrip(id));
      REQUIRE(!repository.getLayer(id.toStdString()));
      REQUIRE(db.loadAllStrips().size() == 1);
      patch.name = "Changed catalog patch";
      patch.pluginState.assign(sizeof(float), 0);
      REQUIRE(repository.upsertPatch(patch));
      REQUIRE(f.undo.redo());
      REQUIRE(!f.undo.isAtSavePoint());
      REQUIRE(creations == 1);
      REQUIRE(f.mixer.getStrip(id) == original);
      REQUIRE(f.mixer.stripIndex(id) == 1);
      REQUIRE(original->layerName == "Original violin");
      REQUIRE(original->gainDb() == gain);
      REQUIRE(f.mixer.stripOutputBusId(original->id) == busId);
      REQUIRE(original->audioEngine().snapshotAll().preFaderInserts.size() == 1);
      REQUIRE(repository.getLayer(id.toStdString())->patchName == "Original violin");
      REQUIRE(repository.getLayer(id.toStdString())->gainDb == gain);
      REQUIRE(db.loadAllStrips().size() == 2);
      REQUIRE(f.mixer.getStrip(existingId)->gainDb() == -7.0f);
      REQUIRE(SignalProcessor::preparations.size() == preparations);
      f.expectLevel(0.0f); // Clear queued panic before a new note.
      f.noteOn(1);
      f.expectLevel(mode == 2 ? 0.0f : 0.2f);
    }
    REQUIRE(notifications == (mode == 1 || mode == 3 ? 9 : 7));
    // Removing an added layer and undoing both actions must also compose.
    f.undo.perform(std::make_unique<fiddle::RemoveChairLayerAction>(
        repository, f.mixer, *repository.getLayer(id.toStdString()), changed));
    REQUIRE(f.undo.undo());
    REQUIRE(f.mixer.getStrip(id) == original);
    REQUIRE(f.undo.undo());
    REQUIRE(!f.mixer.getStrip(id));
    REQUIRE(f.undo.isAtSavePoint());
    REQUIRE(f.undo.redo());
    REQUIRE(f.mixer.getStrip(id) == original);
    REQUIRE(f.undo.redo());
    REQUIRE(!f.mixer.getStrip(id));
  }
}

void testSnapshotSurvivesDatabaseReopenAndStateExchange() {
  Sandbox sandbox;
  const auto databaseFile = sandbox.directory.getChildFile("test.sqlite");
  const auto stateFile = sandbox.directory.getChildFile("host-a/state.bin");
  const auto otherStateFile = sandbox.directory.getChildFile("host-b/state.bin");
  fiddle::versioning::VersionId savedVersion;
  fiddle::versioning::Hash savedHash;
  std::string branch;
  std::string busId;
  juce::MemoryBlock savedBlob;
  {
    fiddle::FiddleDatabase db;
    REQUIRE(db.open(databaseFile));
    fiddle::versioning::VersionStore versions(*db.getVersionStorage());
    const auto root = versions.initializeEmpty();
    branch = versions.getVersion(root)->branchId;
    MixerFixture f;
    const auto a = f.instrument(0.1f, 1);
    const auto b = f.instrument(0.2f, 2);
    REQUIRE(f.commands.addGroupBus("Saved Strings", {a, b}));
    auto *bus = f.mixer.getAllGroupBuses().front();
    busId = bus->id.toStdString();
    bus->setGainDb(-3.0f);
    bus->setMuted(true);
    bus->setSoloed(true);
    addEffect(bus->audioEngine(), "pre", 2.0f);
    addEffect(bus->audioEngine(), "post", 0.25f, 0,
               fiddle::StripInsertPosition::postFader);
    REQUIRE(bus->audioEngine().setBypassed("post", true));
    f.mixer.getStrip(a)->setMuted(true);
    f.mixer.getStrip(b)->setGainDb(-9.0f);
    f.mixer.getStrip(b)->setPluginMidiChannel(1);
    f.mixer.masterAudio().setGainDb(-6.0f);
    f.mixer.setProjectSettings({725, {"chair-a", "chair-b"}, {{"chair-a", {-3.0, {{"layer-a", 0.6}, {"layer-b", 0.4}}}}}});

    fiddle::StateManager state;
    state.setVersionStore(&versions);
    state.setCurrentBranchId(branch);
    state.setConfigName("Integration");
    state.initialize(stateFile);
    savedVersion = state.commitCurrentState(f.mixer, branch);
    REQUIRE(!savedVersion.empty());
    savedHash = versions.getVersion(savedVersion)->stateHash;
    savedBlob = state.buildStateBlob(f.mixer);
    state.publishBlob(savedBlob);
    fiddle::StateSharedMemory host(false, stateFile);
    REQUIRE(host.pullState() == savedBlob);

    // A second isolated endpoint must neither read nor overwrite this host.
    fiddle::StateSharedMemory otherHost(false, otherStateFile);
    REQUIRE(!otherHost.isReady());
    fiddle::StateSharedMemory otherProducer(true, otherStateFile);
    const juce::MemoryBlock sentinel("other", 5);
    otherProducer.pushState(sentinel);
    REQUIRE(otherHost.pullState() == sentinel);
    REQUIRE(host.pullState() == savedBlob);

    REQUIRE(f.commands.removeGroupBus(bus->id));
    f.mixer.getStrip(a)->setMuted(false);
    REQUIRE(state.commitCurrentState(f.mixer, branch) != savedVersion);
  } // Close SQLite and destroy every mixer/processor before reading again.
  {
    fiddle::FiddleDatabase db;
    REQUIRE(db.open(databaseFile));
    fiddle::versioning::VersionStore versions(*db.getVersionStorage());
    const auto target = versions.resolveProjectRestoreTarget(branch, savedVersion, "");
    REQUIRE(target && target->versionId == savedVersion);
    REQUIRE(versions.getVersion(savedVersion)->stateHash == savedHash);
    const auto state = versions.getState(savedHash);
    REQUIRE(state && state->globalState.groupBuses.size() == 1);
    const auto &bus = state->globalState.groupBuses.front();
    REQUIRE(bus.id == busId && bus.name == "Saved Strings");
    REQUIRE(bus.gainDb == -3.0f && bus.muted && bus.soloed);
    REQUIRE(state->globalState.masterGainDb == -6.0f);
    const fiddle::ProjectSettings settings{725, {"chair-a", "chair-b"}, {{"chair-a", {-3.0, {{"layer-a", 0.6}, {"layer-b", 0.4}}}}}};
    REQUIRE(state->globalState.projectSettings == settings);
    const auto rack = fiddle::deserializeStripAudioSnapshot(
        bus.audioInsertState.data(), bus.audioInsertState.size());
    REQUIRE(rack.preFaderInserts.size() == 1 && rack.postFaderInserts.size() == 1);
    REQUIRE(rack.preFaderInserts.front().slotId == "pre");
    REQUIRE(rack.postFaderInserts.front().slotId == "post");
    REQUIRE(rack.postFaderInserts.front().bypassed);
    float savedAmount = 0;
    const auto &pluginState = rack.preFaderInserts.front().pluginState;
    REQUIRE(pluginState.getSize() == sizeof(savedAmount));
    std::memcpy(&savedAmount, pluginState.getData(), sizeof(savedAmount));
    REQUIRE(savedAmount == 2.0f);
    REQUIRE(state->stripHashes.size() == 2);
    const auto first = versions.getStripBlob(state->stripHashes[0]);
    const auto second = versions.getStripBlob(state->stripHashes[1]);
    REQUIRE(first && second);
    REQUIRE(first->directOutputBusId == busId && second->directOutputBusId == busId);
    REQUIRE(first->muted && second->gainDb == -9.0f);
    REQUIRE(first->pluginMidiChannel == 0 && second->pluginMidiChannel == 1);

    const auto restored = fiddle::StateManager::deserializeBlob(
        savedBlob.getData(), savedBlob.getSize());
    REQUIRE(restored && restored->stateHash == savedHash);
    REQUIRE(restored->projectSettings == settings);
    REQUIRE(!restored->ancestorHashes.empty());
    REQUIRE(restored->ancestorHashes.back() == savedVersion);
    REQUIRE(restored->strips.size() == 2 && restored->strips.front().muted);
    REQUIRE(restored->strips[0].pluginMidiChannel == 0 &&
            restored->strips[1].pluginMidiChannel == 1);
  }
}

void testCompiledBridgeThroughMixer() {
  MixerFixture f;
  juce::String error;
  const auto doc = fiddle::BridgeMapDocument::compile(juce::File(FIDDLE_TEST_ROOT).getChildFile(
      "experiments/orchestral-strings-bridge/r3/Fiddle-Orchestral-Strings-r3.doricolib").loadFileAsString(), error);
  REQUIRE(doc);
  fiddle::BridgeMapProject project;
  project.documents[doc->contentHash] = doc;
  project.assignments[{0, 2}] = doc->contentHash;
  fiddle::NoteStreamTracker tracker;
  tracker.setBridgeMaps(project); tracker.verifyBridge(0, 2);
  std::array<std::vector<juce::MidiMessage>, 2> received;
  for (int layer = 0; layer < 2; ++layer) {
    const auto id = f.instrument(layer ? 0.25f : 0.125f, 1);
    auto processor = std::make_unique<SignalProcessor>(true, layer ? 0.25f : 0.125f);
    processor->onMidi = [&, layer](const juce::MidiMessage &msg) { received[layer].push_back(msg); };
    auto *strip = f.mixer.getStrip(id);
    REQUIRE(strip->installInstrumentProcessor(description(true), std::move(processor), error));
    auto map = std::make_shared<fiddle::ExpressionMapData>();
    fiddle::TechniqueCombination row; row.name = "Vibrato";
    row.techniqueIDs = {"pt.natural", "pt.conVibrato"};
    row.volumeType = fiddle::VolumeType::kCC; row.volumeCC = 1;
    row.switchOnActions.push_back({fiddle::SwitchActionType::CC, 20 + layer, 73});
    map->combinations.push_back(row); strip->setExpressionMap(map);
  }
  fiddle::NoteStreamTracker::Callbacks callbacks;
  callbacks.onNoteStarted = [&](const fiddle::Note &input) {
    REQUIRE(fiddle::collectInputTechniqueIds(input) == std::set<std::string>({"pt.natural", "pt.conVibrato"}));
    REQUIRE(input.notation_dimensions().at("dorico_length_category") == 2);
    auto note = input; f.mixer.routeAnnotatedNoteOn(0, 1, note, f.now);
  };
  callbacks.onNoteEnded = [&](const fiddle::Note &input) {
    auto note = input; f.mixer.routeAnnotatedNoteOff(0, 1, note, f.now);
  };
  tracker.setCallbacks(callbacks);
  const auto send = [&](bool key, int number, int value) {
    fiddle::MidiEvent event; event.set_port(0); event.set_channel(2);
    if (key) { event.mutable_note_on()->set_note_number(number); event.mutable_note_on()->set_velocity(value); }
    else { event.mutable_cc()->set_controller_number(number); event.mutable_cc()->set_controller_value(value); }
    tracker.processEvent(event);
    if (!key && !tracker.consumesBridgeCC(0, 2, number))
      f.mixer.routeAnnotatedCC(0, 1, event, juce::MidiMessage::controllerEvent(2, number, value), f.now);
  };
  for (const auto &d : doc->compiled->dimensions) send(d.key, d.number, d.number == 102 && !d.key ? 2 : d.reset);
  send(false, 105, 2); f.expectLevel(0);
  for (const auto &messages : received) REQUIRE(messages.empty());
  send(true, 72, 100); f.expectLevel(0.375f);
  for (int layer = 0; layer < 2; ++layer) {
    bool actionSeen = false, noteSeen = false;
    for (const auto &msg : received[layer]) {
      if (msg.isController() && msg.getControllerNumber() == 20 + layer) {
        REQUIRE(!noteSeen && msg.getControllerValue() == 73); actionSeen = true;
      }
      if (msg.isNoteOn()) { REQUIRE(actionSeen && msg.getNoteNumber() == 72); noteSeen = true; }
      REQUIRE(!msg.isController() || msg.getControllerNumber() < 102 || msg.getControllerNumber() > 119);
    }
    REQUIRE(noteSeen);
  }
  send(true, 72, 0); f.expectLevel(0);
}

// A layer's own expression map, played through the mixer as Dorico would:
// init actions at transport start, kChannelSwitch routing, millisecondsBefore,
// and Off actions only when the switch changes (overlaps keep the successor).
void testLayerMapPlaysLikeDorico() {
  using fiddle::SwitchActionType;
  MixerFixture f;
  f.now = 1000;
  juce::String error;
  const auto id = f.mixer.addStrip();
  auto *strip = f.mixer.getStrip(id);
  strip->setInputAssignment(0, 1); // Dorico channel 2
  std::vector<std::pair<double, juce::MidiMessage>> received;
  auto processor = std::make_unique<SignalProcessor>(true, 0.25f);
  processor->onMidi = [&](const juce::MidiMessage &msg) { received.emplace_back(f.now, msg); };
  REQUIRE(strip->installInstrumentProcessor(description(true), std::move(processor), error));
  auto map = std::make_shared<fiddle::ExpressionMapData>();
  map->initActions = {{SwitchActionType::CC, 7, 100}};
  map->combinations.push_back(fiddle::TechniqueCombination{
      .name = "Tremolo", .techniqueIDs = {"pt.tremolo"},
      .switchOnActions = {{SwitchActionType::ChannelSwitch, 5, 0},
                          {SwitchActionType::KeySwitch, 24, 100}},
      .switchOffActions = {{SwitchActionType::CC, 64, 0}},
      .millisecondsBefore = 20});
  map->combinations.push_back(fiddle::TechniqueCombination{
      .name = "Natural", .techniqueIDs = {"pt.natural"},
      .switchOnActions = {{SwitchActionType::KeySwitch, 36, 100}}});
  strip->setExpressionMap(map);

  const auto note = [](uint64_t noteId, int pitch, const char *technique) {
    fiddle::Note n;
    n.set_id(noteId); n.set_channel(2); n.set_note_number(pitch); n.set_start_velocity(90);
    (*n.mutable_notation_techniques())["technique"] = technique;
    return n;
  };
  const double start = f.now;
  f.mixer.transportStarted(start + 5);
  auto tremolo = note(1, 72, "pt.tremolo"), natural = note(2, 74, "pt.natural");
  auto on = tremolo; f.mixer.routeAnnotatedNoteOn(0, 1, on, start + 40);
  on = natural; f.mixer.routeAnnotatedNoteOn(0, 1, on, start + 60);
  auto off = tremolo; f.mixer.routeAnnotatedNoteOff(0, 1, off, start + 70);
  off = natural; f.mixer.routeAnnotatedNoteOff(0, 1, off, start + 80);
  while (f.now < start + 90) f.render();

  struct Expected { double ms; int channel; bool noteOn, noteOff; int number, value; };
  const std::vector<Expected> expected{
      // Switches lead their note by Dorico's default 10 ticks (10 ms at 120 BPM).
      {5, 2, false, false, 7, 100},     // init action, strip channel
      {10, 5, true, false, 24, 100},    // keyswitch 10 ms ahead of its 20 ms-early note
      {20, 5, true, false, 72, 90},     // tremolo plays on its switch channel
      {50, 5, false, false, 64, 0},   // tremolo's Off, on its channel
      {50, 2, true, false, 36, 100},  // natural's On
      {50, 5, false, true, 24, 0},    // latched tremolo keyswitch released
      {60, 2, true, false, 74, 90},
      {70, 5, false, true, 72, 0},    // overlapped note-off follows its note-on
      {80, 2, false, true, 74, 0}};
  REQUIRE(received.size() == expected.size());
  for (size_t i = 0; i < expected.size(); ++i) {
    const auto &[at, msg] = received[i];
    const auto &e = expected[i];
    REQUIRE(std::abs(at - (start + e.ms)) < 2.0);
    REQUIRE(msg.getChannel() == e.channel);
    if (e.noteOn) {
      REQUIRE(msg.isNoteOn() && msg.getNoteNumber() == e.number && msg.getVelocity() == e.value);
    } else if (e.noteOff) {
      REQUIRE(msg.isNoteOff() && msg.getNoteNumber() == e.number);
    } else {
      REQUIRE(msg.isController() && msg.getControllerNumber() == e.number &&
              msg.getControllerValue() == e.value);
    }
  }
}

// Bridge maps pin Dorico's durations to 100%: a written-length staccato note
// ends at the project's staccato percent, or at a layer map's own override.
void testWrittenDurationsUseProjectOptions() {
  MixerFixture f;
  f.now = 1000;
  juce::String error;
  std::array<std::vector<std::pair<double, juce::MidiMessage>>, 2> received;
  for (int layer = 0; layer < 2; ++layer) {
    const auto id = f.mixer.addStrip();
    auto *strip = f.mixer.getStrip(id);
    strip->setInputAssignment(0, 1);
    auto processor = std::make_unique<SignalProcessor>(true, 0.25f);
    processor->onMidi = [&, layer](const juce::MidiMessage &msg) { received[layer].emplace_back(f.now, msg); };
    REQUIRE(strip->installInstrumentProcessor(description(true), std::move(processor), error));
    if (layer == 1) {
      auto map = std::make_shared<fiddle::ExpressionMapData>();
      map->combinations.push_back(fiddle::TechniqueCombination{
          .name = "Staccato", .techniqueIDs = {"pt.staccato"}});
      map->timingOptions[fiddle::DurationCategory::Staccato] = 30;
      strip->setExpressionMap(map);
    }
  }
  auto settings = f.mixer.projectSettings();
  settings.doricoDurationPercents[size_t(fiddle::DurationCategory::Staccato)] = 40;
  REQUIRE(f.undo.perform(std::make_unique<fiddle::SetProjectSettingsAction>(f.mixer, settings, "Durations")));

  fiddle::Note note;
  note.set_id(1); note.set_channel(2); note.set_note_number(60); note.set_start_velocity(90);
  (*note.mutable_notation_techniques())["articulation"] = "pt.staccato";
  (*note.mutable_notation_dimensions())[fiddle::kPinnedPlaybackDimension] = 1.0f;
  const double start = f.now;
  auto on = note; f.mixer.routeAnnotatedNoteOn(0, 1, on, start + 10);
  note.set_duration_samples(static_cast<uint64_t>(f.sampleRate / 10)); // written 100 ms
  auto off = note; f.mixer.routeAnnotatedNoteOff(0, 1, off, start + 110);
  while (f.now < start + 130) f.render();

  for (int layer = 0; layer < 2; ++layer) {
    const double expectedEnd = start + 10 + (layer == 0 ? 40 : 30);
    bool ended = false;
    for (const auto &[at, msg] : received[layer])
      if (msg.isNoteOff() && msg.getNoteNumber() == 60) {
        REQUIRE(std::abs(at - expectedEnd) < 2.0);
        ended = true;
      }
    REQUIRE(ended);
  }
  REQUIRE(f.undo.undo());
  REQUIRE(f.mixer.projectSettings().doricoDurationPercents == fiddle::kDoricoDefaultDurationPercents);
}

// Legato beyond 100% (or a later note's lead) must not let one note's off
// silence the next note of the same pitch, in either arrival order.
void testSamePitchNotesNeverOverlap() {
  MixerFixture f;
  f.now = 1000;
  juce::String error;
  const auto id = f.mixer.addStrip();
  auto *strip = f.mixer.getStrip(id);
  strip->setInputAssignment(0, 1);
  std::vector<std::pair<double, juce::MidiMessage>> received;
  auto processor = std::make_unique<SignalProcessor>(true, 0.25f);
  processor->onMidi = [&](const juce::MidiMessage &msg) { received.emplace_back(f.now, msg); };
  REQUIRE(strip->installInstrumentProcessor(description(true), std::move(processor), error));
  auto map = std::make_shared<fiddle::ExpressionMapData>();
  map->combinations.push_back(fiddle::TechniqueCombination{.name = "Legato", .techniqueIDs = {"pt.legato"}});
  map->timingOptions[fiddle::DurationCategory::Legato] = 120;
  strip->setExpressionMap(map);
  strip->emittedCapture.startCapture();

  const auto note = [&](uint64_t noteId, int pitch) {
    fiddle::Note n;
    n.set_id(noteId); n.set_channel(2); n.set_note_number(pitch); n.set_start_velocity(90);
    n.set_duration_samples(static_cast<uint64_t>(f.sampleRate / 10)); // written 100 ms
    (*n.mutable_notation_techniques())["articulation"] = "pt.legato";
    (*n.mutable_notation_dimensions())[fiddle::kPinnedPlaybackDimension] = 1.0f;
    return n;
  };
  const double start = f.now;
  const auto on = [&](fiddle::Note n, double ms) { f.mixer.routeAnnotatedNoteOn(0, 1, n, start + ms); };
  const auto off = [&](fiddle::Note n, double ms) { f.mixer.routeAnnotatedNoteOff(0, 1, n, start + ms); };
  // Pitch 60: the first note's (extended) off is scheduled before the next on.
  on(note(1, 60), 10); off(note(1, 60), 110); on(note(2, 60), 110); off(note(2, 60), 210);
  // Pitch 62: the next on is scheduled before the first note's off.
  on(note(3, 62), 10); on(note(4, 62), 110); off(note(3, 62), 110); off(note(4, 62), 210);
  while (f.now < start + 260) f.render();

  for (const int pitch : {60, 62}) {
    std::vector<std::pair<double, bool>> events; // (time, on)
    for (const auto &[at, msg] : received)
      if ((msg.isNoteOn() || msg.isNoteOff()) && msg.getNoteNumber() == pitch)
        events.emplace_back(at, msg.isNoteOn());
    REQUIRE(events.size() == 4);
    REQUIRE(events[0].second && !events[1].second && events[2].second && !events[3].second);
    REQUIRE(std::abs(events[1].first - (start + 109)) < 2.0); // cut from 130 ms
    REQUIRE(std::abs(events[2].first - (start + 110)) < 2.0);
    REQUIRE(std::abs(events[3].first - (start + 230)) < 2.0); // last note keeps 120%
    // The emitted-MIDI capture shows each note-off once, where it was sent.
    std::vector<std::pair<double, bool>> captured;
    const auto log = strip->emittedCapture.toVar();
    for (const auto &e : *log.getArray())
      if (int(e["p1"]) == pitch && int(e["type"]) <= 1)
        captured.emplace_back(double(e["t"]), int(e["type"]) == 0);
    std::stable_sort(captured.begin(), captured.end());
    REQUIRE(captured.size() == 4);
    REQUIRE(captured[0].second && !captured[1].second && captured[2].second && !captured[3].second);
  }
}

fiddle::MidiEvent ccEvent(int number, int value) {
  fiddle::MidiEvent event;
  event.mutable_cc()->set_controller_number(static_cast<uint32_t>(number));
  event.mutable_cc()->set_controller_value(static_cast<uint32_t>(value));
  return event;
}

// Stands in for a layer's script (LuaAnnotator): fixed timing and
// controller changes.
struct ScriptedAnnotator : fiddle::Annotator {
  double startOffsetMs = 0, capMs = -1, lengthDeltaMs = 0;
  void onNoteStart(fiddle::Note &, const fiddle::AnnotatorContext &) override {}
  void onNoteEnd(fiddle::Note &, const fiddle::AnnotatorContext &) override {}
  double noteStartOffsetMs() const override { return startOffsetMs; }
  double durationAdjustMs() const override { return lengthDeltaMs; }
  double scheduledNoteOffMs() const override { return capMs; }
  bool transformCC(int &number, int &value, int &channel, const fiddle::AnnotatorContext &) override {
    if (number == 64)
      return false; // the pedal is dropped
    if (number == 1) {
      number = 11; // CC1 is sent as CC11, at half value, on channel 5
      value /= 2;
      channel = 5;
    }
    return true;
  }
  std::string name() const override { return "Scripted"; }
};

// The rest of a chain: what it was given.
struct RecordingAnnotator : fiddle::Annotator {
  bool suppress = false;
  double capMs = -1;
  std::vector<std::tuple<int, int, int>> ccs; // (channel, number, value)
  void onNoteStart(fiddle::Note &, const fiddle::AnnotatorContext &) override {}
  void onNoteEnd(fiddle::Note &, const fiddle::AnnotatorContext &) override {}
  bool noteSuppressed() const override { return suppress; }
  double scheduledNoteOffMs() const override { return capMs; }
  bool onCC(const fiddle::MidiEvent &event, const fiddle::AnnotatorContext &) override {
    ccs.emplace_back(int(event.channel()), int(event.cc().controller_number()), int(event.cc().controller_value()));
    return true;
  }
  std::string name() const override { return "Recording"; }
};

// A capped note ends at its cap or at Dorico's note-off, whichever comes
// first, with one note-off that never cuts a later note of its pitch or
// comes before its own note-on; scripts change controllers before the
// rest of the chain.
void testScriptTimingAndControllers() {
  MixerFixture f;
  f.now = 1000;
  juce::String error;
  const auto id = f.mixer.addStrip();
  auto *strip = f.mixer.getStrip(id);
  strip->setInputAssignment(0, 1);
  std::vector<std::pair<double, juce::MidiMessage>> received;
  auto processor = std::make_unique<SignalProcessor>(true, 0.25f);
  processor->onMidi = [&](const juce::MidiMessage &msg) { received.emplace_back(f.now, msg); };
  REQUIRE(strip->installInstrumentProcessor(description(true), std::move(processor), error));
  auto chain = std::make_unique<fiddle::AnnotatorChain>();
  auto scripted = std::make_unique<ScriptedAnnotator>();
  auto *script = scripted.get();
  auto recording = std::make_unique<RecordingAnnotator>();
  auto *rest = recording.get();
  chain->add(std::move(scripted));
  chain->add(std::move(recording));
  strip->setAnnotatorChainForTesting(std::move(chain));

  const auto note = [&](uint64_t noteId, int pitch) {
    fiddle::Note n;
    n.set_id(noteId); n.set_channel(2); n.set_note_number(pitch); n.set_start_velocity(90);
    return n;
  };
  const double start = f.now;
  const auto on = [&](uint64_t noteId, int pitch, double ms) {
    auto n = note(noteId, pitch);
    f.mixer.routeAnnotatedNoteOn(0, 1, n, start + ms);
  };
  const auto off = [&](uint64_t noteId, int pitch, double ms) {
    auto n = note(noteId, pitch);
    f.mixer.routeAnnotatedNoteOff(0, 1, n, start + ms);
  };
  script->capMs = 80;
  on(1, 60, 10); off(1, 60, 210);                   // long: ends at its cap
  on(2, 62, 10); off(2, 62, 60);                    // short: ends at Dorico's off
  on(3, 64, 10); on(4, 64, 60); off(3, 64, 110); off(4, 64, 310); // re-struck before the cap
  script->capMs = -1;
  on(9, 69, 10);                                    // an ordinary note, then a capped one
  script->capMs = 80;
  on(10, 69, 30); off(9, 69, 60); off(10, 69, 330);
  script->capMs = -1;
  script->startOffsetMs = 20;
  script->lengthDeltaMs = -400;
  on(5, 65, 10); off(5, 65, 110);                   // would end before it starts
  script->startOffsetMs = 0;
  script->lengthDeltaMs = 0;
  f.mixer.routeAnnotatedCC(0, 1, ccEvent(1, 100), juce::MidiMessage::controllerEvent(2, 1, 100), start + 10);
  f.mixer.routeAnnotatedCC(0, 1, ccEvent(64, 127), juce::MidiMessage::controllerEvent(2, 64, 127), start + 10);
  f.mixer.routeAnnotatedCC(0, 1, ccEvent(7, 90), juce::MidiMessage::controllerEvent(2, 7, 90), start + 10);
  while (f.now < start + 400) f.render();

  const auto events = [&](int pitch) {
    std::vector<std::pair<double, bool>> result; // (time from start, on)
    for (const auto &[at, msg] : received)
      if ((msg.isNoteOn() || msg.isNoteOff()) && msg.getNoteNumber() == pitch)
        result.emplace_back(at - start, msg.isNoteOn());
    return result;
  };
  const auto near = [](double a, double b) { return std::abs(a - b) < 2.0; };
  auto e = events(60);
  REQUIRE(e.size() == 2 && e[0].second && !e[1].second && near(e[1].first, 90));
  e = events(62);
  REQUIRE(e.size() == 2 && !e[1].second && near(e[1].first, 60));
  e = events(64);
  REQUIRE(e.size() == 4 && e[0].second && !e[1].second && e[2].second && !e[3].second);
  REQUIRE(near(e[1].first, 59) && near(e[2].first, 60) && near(e[3].first, 140));
  e = events(65);
  REQUIRE(e.size() == 2 && e[0].second && !e[1].second && near(e[0].first, 30) && near(e[1].first, 30));
  e = events(69);
  REQUIRE(e.size() == 4 && e[0].second && !e[1].second && e[2].second && !e[3].second);
  REQUIRE(near(e[1].first, 29) && near(e[2].first, 30) && near(e[3].first, 110));
  // The rest of the chain saw the changed controller, on its new channel.
  REQUIRE(std::find(rest->ccs.begin(), rest->ccs.end(), std::make_tuple(5, 11, 50)) != rest->ccs.end());

  std::vector<std::tuple<int, int, int>> ccs; // (channel, number, value)
  for (const auto &[at, msg] : received)
    if (msg.isController())
      ccs.emplace_back(msg.getChannel(), msg.getControllerNumber(), msg.getControllerValue());
  REQUIRE(std::find(ccs.begin(), ccs.end(), std::make_tuple(5, 11, 50)) != ccs.end());
  REQUIRE(std::find(ccs.begin(), ccs.end(), std::make_tuple(2, 7, 90)) != ccs.end());
  for (const auto &[channel, number, value] : ccs)
    REQUIRE(number != 64 && number != 1);

  // As playback runs: Dorico's note-off for a capped note whose note-off has
  // already been sent sends nothing more, so it can't cut the next note.
  const double later = f.now - start;
  script->capMs = 30;
  script->lengthDeltaMs = -100;
  on(7, 67, later + 5);
  while (f.now < start + later + 60) f.render();    // its note-off has gone out
  script->capMs = -1;
  script->lengthDeltaMs = 0;
  on(8, 67, later + 70);
  script->lengthDeltaMs = -100;
  off(7, 67, later + 80);                           // would end before the first note's off
  script->lengthDeltaMs = 0;
  off(8, 67, later + 200);
  while (f.now < start + later + 250) f.render();
  e = events(67);
  REQUIRE(e.size() == 4 && e[0].second && !e[1].second && e[2].second && !e[3].second);
  REQUIRE(near(e[1].first, later + 35) && near(e[3].first, later + 200));

  // A stray note-off (no note-on to match) stays where it was asked for.
  const double stray = strip->scheduleNoteOff(start + later + 500, juce::MidiMessage::noteOff(2, 60, (juce::uint8)64));
  REQUIRE(near(stray - start, later + 500));

  // A panic or stop forgets capped notes still waiting for Dorico's note-off.
  script->capMs = 50;
  on(11, 70, later + 300);
  strip->allNotesOff();
  REQUIRE(!strip->finishCappedNote({11, 2, 70}, start + later + 400));
  script->capMs = -1;

  // A withheld note takes no cap from annotators after the one withholding it.
  fiddle::AnnotatorChain only;
  auto suppressor = std::make_unique<RecordingAnnotator>();
  suppressor->suppress = true;
  auto capper = std::make_unique<RecordingAnnotator>();
  capper->capMs = 40;
  only.add(std::move(suppressor));
  only.add(std::move(capper));
  fiddle::Note withheld;
  only.onNoteStart(withheld, fiddle::AnnotatorContext{});
  REQUIRE(only.noteSuppressed() && only.scheduledNoteOffMs() < 0);
}

// A pinned bridge's linear dynamics reach the instrument on the project's
// Dorico curve (power 1.75 here), and a layer map's own curve wins.
void testPinnedDynamicsUseLayerCurves() {
  MixerFixture f;
  f.now = 1000;
  juce::String error;
  std::array<std::vector<juce::MidiMessage>, 2> received;
  for (int layer = 0; layer < 2; ++layer) {
    const auto id = f.mixer.addStrip();
    auto *strip = f.mixer.getStrip(id);
    strip->setInputAssignment(0, 1);
    auto processor = std::make_unique<SignalProcessor>(true, 0.25f);
    processor->onMidi = [&, layer](const juce::MidiMessage &msg) { received[layer].push_back(msg); };
    REQUIRE(strip->installInstrumentProcessor(description(true), std::move(processor), error));
    auto map = std::make_shared<fiddle::ExpressionMapData>();
    map->combinations.push_back(fiddle::TechniqueCombination{.name = "Natural", .techniqueIDs = {"pt.natural"}});
    if (layer == 1)
      map->dynamicsOverrides.curve = std::array<double, 3>{0.5, 1.0, 1.0};
    strip->setExpressionMap(map);
  }
  auto settings = f.mixer.projectSettings();
  settings.doricoDynamics.lowerPower = settings.doricoDynamics.upperPower = 1.75;
  f.mixer.setProjectSettings(settings);

  fiddle::DoricoDynamics bridge;
  bridge.lowerPower = bridge.upperPower = 1.0;
  bridge.minLevel = fiddle::kBridgeDynamicsMinLevel;
  bridge.maxLevel = fiddle::kBridgeDynamicsMaxLevel;
  fiddle::Note note;
  note.set_id(1); note.set_channel(2); note.set_note_number(60);
  note.set_start_velocity(bridge.midiValue(-1)); // p
  note.set_dynamics_mode(fiddle::Note::VELOCITY);
  (*note.mutable_notation_techniques())["articulation"] = "pt.natural";
  (*note.mutable_notation_dimensions())[fiddle::kPinnedPlaybackDimension] = 1.0f;
  auto on = note; f.mixer.routeAnnotatedNoteOn(0, 1, on, f.now + 5);
  for (int i = 0; i < 10; ++i) f.render();

  auto project = settings.doricoDynamics, linear = settings.doricoDynamics;
  linear.lowerPower = linear.upperPower = 1.0;
  for (int layer = 0; layer < 2; ++layer) {
    const auto expected = (layer == 0 ? project : linear).midiValue(-1);
    bool seen = false;
    for (const auto &msg : received[layer])
      if (msg.isNoteOn()) {
        REQUIRE(std::abs(msg.getVelocity() - expected) <= 1);
        seen = true;
      }
    REQUIRE(seen);
  }
}

void testBridgeMapVersioningAndVerification() {
  Sandbox sandbox;
  const auto databaseFile = sandbox.directory.getChildFile("bridge.sqlite");
  const auto source = juce::File(FIDDLE_TEST_ROOT).getChildFile(
      "experiments/orchestral-winds-bridge/brass-r1/Fiddle-Orchestral-Brass-r1.doricolib").loadFileAsString();
  std::string savedVersion, savedBranch, sourceSnapshot;
  juce::String originalHash;
  {
    fiddle::FiddleDatabase db;
    REQUIRE(db.open(databaseFile));
    fiddle::versioning::VersionStore versions(*db.getVersionStorage());
    const auto root = versions.initializeEmpty();
    savedBranch = versions.getVersion(root)->branchId;
    MixerFixture f;
    fiddle::NoteStreamTracker tracker;
    bool busy = false;
    fiddle::BridgeMapCommands bridges(f.mixer, tracker, f.undo, [] {}, [&] { return busy; });
    REQUIRE(bridges.publish(source));
    originalHash = bridges.status()["documents"][0]["hash"].toString();
    // Re-adding the same map succeeds without a change or an Undo step.
    const auto settingsBefore = f.mixer.projectSettings().bridgeMapsJson;
    REQUIRE(bridges.publish(source));
    REQUIRE(bridges.status()["documents"].size() == 1);
    REQUIRE(f.mixer.projectSettings().bridgeMapsJson == settingsBefore);
    REQUIRE(bridges.assign(0, 2, originalHash));
    REQUIRE(!bridges.assign(0, 1, originalHash)); // Reserved metronome.
    REQUIRE(bridges.verify(0, 2, source));
    REQUIRE(bool(bridges.status()["assignments"][0]["verified"]));
    REQUIRE(!bridges.verify(0, 2, source.replace("<version>1</version>", "<version>2</version>")));
    REQUIRE(!bool(bridges.status()["assignments"][0]["verified"]));
    REQUIRE(bridges.verify(0, 2, source));
    sourceSnapshot = f.mixer.projectSettings().bridgeMapsJson;
    REQUIRE(!bridges.importBundle(""));
    REQUIRE(f.mixer.projectSettings().bridgeMapsJson == sourceSnapshot);
    busy = true;
    REQUIRE(!bridges.assign(1, 2, originalHash));
    busy = false;
    REQUIRE(f.undo.undo()); // Undo assignment.
    REQUIRE(bridges.status()["assignments"].size() == 0);
    REQUIRE(f.undo.redo());
    REQUIRE(!bool(bridges.status()["assignments"][0]["verified"]));
    REQUIRE(f.mixer.projectSettings().bridgeMapsJson == sourceSnapshot);

    // Edit -> new immutable identity; existing endpoint stays pinned.
    REQUIRE(bridges.publish(source, originalHash));
    REQUIRE(bridges.status()["documents"].size() == 2);
    REQUIRE(bridges.exportXml(originalHash) == source);
    const auto editedStatus = bridges.status();
    for (const auto &revision : *editedStatus["documents"].getArray()) {
      if (revision["hash"].toString() == originalHash) continue;
      const auto editedXml = bridges.exportXml(revision["hash"].toString());
      REQUIRE(!editedXml.contains("ptmg.user.Fiddle.OrchestralBrass.r1."));
      REQUIRE(editedXml.contains("ptmg.user.Fiddle.Bridge."));
      REQUIRE(revision["entityId"].toString() != "xmap.user.Fiddle.OrchestralBrass.Inspection.r1");
    }
    REQUIRE(bridges.status()["assignments"][0]["hash"].toString() == originalHash);
    REQUIRE(f.undo.undo()); // Keep the snapshot with only the original document.
    fiddle::StateManager state;
    state.setVersionStore(&versions); state.setCurrentBranchId(savedBranch);
    state.initialize(sandbox.directory.getChildFile("state.bin"));
    savedVersion = state.commitCurrentState(f.mixer, savedBranch);
    const auto blob = state.buildStateBlob(f.mixer, false);
    const auto restored = fiddle::StateManager::deserializeBlob(blob.getData(), blob.getSize());
    REQUIRE(restored && restored->projectSettings.bridgeMapsJson == sourceSnapshot);
    REQUIRE(bridges.exportBundle() == juce::String(sourceSnapshot));
  }
  {
    fiddle::FiddleDatabase db;
    REQUIRE(db.open(databaseFile));
    fiddle::versioning::VersionStore versions(*db.getVersionStorage());
    const auto target = versions.resolveProjectRestoreTarget(savedBranch, savedVersion, "");
    REQUIRE(target && target->versionId == savedVersion);
    const auto saved = versions.getState(versions.getVersion(savedVersion)->stateHash);
    REQUIRE(saved && saved->globalState.projectSettings.bridgeMapsJson == sourceSnapshot);
    MixerFixture f;
    fiddle::NoteStreamTracker tracker;
    fiddle::BridgeMapCommands bridges(f.mixer, tracker, f.undo, [] {}, [] { return false; });
    fiddle::ProjectRestoreService restore(f.mixer, versions, nullptr, {});
    REQUIRE(restore.restore(*saved).accepted);
    REQUIRE(bridges.exportXml(originalHash) == source);
    REQUIRE(!bool(bridges.status()["assignments"][0]["verified"]));
    auto corrupt = *saved;
    corrupt.globalState.projectSettings.bridgeMapsJson = "corrupt";
    REQUIRE(!restore.restore(corrupt).accepted);
    REQUIRE(bridges.exportXml(originalHash) == source);
    // A portable bundle needs no source files or previous bridge library.
    REQUIRE(bridges.importBundle(juce::String(sourceSnapshot)));
  }
}

// Publishing refuses a revision whose beacon matches another revision of its
// family, installed or in the project: Dorico's beacon must name one revision.
void testBridgePublishRefusesClashingBeacon() {
  const auto root = juce::File(FIDDLE_TEST_ROOT).getChildFile("experiments/orchestral-strings-bridge");
  const auto r5 = root.getChildFile("r5/Fiddle-Orchestral-Strings-r5.doricolib").loadFileAsString();
  const auto r4 = root.getChildFile("r4/Fiddle-Orchestral-Strings-r4.doricolib").loadFileAsString();
  juce::String error;
  const auto r5doc = fiddle::BridgeMapDocument::compile(r5, error);
  const auto r4doc = fiddle::BridgeMapDocument::compile(r4, error);
  REQUIRE(r5doc && r4doc);
  {
    MixerFixture f;
    fiddle::NoteStreamTracker tracker;
    fiddle::BridgeMapCommands bridges(f.mixer, tracker, f.undo, [] {}, [] { return false; });
    auto archive = std::make_shared<fiddle::BridgeRevisionArchive>();
    archive->add(r4doc->compiled);
    bridges.setArchive(archive);
    REQUIRE(bridges.publish(r5)); // distinct beacons
  }
  {
    MixerFixture f;
    fiddle::NoteStreamTracker tracker;
    fiddle::BridgeMapCommands bridges(f.mixer, tracker, f.undo, [] {}, [] { return false; });
    auto clash = std::make_shared<fiddle::CompiledBridgeMap>(*r4doc->compiled);
    clash->entityId = fiddle::BridgeRevisionArchive::familyOf(r5doc->compiled->entityId) + ".r9";
    clash->revision = 9;
    clash->beacon = r5doc->compiled->beacon;
    auto archive = std::make_shared<fiddle::BridgeRevisionArchive>();
    archive->add(clash);
    bridges.setArchive(archive);
    REQUIRE(!bridges.publish(r5));
    REQUIRE(bridges.status()["error"].toString().contains("couldn't tell them apart"));
  }
}

void testBridgeSectionsFromChairs() {
  MixerFixture f;
  fiddle::NoteStreamTracker tracker;
  bool busy = false;
  fiddle::BridgeMapCommands bridges(f.mixer, tracker, f.undo, [] {}, [&] { return busy; });
  const auto root = juce::File(FIDDLE_TEST_ROOT).getChildFile("experiments");
  const auto load = [&](const fiddle::BridgeSectionInfo &info) {
    for (const auto *dir : {"orchestral-strings-bridge/r6", "orchestral-winds-bridge/woodwinds-r4",
                            "orchestral-winds-bridge/brass-r4", "orchestral-percussion-bridge/pitched-percussion-r3",
                            "unpitched-percussion-bridge/unpitched-percussion-r5", "fretted-bridge/fretted-r2",
                            "keyboards-bridge/keyboards-r1"}) {
      const auto file = root.getChildFile(dir).getChildFile(info.templateFile);
      if (file.existsAsFile()) return file.loadFileAsString();
    }
    return juce::String{};
  };
  const std::vector<fiddle::BridgeMapCommands::ChairInput> chairs{
      {1, "instrument.strings.violin"}, {2, "instrument.wind.flute"}, {3, "instrument.brass.horn.f"},
      {4, "instrument.pitchedpercussion.timpani"}, {5, "instrument.keyboard.piano"}, {17, "instrument.strings.viola"},
      {6, "instrument.orchestral.unpitched.snare.drum"}, {7, "instrument.fretted.classical-guitar"},
      {8, "instrument.fretted.4-string-bass-guitar.alias.4-string-bass"}, {9, "instrument.pitchedpercussion.harp"}};
  REQUIRE(bridges.applyChairSections(chairs, load));
  auto status = bridges.status();
  REQUIRE(status["documents"].size() == 7);
  REQUIRE(status["assignments"].size() == 9); // harp keeps the universal map
  fiddle::BridgeMapProject project; juce::String error;
  REQUIRE(fiddle::BridgeMapProject::parse(f.mixer.projectSettings().bridgeMapsJson, project, error));
  REQUIRE(project.sections.size() == 7);
  REQUIRE(project.assignments.at({0, 2}) == project.sections.at("strings"));
  REQUIRE(project.assignments.at({1, 2}) == project.sections.at("strings"));
  REQUIRE(project.assignments.at({0, 5}) == project.sections.at("pitched-percussion"));
  REQUIRE(project.assignments.at({0, 6}) == project.sections.at("keyboards"));
  REQUIRE(project.assignments.at({0, 7}) == project.sections.at("unpitched-percussion"));
  REQUIRE(project.documents.at(project.sections.at("unpitched-percussion"))->percussionMapId
          == "drumkitmap.user.Fiddle.OrchestralUnpitchedPercussion.r5");
  REQUIRE(project.assignments.at({0, 8}) == project.sections.at("fretted"));
  REQUIRE(project.assignments.at({0, 9}) == project.sections.at("fretted"));
  REQUIRE(!project.assignments.count({0, 10})); // harp keeps the universal map
  // Reapplying unchanged chairs records nothing.
  const auto before = f.mixer.projectSettings().bridgeMapsJson;
  REQUIRE(bridges.applyChairSections(chairs, load));
  REQUIRE(f.mixer.projectSettings().bridgeMapsJson == before);
  f.undo.undo();
  REQUIRE(f.mixer.projectSettings().bridgeMapsJson.empty());
  f.undo.redo();
  REQUIRE(f.mixer.projectSettings().bridgeMapsJson == before);
  // A branch's pinned revision is kept rather than replaced by the built-in.
  const auto r3 = fiddle::BridgeMapDocument::compile(root.getChildFile(
      "orchestral-strings-bridge/r3/Fiddle-Orchestral-Strings-r3.doricolib").loadFileAsString(), error);
  REQUIRE(r3);
  auto pinned = project; pinned.documents[r3->contentHash] = r3; pinned.sections["strings"] = r3->contentHash;
  REQUIRE(bridges.importBundle(pinned.serialize()));
  REQUIRE(bridges.applyChairSections(chairs, load));
  REQUIRE(fiddle::BridgeMapProject::parse(f.mixer.projectSettings().bridgeMapsJson, project, error));
  REQUIRE(project.assignments.at({0, 2}) == r3->contentHash);
  REQUIRE(project.documents.size() == 7); // the unused built-in strings revision is dropped
  busy = true;
  REQUIRE(!bridges.applyChairSections(chairs, load));
  busy = false;
  // Every section is pinned now, so no built-in template is needed.
  REQUIRE(bridges.applyChairSections(chairs, [](const fiddle::BridgeSectionInfo &) { return juce::String{}; }));

  // The pinned r3 can be moved to the built-in revision, with every channel
  // that used it, in one undoable change.
  bridges.setBuiltIns(load);
  status = bridges.status();
  const auto section = [&](const char *key) {
    for (const auto &s : *status["sections"].getArray()) if (s["key"].toString() == key) return s;
    return juce::var();
  };
  REQUIRE(bool(section("strings")["updateAvailable"]) && !bool(section("strings")["pinsPlayback"]));
  REQUIRE(int(section("strings")["builtInRevision"]) == 6 && bool(section("strings")["builtInPinsPlayback"]));
  REQUIRE(!bool(section("woodwinds")["updateAvailable"]) && bool(section("woodwinds")["pinsPlayback"]));
  const auto beforeUpdate = f.mixer.projectSettings().bridgeMapsJson;
  busy = true;
  REQUIRE(!bridges.useBuiltInSections());
  busy = false;
  REQUIRE(bridges.useBuiltInSections({"strings"}));
  REQUIRE(fiddle::BridgeMapProject::parse(f.mixer.projectSettings().bridgeMapsJson, project, error));
  REQUIRE(project.sections.at("strings") != r3->contentHash);
  REQUIRE(project.assignments.at({0, 2}) == project.sections.at("strings"));
  REQUIRE(project.assignments.at({1, 2}) == project.sections.at("strings"));
  REQUIRE(project.documents.size() == 7 && !project.documents.count(r3->contentHash));
  REQUIRE(project.documents.at(project.sections.at("strings"))->revision == 6);
  status = bridges.status();
  REQUIRE(!bool(section("strings")["updateAvailable"]));
  // Nothing left to update records nothing.
  const auto updated = f.mixer.projectSettings().bridgeMapsJson;
  REQUIRE(bridges.useBuiltInSections() && f.mixer.projectSettings().bridgeMapsJson == updated);
  REQUIRE(bridges.assignedSectionRevisions().at("strings") == 6);
  REQUIRE(bridges.plannedSectionRevision("strings") == 6);
  REQUIRE(bridges.revisionForHash(project.sections.at("strings")) == 6);
  bridges.setArchive(std::make_shared<fiddle::BridgeRevisionArchive>(), {{"archived-hash", 7}});
  REQUIRE(bridges.revisionForHash("archived-hash") == 7);
  // An older built-in map must not be advertised as an update or downgrade a newer pin.
  bridges.setBuiltIns([&](const fiddle::BridgeSectionInfo &info) {
    if (std::string(info.key) == "strings") return r3->sourceXml;
    return load(info);
  });
  status = bridges.status();
  REQUIRE(!bool(section("strings")["updateAvailable"]) && bool(section("strings")["builtInOlder"]));
  REQUIRE(bridges.useBuiltInSections() && f.mixer.projectSettings().bridgeMapsJson == updated);
  REQUIRE(f.undo.undo() && f.mixer.projectSettings().bridgeMapsJson == beforeUpdate);
  // Sections pinned in the project but without any assigned chair channel are omitted.
  REQUIRE(bridges.applyChairSections({{1, "instrument.strings.violin"}}, load));
  const auto stringsOnly = bridges.assignedSectionRevisions();
  REQUIRE(stringsOnly.count("strings") == 1 && !stringsOnly.count("woodwinds") && !stringsOnly.count("brass"));

  // A newly added built-in section (unpinned in an older saved project) advertises
  // updateAvailable only when a chair in that section exists, and useBuiltInSections
  // pins it and routes those chairs so Install Playback Template becomes enabled.
  bridges.setBuiltIns(load);
  REQUIRE(fiddle::BridgeMapProject::parse(f.mixer.projectSettings().bridgeMapsJson, project, error));
  const auto kbHash = project.sections.at("keyboards");
  project.sections.erase("keyboards");
  project.documents.erase(kbHash);
  REQUIRE(bridges.importBundle(project.serialize()));
  const std::vector<fiddle::BridgeMapCommands::ChairInput> violinOnly{{1, "instrument.strings.violin"}};
  const std::vector<fiddle::BridgeMapCommands::ChairInput> withPiano{
      {1, "instrument.strings.violin"}, {5, "instrument.keyboard.piano"}};
  status = bridges.status(violinOnly);
  REQUIRE(!bool(section("keyboards")["updateAvailable"]));
  status = bridges.status(withPiano);
  REQUIRE(bool(section("keyboards")["updateAvailable"]) && section("keyboards")["hash"].toString().isEmpty());
  // Using chairProvider matches passing chairs explicitly.
  bridges.setChairProvider([&] { return withPiano; });
  status = bridges.status();
  REQUIRE(bool(section("keyboards")["updateAvailable"]));
  const auto beforeAdopt = f.mixer.projectSettings().bridgeMapsJson;
  REQUIRE(bridges.useBuiltInSections({"keyboards"}));
  REQUIRE(fiddle::BridgeMapProject::parse(f.mixer.projectSettings().bridgeMapsJson, project, error));
  REQUIRE(project.sections.at("keyboards") == kbHash);
  REQUIRE(project.assignments.at({0, 6}) == kbHash);
  status = bridges.status();
  REQUIRE(!bool(section("keyboards")["updateAvailable"]));
  REQUIRE(f.undo.undo() && f.mixer.projectSettings().bridgeMapsJson == beforeAdopt);
}

void testProjectSettingsAndAtomicMixerUndo() {
  MixerFixture f;
  const auto a = f.instrument(0.1f, 1), b = f.instrument(0.2f, 2);
  const fiddle::ProjectSettings initial = f.mixer.projectSettings();
  const fiddle::ProjectSettings edited{650, {"chair-a"}};
  REQUIRE(f.undo.perform(std::make_unique<fiddle::SetProjectSettingsAction>(f.mixer, edited, "Project settings")));
  REQUIRE(f.mixer.projectSettings() == edited);
  REQUIRE(f.undo.undo() && f.mixer.projectSettings() == initial);
  REQUIRE(f.undo.redo() && f.mixer.projectSettings() == edited);

  using Action = fiddle::SetMixerControlsAction;
  const auto beforeA = Action::Values::of(*f.mixer.getStrip(a));
  const auto beforeB = Action::Values::of(*f.mixer.getStrip(b));
  auto afterA = beforeA, afterB = beforeB;
  afterA.muted = true;
  afterB.gainDb = 3;
  f.undo.clear();
  REQUIRE(f.undo.perform(std::make_unique<Action>(f.mixer,
      std::vector<Action::Change>{{a, beforeA, afterA}, {b, beforeB, afterB}}, "Mute layer")));
  REQUIRE(f.mixer.getStrip(a)->isMuted() && f.mixer.getStrip(b)->gainDb() == 3);
  REQUIRE(f.undo.undo());
  REQUIRE(Action::Values::of(*f.mixer.getStrip(a)) == beforeA);
  REQUIRE(Action::Values::of(*f.mixer.getStrip(b)) == beforeB);
  REQUIRE(!f.undo.canUndo());
  REQUIRE(f.undo.redo());

  // A missing target rejects the complete edit, preserving model and history.
  REQUIRE(!f.undo.perform(std::make_unique<Action>(f.mixer,
      std::vector<Action::Change>{{a, afterA, beforeA}, {"missing", beforeB, afterB}}, "Invalid batch")));
  REQUIRE(f.mixer.getStrip(a)->isMuted());
  REQUIRE(f.undo.undo());

  // Identically named gain edits for different target sets must not merge.
  f.undo.clear();
  afterA = beforeA; afterA.gainDb = -2;
  afterB = beforeB; afterB.gainDb = -4;
  f.undo.perform(std::make_unique<Action>(f.mixer,
      std::vector<Action::Change>{{a, beforeA, afterA}}, "Adjust layer gains", true));
  f.undo.perform(std::make_unique<Action>(f.mixer,
      std::vector<Action::Change>{{b, beforeB, afterB}}, "Adjust layer gains", true));
  REQUIRE(f.undo.undo() && f.mixer.getStrip(b)->gainDb() == beforeB.gainDb);
  REQUIRE(f.mixer.getStrip(a)->gainDb() == -2);
  REQUIRE(f.undo.undo() && f.mixer.getStrip(a)->gainDb() == beforeA.gainDb);

  // A compound command rolls back earlier children if a later child rejects.
  std::vector<std::unique_ptr<fiddle::UndoableAction>> children;
  children.push_back(std::make_unique<Action>(f.mixer,
      std::vector<Action::Change>{{a, beforeA, afterA}}, "First child"));
  children.push_back(std::make_unique<Action>(f.mixer,
      std::vector<Action::Change>{{"missing", beforeB, afterB}}, "Rejected child"));
  REQUIRE(!f.undo.perform(std::make_unique<fiddle::CompoundAction>("Rejected compound", std::move(children))));
  REQUIRE(Action::Values::of(*f.mixer.getStrip(a)) == beforeA);
  REQUIRE(!f.undo.canUndo() && f.undo.canRedo());
}

void testPersistentChairTargetAndBlendUndo() {
  MixerFixture f;
  const auto a = f.instrument(0.1f, 1), b = f.instrument(0.2f, 2);
  auto *sa = f.mixer.getStrip(a), *sb = f.mixer.getStrip(b);
  sa->chairId = sb->chairId = "chair-a";
  sa->setGainDb(-6); sb->setGainDb(-9);
  f.mixer.setProjectSettings({1000, {"chair-a"}});
  f.mixer.initialiseLegacyChairLevels();
  const auto initial = f.mixer.projectSettings();
  REQUIRE(initial.chairLevels.count("chair-a"));
  const auto &level = initial.chairLevels.at("chair-a");
  REQUIRE(std::abs(level.targetDb - 10 * std::log10(std::pow(10., -0.6) + std::pow(10., -0.9))) < 1e-6);
  sa->setGainDb(3); sb->setGainDb(-120);
  f.mixer.initialiseLegacyChairLevels();
  REQUIRE(f.mixer.projectSettings() == initial); // Never recapture an existing target.
  using Action = fiddle::SetMixerControlsAction;
  const auto beforeA = Action::Values::of(*sa), beforeB = Action::Values::of(*sb);
  auto nextA = beforeA, nextB = beforeB;
  nextA.gainDb = -6; nextB.gainDb = -9;
  auto changed = initial;
  changed.chairLevels["chair-a"].targetDb = -4;
  changed.chairLevels["chair-a"].weights = {{a.toStdString(), 0.75}, {b.toStdString(), 0.25}};
  f.undo.clear();
  f.undo.beginGesture();
  REQUIRE(f.undo.perform(std::make_unique<Action>(f.mixer,
      std::vector<Action::Change>{{a, beforeA, nextA}, {b, beforeB, nextB}},
      "Adjust layer gains", true, changed)));
  auto last = changed;
  last.chairLevels["chair-a"].targetDb = -7;
  auto lastA = nextA; lastA.gainDb = -9;
  auto lastB = nextB; lastB.gainDb = -12;
  REQUIRE(f.undo.perform(std::make_unique<Action>(f.mixer,
      std::vector<Action::Change>{{a, nextA, lastA}, {b, nextB, lastB}},
      "Adjust layer gains", true, last)));
  f.undo.endGesture();
  REQUIRE(f.mixer.projectSettings() == last);
  REQUIRE(fiddle::ProjectSettings::deserialize(last.serialize()) == last);
  REQUIRE(f.undo.undo() && !f.undo.canUndo());
  REQUIRE(f.mixer.projectSettings() == initial);
  REQUIRE(Action::Values::of(*sa) == beforeA && Action::Values::of(*sb) == beforeB);
  REQUIRE(f.undo.redo() && f.mixer.projectSettings() == last);
  REQUIRE(Action::Values::of(*sa) == lastA && Action::Values::of(*sb) == lastB);
  // A target-only edit (all layers muted, for example) remains undoable.
  REQUIRE(f.undo.perform(std::make_unique<Action>(f.mixer, std::vector<Action::Change>{},
      "Adjust layer gains", true, changed)));
  REQUIRE(f.undo.undo() && f.mixer.projectSettings() == last);
  REQUIRE(!f.undo.perform(std::make_unique<Action>(f.mixer,
      std::vector<Action::Change>{{"missing", beforeA, nextA}}, "Rejected", false, changed)));
  REQUIRE(f.mixer.projectSettings() == last);
}

void testHistoricalMixerSaveForkSurvivesReopen() {
  using Kind = fiddle::versioning::ProjectSaveResult::Kind;
  Sandbox sandbox;
  const auto databaseFile = sandbox.directory.getChildFile("fork.sqlite");
  fiddle::versioning::ProjectSaveResult a, b, fork, continued;
  std::string main;
  {
    fiddle::FiddleDatabase db;
    REQUIRE(db.open(databaseFile));
    fiddle::versioning::VersionStore versions(*db.getVersionStorage());
    const auto root = versions.initializeEmpty();
    main = versions.getVersion(root)->branchId;
    MixerFixture f;
    const auto strip = f.instrument(0.1f, 1);
    REQUIRE(f.commands.addGroupBus("Strings", {strip}));
    addEffect(f.mixer.getAllGroupBuses().front()->audioEngine(), "double", 2.0f);
    fiddle::StateManager state;
    state.setVersionStore(&versions);
    state.initialize(sandbox.directory.getChildFile("state.bin"));
    a = state.saveCurrentState(f.mixer, main, root);
    REQUIRE(a.kind == Kind::Committed);
    f.mixer.getStrip(strip)->setGainDb(-3.0f);
    b = state.saveCurrentState(f.mixer, main, a.versionId);
    REQUIRE(b.kind == Kind::Committed);

    // Put the live mixer back at A. A dirty hint following edit/undo must not
    // create a branch when the actual captured state equals A.
    f.mixer.getStrip(strip)->setGainDb(0.0f);
    state.markDirty();
    const auto unchanged = state.saveCurrentState(f.mixer, main, a.versionId);
    REQUIRE(unchanged.kind == Kind::Unchanged);
    REQUIRE(unchanged.versionId == a.versionId);
    REQUIRE(versions.getBranchHead(main) == b.versionId);

    f.mixer.getStrip(strip)->setGainDb(-6.0f);
    fork = state.saveCurrentState(f.mixer, main, a.versionId);
    REQUIRE(fork.kind == Kind::Branched);
    REQUIRE(versions.getVersion(fork.versionId)->parentId == a.versionId);
    REQUIRE(versions.getBranchHead(main) == b.versionId);
    REQUIRE(state.saveCurrentState(f.mixer, fork.branchId, fork.versionId).kind == Kind::Unchanged);
    f.mixer.getStrip(strip)->setMuted(true);
    continued = state.saveCurrentState(f.mixer, fork.branchId, fork.versionId);
    REQUIRE(continued.kind == Kind::Committed);
    REQUIRE(continued.branchId == fork.branchId);
    state.setCurrentBranchId(continued.branchId);
    state.setConfigName(juce::String(continued.branchName));
    const auto blob = state.buildStateBlob(f.mixer);
    state.publishBlob(blob);
    const auto decoded = fiddle::StateManager::deserializeBlob(blob.getData(), blob.getSize());
    REQUIRE(decoded && decoded->ancestorHashes.back() == continued.versionId);
    REQUIRE(decoded->stateHash == versions.getVersion(continued.versionId)->stateHash);
  }
  {
    fiddle::FiddleDatabase db;
    REQUIRE(db.open(databaseFile));
    fiddle::versioning::VersionStore versions(*db.getVersionStorage());
    REQUIRE(versions.getBranchHead(main) == b.versionId);
    REQUIRE(versions.getBranchHead(fork.branchId) == continued.versionId);
    const auto restoredA = versions.resolveProjectRestoreTarget(
        continued.branchId, continued.versionId, "");
    const auto restoredB = versions.resolveProjectRestoreTarget(main, b.versionId, "");
    REQUIRE(restoredA && restoredA->versionId == continued.versionId);
    REQUIRE(restoredB && restoredB->versionId == b.versionId);
    REQUIRE(versions.getVersion(fork.versionId)->parentId == a.versionId);
    const auto saved = versions.getState(versions.getVersion(continued.versionId)->stateHash);
    REQUIRE(saved && saved->globalState.groupBuses.size() == 1);
    const auto strip = versions.getStripBlob(saved->stripHashes.front());
    REQUIRE(strip && strip->muted && strip->gainDb == -6.0f);
    REQUIRE(strip->directOutputBusId == saved->globalState.groupBuses.front().id);
  }
}

std::vector<float> renderPassage(MixerFixture &f) {
  for (int channel = 1; channel <= 3; ++channel)
    f.noteOn(channel);
  std::vector<float> samples;
  for (int block = 0; block < 8; ++block) {
    const auto audio = f.render();
    for (int channel = 0; channel < 2; ++channel)
      samples.insert(samples.end(), audio.getReadPointer(channel),
                     audio.getReadPointer(channel) + audio.getNumSamples());
  }
  return samples;
}

void requireSameAudio(const std::vector<float> &a, const std::vector<float> &b) {
  REQUIRE(a.size() == b.size());
  for (size_t i = 0; i < a.size(); ++i)
    REQUIRE(std::abs(a[i] - b[i]) < 0.00001f);
}

fiddle::ProjectRestoreService::Callbacks restoreCallbacks(int &finished) {
  fiddle::ProjectRestoreService::Callbacks callbacks;
  callbacks.findInstrument = [](int uid) -> std::optional<juce::PluginDescription> {
    return uid == 101 ? std::optional{description(true)} : std::nullopt;
  };
  callbacks.finished = [&finished] { ++finished; };
  return callbacks;
}

void testRestoreRecreatesAudioAfterDatabaseReopen() {
  Sandbox sandbox;
  const auto file = sandbox.directory.getChildFile("restore.sqlite");
  std::string version, branch, busId;
  std::vector<juce::String> ids;
  std::vector<float> expected;
  {
    fiddle::FiddleDatabase db;
    REQUIRE(db.open(file));
    auto *repository = db.getLibraryRoutingRepository();
    fiddle::versioning::VersionStore versions(*db.getVersionStorage());
    const auto root = versions.initializeEmpty();
    branch = versions.getVersion(root)->branchId;
    MixerFixture f;
    for (int i = 1; i <= 3; ++i) {
      ids.push_back(f.instrument(0.1f * i, i));
      fiddle::ChairRow chair;
      chair.id = "chair-" + std::to_string(i);
      chair.instrumentEntityId = "test.violin";
      chair.name = "Violin " + std::to_string(i);
      chair.family = "strings";
      chair.ordinal = i;
      chair.displayOrder = i;
      chair.flatIndex = i;
      REQUIRE(repository->upsertChair(chair));
      fiddle::LayerRow layer;
      layer.id = ids.back().toStdString();
      layer.chairId = chair.id;
      layer.patchId = "deleted-catalog-patch";
      layer.patchName = "Historical violin";
      layer.libraryName = "Saved library";
      layer.sourcePatchRevision = 4;
      REQUIRE(repository->upsertLayer(layer));
      auto *strip = f.mixer.getStrip(ids.back());
      strip->chairId = chair.id;
      strip->patchId = layer.patchId;
      strip->layerName = layer.patchName;
      strip->library = layer.libraryName;
      strip->family = chair.family;
    }
    REQUIRE(f.commands.addGroupBus("Strings", {ids[0], ids[1]}));
    auto *bus = f.mixer.getAllGroupBuses().front();
    busId = bus->id.toStdString();
    bus->setGainDb(-3.0f);
    bus->audioEngine().setBalance(0.375f);
    f.mixer.getStrip(ids[0])->audioEngine().setBalance(-0.5f);
    addEffect(bus->audioEngine(), "bus-pre", 2.0f);
    const auto returnId = f.mixer.addGroupBus("Shared return");
    addEffect(f.mixer.getGroupBus(returnId)->audioEngine(), "return-fx", 0.25f);
    REQUIRE(f.mixer.setStripSends(ids[0], {{"saved-send", returnId, -7.5f, true, true, true}}));
    REQUIRE(f.mixer.setStripSends(ids[1], {{"disabled-send", returnId, -18, false}}));
    addEffect(bus->audioEngine(), "bus-post", 0.75f, 0, fiddle::StripInsertPosition::postFader);
    addEffect(f.mixer.getStrip(ids[0])->audioEngine(), "strip-pre", 0.5f);
    addEffect(f.mixer.getStrip(ids[0])->audioEngine(), "strip-bypassed", 4.0f,
               0, fiddle::StripInsertPosition::postFader);
    REQUIRE(f.mixer.getStrip(ids[0])->audioEngine().setBypassed("strip-bypassed", true));
    f.mixer.getStrip(ids[1])->setGainDb(-6.0f);
    f.mixer.getStrip(ids[2])->setMuted(true);
    // A chair bus with its own fader and effect is saved and restored too.
    auto *chairBus = f.mixer.chairBusFor(ids[2]);
    chairBus->setGainDb(-4.0f);
    addEffect(chairBus->audioEngine(), "chair-fx", 0.5f);
    fiddle::MasterInsertSnapshot master;
    master.slotId = "master-effect";
    master.description = description(false);
    REQUIRE(f.mixer.masterAudio().insertProcessor(
        master, 0, std::make_unique<SignalProcessor>(false, 0.5f)));
    f.mixer.masterAudio().setGainDb(-2.0f);
    expected = renderPassage(f);
    REQUIRE(*std::max_element(expected.begin(), expected.end()) > 0.01f);
    for (auto *strip : f.mixer.getAllStrips())
      strip->refreshPluginStateCache();
    fiddle::StateManager state;
    state.setVersionStore(&versions);
    state.setRoutingRepository(repository);
    f.mixer.setProjectSettings({825, {"historical-chair"}});
    version = state.commitCurrentState(f.mixer, branch);
  }
  {
    // Fresh mixer, processors and SQLite connection; no source instances survive.
    fiddle::FiddleDatabase db;
    REQUIRE(db.open(file));
    fiddle::versioning::VersionStore versions(*db.getVersionStorage());
    const auto saved = versions.getState(versions.getVersion(version)->stateHash);
    REQUIRE(saved && saved->routingState.schemaVersion == 2);
    MixerFixture f;
    auto format = std::make_unique<TestPluginFormat>();
    auto *factory = format.get();
    f.mixer.getFormatManager().addFormat(std::move(format));
    int finished = 0;
    fiddle::ProjectRestoreService restore(f.mixer, versions,
        db.getLibraryRoutingRepository(), restoreCallbacks(finished));
    const auto result = restore.restore(*saved);
    REQUIRE(result.accepted && result.restoredTopology);
    REQUIRE(restore.isLoading());
    REQUIRE(finished == 0);
    pumpUntil([&] { return !restore.isLoading(); });
    REQUIRE(finished == 1);
    REQUIRE(f.mixer.size() == 3);
    const fiddle::ProjectSettings expectedSettings{825, {"historical-chair"}};
    REQUIRE(f.mixer.projectSettings() == expectedSettings);
    REQUIRE(f.mixer.stripOutputBusId(ids[0]).toStdString() == busId);
    REQUIRE(f.mixer.stripSends(ids[0]).size() == 1);
    REQUIRE(f.mixer.stripSends(ids[0]).front().id == "saved-send");
    REQUIRE(f.mixer.stripSends(ids[0]).front().showOnStrip);
    REQUIRE(f.mixer.stripSends(ids[0]).front().preFader);
    REQUIRE(!f.mixer.stripSends(ids[1]).front().preFader);
    REQUIRE(!f.mixer.stripSends(ids[1]).front().showOnStrip);
    REQUIRE(f.mixer.stripSends(ids[0]).front().gainDb == -7.5f);
    REQUIRE(f.mixer.getStrip(ids[0])->audioEngine().balance() == -0.5f);
    REQUIRE(f.mixer.getGroupBus(busId)->audioEngine().balance() == 0.375f);
    REQUIRE(!f.mixer.stripSends(ids[1]).front().enabled);
    REQUIRE(f.mixer.getStrip(ids[0])->layerName == "Historical violin");
    REQUIRE(f.mixer.getStrip(ids[0])->library == "Saved library");
    REQUIRE(f.mixer.getStrip(ids[0])->missingPatchReference);
    REQUIRE(f.mixer.getStrip(ids[2])->realtimeState().muted);
    REQUIRE(saved->globalState.chairBuses.size() == 3);
    REQUIRE(f.mixer.chairBusFor(ids[2])->gainDb() == -4.0f);
    REQUIRE(f.mixer.chairBusFor(ids[2])->audioEngine().snapshot("chair-fx").has_value());
    for (const auto &hash : saved->stripHashes) // Layers no longer carry routing.
      REQUIRE(versions.getStripBlob(hash)->directOutputBusId.empty() &&
              versions.getStripBlob(hash)->sendsJson.empty());
    REQUIRE(db.getLibraryRoutingRepository()->getLayer(ids[0].toStdString())->sourcePatchRevision == 4);
    requireSameAudio(expected, renderPassage(f));
    fiddle::StateManager state;
    state.setVersionStore(&versions);
    state.setRoutingRepository(db.getLibraryRoutingRepository());
    for (auto *strip : f.mixer.getAllStrips())
      strip->refreshPluginStateCache();
    REQUIRE(state.saveCurrentState(f.mixer, branch, version).kind ==
            fiddle::versioning::ProjectSaveResult::Kind::Unchanged);

    auto invalid = *saved;
    invalid.routingState.layers.front().stripHash = "missing-blob";
    REQUIRE(!restore.restore(invalid).accepted);
    invalid = *saved;
    invalid.routingState.layers.front().chairId = "missing-chair";
    REQUIRE(!restore.restore(invalid).accepted);
    REQUIRE(f.mixer.size() == 3 && finished == 1);
    REQUIRE(db.getLibraryRoutingRepository()->listLayers().size() == 3);

    // Invalid send state must be rejected before touching live topology.
    for (const auto &sendJson : {juce::String("not JSON"),
          juce::String(R"([{"id":"bad","busId":"missing","gainDb":0,"enabled":true}])")}) {
      auto bad = *saved;
      auto blob = *versions.getStripBlob(bad.routingState.layers.front().stripHash);
      blob.sendsJson = sendJson.toStdString();
      const auto hash = blob.computeHash();
      versions.getStorage().putStripBlob(hash, blob);
      bad.routingState.layers.front().stripHash = hash;
      REQUIRE(!restore.restore(bad).accepted);
      REQUIRE(f.mixer.stripSends(ids[0]).front().id == "saved-send");
      REQUIRE(f.mixer.size() == 3 && finished == 1);
    }

    // Reuse stable layer IDs in overlapping restores, with different state.
    // Clear live plug-ins first so both restores must asynchronously instantiate
    // plug-ins; deliver the newer loads first, then obsolete callbacks from the old one.
    f.mixer.clear();
    f.mixer.masterAudio().clear(false);
    factory->defer = true;
    REQUIRE(restore.restore(*saved).accepted);
    // 7 FX inserts + 1st paced instrument load are in flight (2 more instruments queued).
    pumpUntil([&] { return factory->pending.size() == 8; });
    auto newer = *saved;
    const auto oldHash = newer.routingState.layers.front().stripHash;
    auto changed = *versions.getStripBlob(oldHash);
    const float louder = 0.4f;
    changed.pluginState.resize(sizeof(louder));
    std::memcpy(changed.pluginState.data(), &louder, sizeof(louder));
    const auto newHash = changed.computeHash();
    versions.getStorage().putStripBlob(newHash, changed);
    newer.routingState.layers.front().stripHash = newHash;
    std::replace(newer.stripHashes.begin(), newer.stripHashes.end(), oldHash, newHash);
    REQUIRE(restore.restore(newer).accepted);
    pumpUntil([&] { return factory->pending.size() == 16; });
    factory->defer = false;
    std::reverse(factory->pending.begin(), factory->pending.end());
    factory->completeAll();
    pumpUntil([&] { return !restore.isLoading(); });
    REQUIRE(finished == 2);
    REQUIRE(f.mixer.getStrip(ids[0])->cachedPluginState() ==
            juce::MemoryBlock(&louder, sizeof(louder)));

    // A version saved before chair buses kept routing on each layer. Put two
    // layers on one chair with different outputs and sends: they now share
    // one chair bus, and the chair is reported for checking.
    factory->defer = false;
    auto old = *saved;
    old.globalState.chairBuses.clear();
    auto &layers = old.routingState.layers;
    layers[1].chairId = layers[0].chairId;
    layers[1].position = 1;
    std::string returnBusId;
    for (const auto &saved : old.globalState.groupBuses)
      if (saved.name == "Shared return") returnBusId = saved.id;
    auto firstBlob = *versions.getStripBlob(layers[0].stripHash);
    auto secondBlob = *versions.getStripBlob(layers[1].stripHash);
    firstBlob.directOutputBusId = busId;
    firstBlob.sendsJson = R"([{"id":"old-send","busId":")" + returnBusId +
                          R"(","gainDb":-6,"enabled":true}])";
    secondBlob.directOutputBusId.clear();
    secondBlob.sendsJson.clear();
    for (auto [layer, blob] : {std::pair{&layers[0], &firstBlob}, std::pair{&layers[1], &secondBlob}}) {
      const auto hash = blob->computeHash();
      versions.getStorage().putStripBlob(hash, *blob);
      layer->stripHash = hash;
    }
    std::string chairName;
    for (const auto &chair : old.routingState.chairs)
      if (chair.id == layers[0].chairId) chairName = chair.name;
    const auto migrated = restore.restore(old);
    REQUIRE(migrated.accepted);
    pumpUntil([&] { return !restore.isLoading(); });
    REQUIRE(migrated.inexactChairRouting == std::vector<std::string>{chairName});
    REQUIRE(f.mixer.chairBusFor(ids[0]) == f.mixer.chairBusFor(ids[1]));
    REQUIRE(f.mixer.stripOutputBusId(ids[1]).isEmpty()); // A tie goes to Master.
    REQUIRE(f.mixer.stripSends(ids[1]).size() == 1 &&
            f.mixer.stripSends(ids[1]).front().id == "old-send");
    REQUIRE(f.mixer.chairBusFor(ids[2])->gainDb() == 0.0f); // Default chair bus.

    // Startup: the layers come back from the session database, without buses.
    // The buses and chair routing come from the version Fiddle starts on.
    MixerFixture g;
    auto startupFormat = std::make_unique<TestPluginFormat>();
    g.mixer.getFormatManager().addFormat(std::move(startupFormat));
    for (int i = 0; i < 3; ++i) {
      auto *strip = g.mixer.getStrip(g.instrument(0.1f * (i + 1), i + 1));
      strip->id = ids[static_cast<size_t>(i)];
      for (const auto &layer : saved->routingState.layers)
        if (layer.id == strip->id.toStdString())
          strip->chairId = layer.chairId;
    }
    REQUIRE(g.mixer.getAllGroupBuses().empty());
    int startupFinished = 0;
    fiddle::ProjectRestoreService startup(g.mixer, versions, nullptr,
                                          restoreCallbacks(startupFinished));
    const auto busRouting = startup.restoreBusRouting(*saved);
    REQUIRE(busRouting.accepted && busRouting.inexactChairRouting.empty());
    pumpUntil([&] { return !startup.isLoading(); });
    REQUIRE(startupFinished == 1);
    REQUIRE(g.mixer.getAllGroupBuses().size() == 2);
    REQUIRE(g.mixer.getGroupBus(busId)->gainDb() == -3.0f);
    REQUIRE(g.mixer.getGroupBus(busId)->audioEngine().balance() == 0.375f);
    REQUIRE(g.mixer.getGroupBus(busId)->audioEngine().snapshot("bus-post").has_value());
    REQUIRE(g.mixer.stripOutputBusId(ids[0]).toStdString() == busId);
    REQUIRE(g.mixer.stripSends(ids[0]).size() == 1 &&
            g.mixer.stripSends(ids[0]).front().id == "saved-send");
    REQUIRE(g.mixer.chairBusFor(ids[2])->gainDb() == -4.0f);
    REQUIRE(g.mixer.chairBusFor(ids[2])->audioEngine().snapshot("chair-fx").has_value());
    REQUIRE(g.mixer.size() == 3); // Layers are left alone.

    // Starting on a version saved before chair buses moves its layer routing
    // to their chair buses, and replaces the buses rather than adding more.
    const auto startupMigrated = startup.restoreBusRouting(old);
    REQUIRE(startupMigrated.accepted);
    pumpUntil([&] { return !startup.isLoading(); });
    REQUIRE(g.mixer.getAllGroupBuses().size() == 2);
    REQUIRE(g.mixer.stripOutputBusId(ids[0]).toStdString() == busId);
    REQUIRE(g.mixer.stripSends(ids[0]).size() == 1 &&
            g.mixer.stripSends(ids[0]).front().id == "old-send");

    auto broken = *saved;
    broken.globalState.chairBuses.front().directOutputBusId = "missing-bus";
    REQUIRE(!startup.restoreBusRouting(broken).accepted);
    REQUIRE(g.mixer.getAllGroupBuses().size() == 2); // Rejected before any change.
  }
}

// A version saved before chairs existed restores as chairs and layers in
// generated libraries (LegacyStripConversion.h), and still sounds the same.
void testRestoreConvertsVersionsSavedBeforeChairs() {
  Sandbox sandbox;
  fiddle::FiddleDatabase db;
  REQUIRE(db.open(sandbox.directory.getChildFile("legacy.sqlite")));
  auto *repository = db.getLibraryRoutingRepository();
  fiddle::versioning::VersionStore versions(*db.getVersionStorage());
  const auto root = versions.initializeEmpty();
  const auto branch = versions.getVersion(root)->branchId;
  fiddle::versioning::FiddleState saved;
  std::vector<float> expected;
  {
    MixerFixture source;
    const auto first = source.instrument(0.1f, 1);
    const auto second = source.instrument(0.2f, 2);
    const auto third = source.instrument(0.3f, 3);
    source.mixer.getStrip(first)->library = "Elite";
    source.mixer.getStrip(second)->library = "Elite";
    source.mixer.getStrip(second)->setGainDb(-6.0f);
    source.mixer.getStrip(third)->family = "brass";
    expected = renderPassage(source);
    for (auto *strip : source.mixer.getAllStrips())
      strip->refreshPluginStateCache();
    fiddle::StateManager state; // no routing repository: strips are saved free-standing
    state.setVersionStore(&versions);
    const auto version = state.commitCurrentState(source.mixer, branch);
    saved = *versions.getState(versions.getVersion(version)->stateHash);
  }
  REQUIRE(saved.routingState.schemaVersion == 0 && saved.stripHashes.size() == 3);

  // The current project has a chair on input 2; the restored chair there copies it.
  fiddle::ChairRow cello;
  cello.id = "live-cello";
  cello.instrumentEntityId = "test.cello";
  cello.name = "Cello 1";
  cello.family = "strings";
  cello.flatIndex = 2;
  REQUIRE(repository->upsertChair(cello));

  MixerFixture f;
  f.mixer.getFormatManager().addFormat(std::make_unique<TestPluginFormat>());
  int finished = 0;
  fiddle::ProjectRestoreService restore(f.mixer, versions, repository, restoreCallbacks(finished));
  const auto result = restore.restore(saved);
  REQUIRE(result.accepted && result.restoredTopology);
  REQUIRE(result.generatedLibraries.size() == 2);
  pumpUntil([&] { return !restore.isLoading(); });
  REQUIRE(finished == 1);

  REQUIRE(f.mixer.size() == 3);
  REQUIRE(repository->listChairs().size() == 3);
  const auto elite = fiddle::restoredLibraryId("Elite");
  for (auto *strip : f.mixer.getAllStrips()) {
    REQUIRE(!strip->chairId.isEmpty());
    REQUIRE(!strip->missingPatchReference);
    const auto patch = repository->getPatch(strip->patchId.toStdString());
    REQUIRE(patch.has_value());
    REQUIRE(repository->getLayer(strip->id.toStdString()).has_value());
    const auto input = strip->realtimeState();
    if (input.inputChannel == 3) {
      REQUIRE(strip->libraryId.toStdString() == fiddle::restoredLibraryId(""));
      REQUIRE(strip->library == "Unfiled (restored)");
    } else {
      REQUIRE(strip->libraryId.toStdString() == elite);
      REQUIRE(strip->library == "Elite (restored)");
    }
    if (input.inputChannel == 2)
      REQUIRE(strip->instrumentEntityId == "test.cello");
  }
  REQUIRE(!repository->listPatches(elite).empty());
  requireSameAudio(expected, renderPassage(f));

  // Restoring it again reuses the generated libraries.
  REQUIRE(restore.restore(saved).accepted);
  pumpUntil([&] { return !restore.isLoading(); });
  int restoredLibraries = 0;
  for (const auto &library : db.listLibraries())
    restoredLibraries += library.name.endsWith(" (restored)") ? 1 : 0;
  REQUIRE(restoredLibraries == 2);
  REQUIRE(repository->listChairs().size() == 3);
  requireSameAudio(expected, renderPassage(f));
}

void testMissingPluginsAndSupersededRestore() {
  Sandbox sandbox;
  fiddle::FiddleDatabase db;
  REQUIRE(db.open(sandbox.directory.getChildFile("missing.sqlite")));
  fiddle::versioning::VersionStore versions(*db.getVersionStorage());
  const auto root = versions.initializeEmpty();
  const auto branch = versions.getVersion(root)->branchId;
  fiddle::versioning::FiddleState saved;
  std::vector<float> expected;
  {
    MixerFixture source;
    const auto id = source.instrument(0.1f, 1);
    addEffect(source.mixer.getStrip(id)->audioEngine(), "effect", 2.0f);
    const auto aux = source.mixer.addGroupBus("Missing return effect");
    addEffect(source.mixer.getGroupBus(aux)->audioEngine(), "return-effect", 0.5f);
    REQUIRE(source.mixer.setStripSends(id, {{"send", aux, 0, true}}));
    expected = renderPassage(source);
    source.mixer.getStrip(id)->refreshPluginStateCache();
    fiddle::StateManager state;
    state.setVersionStore(&versions);
    const auto version = state.commitCurrentState(source.mixer, branch);
    saved = *versions.getState(versions.getVersion(version)->stateHash);
  }
  MixerFixture f;
  auto format = std::make_unique<TestPluginFormat>();
  auto *factory = format.get();
  factory->missingInstruments = true;
  factory->missingEffects = true;
  f.mixer.getFormatManager().addFormat(std::move(format));
  int finished = 0;
  fiddle::ProjectRestoreService restore(f.mixer, versions, nullptr, restoreCallbacks(finished));
  REQUIRE(restore.restore(saved).accepted);
  pumpUntil([&] { return finished == 1; });
  auto *strip = f.mixer.getAllStrips().front();
  REQUIRE(strip->pluginStatus() == fiddle::HostedPluginStatus::missing);
  REQUIRE(f.mixer.stripSends(strip->id).size() == 1 && f.mixer.stripSends(strip->id).front().id == "send");
  REQUIRE(f.mixer.getAllGroupBuses().front()->audioEngine().snapshot("return-effect").has_value());
  const auto blob = versions.getStripBlob(saved.stripHashes.front());
  REQUIRE(strip->cachedPluginState() == juce::MemoryBlock(blob->pluginState.data(), blob->pluginState.size()));
  const auto rack = fiddle::deserializeStripAudioSnapshot(blob->audioInsertState.data(), blob->audioInsertState.size());
  REQUIRE(strip->audioEngine().snapshot("effect")->pluginState == rack.preFaderInserts.front().pluginState);
  for (const float sample : renderPassage(f))
    REQUIRE(sample == 0.0f);

  factory->missingInstruments = false;
  REQUIRE(restore.restore(saved).accepted);
  pumpUntil([&] { return finished == 2; });
  // Missing effect is retained as pass-through, not a dead audio path.
  for (const float sample : renderPassage(f))
    REQUIRE(std::abs(sample - 0.2f) < 0.00001f);

  factory->missingEffects = false;
  // Clear live plug-ins so all 3 (1 instrument + 2 effects) must load asynchronously.
  f.mixer.clear();
  factory->defer = true;
  REQUIRE(restore.restore(saved).accepted);
  pumpUntil([&] { return factory->pending.size() == 3; });
  // Replace a project before its asynchronous instrument/effect creation completes.
  REQUIRE(restore.restore(saved).accepted);
  pumpUntil([&] { return factory->pending.size() == 6; });
  factory->completeAll();
  pumpUntil([&] { return !restore.isLoading(); });
  REQUIRE(finished == 3); // Superseded restore must not publish/persist.
  requireSameAudio(expected, renderPassage(f));

  f.mixer.clear();
  REQUIRE(restore.restore(saved).accepted);
  pumpUntil([&] { return factory->pending.size() == 3; });
  // Removing a loading strip discards its instrument callback. The completion
  // barrier must still release once JUCE disposes of that cancelled request.
  f.mixer.clear();
  factory->completeAll();
  pumpUntil([&] { return !restore.isLoading(); });
  REQUIRE(finished == 4 && f.mixer.size() == 0);

  {
    fiddle::ProjectRestoreService abandoned(f.mixer, versions, nullptr, restoreCallbacks(finished));
    REQUIRE(abandoned.restore(saved).accepted);
    pumpUntil([&] { return factory->pending.size() == 3; });
  }
  factory->completeAll();
  juce::MessageManager::getInstance()->runDispatchLoopUntil(20);
  REQUIRE(finished == 4);
}

void testCancelledStateRebuildRetainsPublishedBlob() {
  Sandbox sandbox;
  const auto file = sandbox.directory.getChildFile("state.bin");
  fiddle::StateManager state;
  state.initialize(file);
  const juce::MemoryBlock original("saved-project", 13);
  state.publishBlob(original);
  fiddle::StateSharedMemory host(false, file);
  bool called = false;
  state.scheduleRebuild([&] { called = true; return juce::MemoryBlock{}; });
  pumpUntil([&] { return called; });
  REQUIRE(host.pullState() == original);
  const juce::MemoryBlock replacement("next-project", 12);
  state.scheduleRebuild([&] { return replacement; });
  pumpUntil([&] { return host.pullState() == replacement; });
}

void testVariableBlockContinuity() {
  for (const bool grouped : {false, true}) {
    MixerFixture f;
    const auto id = f.mixer.addStrip();
    auto *strip = f.mixer.getStrip(id);
    auto instrument = std::make_unique<SignalProcessor>(true, 0.00001f);
    instrument->counting = true;
    auto *counter = instrument.get();
    juce::String error;
    REQUIRE(strip->installInstrumentProcessor(description(true), std::move(instrument), error));
    addEffect(strip->audioEngine(), "delay-strip", 1.0f, 5);
    if (grouped) {
      REQUIRE(f.commands.addGroupBus("Group", {id}));
      addEffect(f.mixer.getAllGroupBuses().front()->audioEngine(), "delay-bus", 1.0f, 7);
    }
    fiddle::MasterInsertSnapshot master;
    master.slotId = "delay-master"; master.description = description(false);
    REQUIRE(f.mixer.masterAudio().insertProcessor(master, 0, std::make_unique<SignalProcessor>(false, 1.0f, 3)));
    const int delay = grouped ? 15 : 8;
    int frames = 0;
    for (int cycle = 0; cycle < 30; ++cycle) {
      for (const int size : {0, 1, 16, 3, 64, 7, 32, 65}) {
        juce::AudioBuffer<float> audio(2, size); audio.clear();
        f.mixer.processBlock(audio, f.now + 1000.0 * frames / f.sampleRate);
        if (size > 64) {
          REQUIRE(audio.getMagnitude(0, size) == 0);
        } else {
          for (int i = 0; i < size; ++i) {
            const auto expected = frames + i < delay ? 0.0f : 0.00001f * (frames + i - delay + 1);
            REQUIRE(std::abs(audio.getSample(0, i) - expected) < 0.000001f);
            REQUIRE(audio.getSample(0, i) == audio.getSample(1, i));
          }
          frames += size;
        }
        REQUIRE(counter->frames == static_cast<uint64_t>(frames));
      }
    }
  }
}

void testVariableBlockMidiTiming() {
  for (const bool grouped : {false, true}) {
    MixerFixture f;
    const auto id = f.instrument(0.1f, 1);
    if (grouped) REQUIRE(f.commands.addGroupBus("Group", {id}));
    f.now = 1000;
    f.noteOn(1, 7.0 * 1000 / f.sampleRate);
    f.mixer.routeNoteEvent(0, 1, juce::MidiMessage::noteOff(1, 60),
                          f.now + 80.0 * 1000 / f.sampleRate);
    int frame = 0, first = -1, last = -1;
    for (const auto count : {3, 0, 16, 1, 64, 7, 32}) {
      juce::AudioBuffer<float> out(2, count); out.clear();
      f.mixer.processBlock(out, f.now + frame * 1000.0 / f.sampleRate);
      for (int i = 0; i < count; ++i) if (out.getSample(0, i) != 0) {
        if (first < 0) first = frame + i;
        last = frame + i;
      }
      frame += count;
    }
    REQUIRE(std::abs(first - 7) <= 1 && std::abs(last - 79) <= 1);
  }
}

void testUndoRetainsInFlightGraph() {
  MixerFixture f;
  const auto id = f.mixer.addStrip();
  auto instrument = std::make_unique<SignalProcessor>(true, 0.1f);
  std::atomic<bool> entered{false}, release{false}, destroyed{false};
  instrument->onProcess = [&] { entered.store(true); while (!release.load()) std::this_thread::yield(); };
  instrument->onDestroy = [&] { destroyed.store(true); };
  juce::String error;
  REQUIRE(f.mixer.getStrip(id)->installInstrumentProcessor(description(true), std::move(instrument), error));
  REQUIRE(f.commands.addGroupBus("Group", {id}));
  const auto busId = f.mixer.getAllGroupBuses().front()->id;
  std::thread audio([&] { f.render(); });
  while (!entered.load()) std::this_thread::yield();
  const auto preparations = SignalProcessor::preparations.size();
  auto strip = f.mixer.removeStripKeepAlive(id);
  auto bus = f.mixer.removeGroupBusKeepAlive(busId);
  f.mixer.insertGroupBusAt(std::move(bus), 0);
  f.mixer.insertStripAt(std::move(strip), 0);
  const bool unchanged = SignalProcessor::preparations.size() == preparations;
  f.undo.perform(std::make_unique<fiddle::RemoveStripAction>(f.mixer, id));
  f.mixer.removeGroupBus(busId);
  f.undo.clear(); // used to delete the strip while the render was inside it
  static_cast<juce::Timer &>(f.mixer).timerCallback();
  const bool retained = !destroyed.load();
  release.store(true); audio.join();
  REQUIRE(unchanged && retained);
  static_cast<juce::Timer &>(f.mixer).timerCallback();
  REQUIRE(destroyed.load());
}

void testConcurrentMidiInspectorChanges() {
  MixerFixture f;
  const auto id = f.instrument(0.1f, 0);
  auto *strip = f.mixer.getStrip(id);
  std::atomic<bool> finished{false};
  std::thread midi([&] {
    for (int i = 0; i < 1000; ++i) {
      fiddle::Note note; note.set_note_number(60); note.set_channel(1); note.set_start_velocity(80);
      f.mixer.routeAnnotatedNoteOn(0, 0, note, 0);
      f.mixer.routeAnnotatedNoteOff(0, 0, note, 0);
      f.mixer.recordIncomingMidi(0, 0, fiddle::CapturedMidiEvent::NoteOn, 60, 80, f.now);
    }
    finished.store(true);
  });
  int snapshots = 0;
  do {
    strip->setExpressionMap(std::make_shared<fiddle::ExpressionMapData>());
    strip->clearAnnotations();
    strip->getAnnotationRecordsAsJson();
    strip->setExpressionMap(nullptr);
    f.mixer.allNotesOff();
    ++snapshots;
  } while (!finished.load());
  midi.join();
  REQUIRE(snapshots > 0);
}

void testParallelPoolCompletesAdmittedBlock() {
  fiddle::ParallelRenderPool pool;
  for (const int workers : {2, 3, 4}) {
    pool.configure(workers, 48000, 256);
    REQUIRE(pool.count() == workers);
    struct Jobs {
      std::array<std::atomic<int>, 39> calls{};
      std::atomic<int> active{0}, peak{0};
      std::atomic<bool> started{false}, bad{false}, controlled{false};
    } jobs;
    std::thread controller([&] {
      while (!jobs.started.load()) std::this_thread::yield();
      fiddle::AudioProcessingGate::Control control;
      for (const auto &calls : jobs.calls)
        if (calls.load() != 1) jobs.bad.store(true);
      if (jobs.active.load() != 0) jobs.bad.store(true);
      jobs.controlled.store(true);
    });
    double totalWork = 0;
    {
      fiddle::AudioProcessingGate::Render owner;
      fiddle::PluginRenderDiagnostics::beginBlock();
      const auto helperWork = pool.process(jobs.calls.size(), &jobs, [](void *context, size_t i) {
        auto &jobs = *static_cast<Jobs *>(context);
        jobs.started.store(true);
        // A pending control request must not cause helper nested Render guards
        // to drop the remainder of this already-admitted block.
        const auto deadline = juce::Time::getMillisecondCounterHiRes() + 3000;
        while (!fiddle::AudioProcessingGate::controlPending() &&
               juce::Time::getMillisecondCounterHiRes() < deadline)
          std::this_thread::yield();
        fiddle::AudioProcessingGate::Render nested;
        if (!nested || jobs.controlled.load() || !fiddle::AudioProcessingGate::controlPending())
          jobs.bad.store(true);
        const auto active = jobs.active.fetch_add(1) + 1;
        auto peak = jobs.peak.load();
        while (active > peak && !jobs.peak.compare_exchange_weak(peak, active)) {}
        juce::Thread::sleep(1);
        jobs.calls[i].fetch_add(1);
        fiddle::PluginRenderDiagnostics::addBlockWork(1.0);
        jobs.active.fetch_sub(1);
      }, owner);
      totalWork = helperWork + fiddle::PluginRenderDiagnostics::blockWorkMs();
    }
    controller.join();
    REQUIRE(!jobs.bad.load());
    REQUIRE(jobs.controlled.load());
    REQUIRE(jobs.peak.load() > 1);
    REQUIRE(totalWork == 39.0);
  }
  pool.configure(1, 44100, 512);
  REQUIRE(pool.count() == 1);
  REQUIRE(fiddle::ParallelRenderPool::validCount(3) == 3);
  REQUIRE(fiddle::ParallelRenderPool::validCount(0) == 1);
  REQUIRE(fiddle::ParallelRenderPool::validCount(1000) ==
          fiddle::ParallelRenderPool::maximumCount());
}

std::vector<float> parallelMixerSamples(int workers, int maximumBlock, double rate) {
  MixerFixture f;
  f.now = 1000;
  f.mixer.prepareToPlay(rate, maximumBlock);
  f.mixer.setRenderWorkerCount(workers);
  REQUIRE(f.mixer.renderWorkerCount() == workers);
  std::vector<juce::String> ids;
  for (int i = 0; i < 12; ++i) {
    const auto id = f.instrument(0.01f * (i + 1), i + 1);
    ids.push_back(id);
    auto *strip = f.mixer.getStrip(id);
    strip->setGainDb(float(-i));
    addEffect(strip->audioEngine(), "pre", 0.75f, i % 3);
    addEffect(strip->audioEngine(), "post", 0.5f, i % 2,
              fiddle::StripInsertPosition::postFader);
  }
  // Missing instruments and shared destinations must remain silent/race-free.
  f.mixer.addStrip();
  const auto bus = f.mixer.addGroupBus("Parallel test");
  for (int i = 0; i < 6; ++i) REQUIRE(f.mixer.setStripDirectOutput(ids[i], bus));
  addEffect(f.mixer.getGroupBus(bus)->audioEngine(), "bus-fx", 0.6f, 7);
  f.mixer.refreshAudioRouting();
  fiddle::MasterInsertSnapshot master;
  master.slotId = "master-fx"; master.description = description(false);
  REQUIRE(f.mixer.masterAudio().insertProcessor(master, 0,
      std::make_unique<SignalProcessor>(false, 0.9f, 3)));
  for (int i = 0; i < 12; ++i) {
    f.noteOn(i + 1, (3 + i * 5) * 1000.0 / rate);
    f.mixer.routeNoteEvent(0, i + 1, juce::MidiMessage::noteOff(1, 60),
                           f.now + 20 * maximumBlock * 1000.0 / rate);
  }
  std::vector<float> result;
  std::shared_ptr<fiddle::MixerStrip> removed;
  int frames = 0;
  for (int step = 0; step < 26; ++step) {
    if (step == 4) f.mixer.setStripMute(ids[0], true);
    if (step == 6) f.mixer.setStripSolo(ids[1], true);
    if (step == 8) { f.mixer.setStripSolo(ids[1], false); f.mixer.setGroupBusSolo(bus, true); }
    if (step == 10) { f.mixer.setGroupBusSolo(bus, false); f.mixer.setGroupBusMute(bus, true); }
    if (step == 12) { f.mixer.setGroupBusMute(bus, false); REQUIRE(f.mixer.setStripDirectOutput(ids[8], bus)); }
    if (step == 14) f.mixer.getStrip(ids[3])->setPluginBypassed(true);
    if (step == 16) removed = f.mixer.removeStripKeepAlive(ids[2]);
    if (step == 18) f.mixer.insertStripAt(removed, 2);
    if (step == 20) f.mixer.setRenderWorkerCount(1);
    if (step == 21) f.mixer.setRenderWorkerCount(workers);
    const int count = step % 5 == 0 ? 1 : maximumBlock;
    juce::AudioBuffer<float> out(2, count);
    out.clear();
    fiddle::PluginRenderDiagnostics::beginBlock();
    f.mixer.processBlock(out, f.now + frames * 1000.0 / rate);
    for (int channel = 0; channel < 2; ++channel)
      result.insert(result.end(), out.getReadPointer(channel), out.getReadPointer(channel) + count);
    frames += count;
  }
  return result;
}

void testParallelMixerEquivalence() {
  for (const int block : {64, 256, 512}) {
    const double rate = block == 64 ? 48000 : 44100;
    const auto serial = parallelMixerSamples(1, block, rate);
    REQUIRE(std::any_of(serial.begin(), serial.end(), [](float x) { return x != 0; }));
    for (const int workers : {2, 3, 4}) {
      const auto parallel = parallelMixerSamples(workers, block, rate);
      REQUIRE(parallel == serial); // Fixed-order reduction is sample-exact.
    }
  }
}

void checkRenderAheadWorkerAndRemapping(int workers, double tailSeconds) {
  Sandbox sandbox;
  MixerFixture f;
  f.instrument(0.1f, 1);
  f.instrument(0.0f, 2); // Exercises the parallel branch without changing output.
  f.mixer.setRenderWorkerCount(workers);
  fiddle::AudioRenderDiagnostics recorder;
  const auto file = sandbox.directory.getChildFile("audio-v2.mmap");
  fiddle::RenderAheadEngine worker(f.mixer, recorder, file);
  worker.setTransportActive(true);
  REQUIRE(worker.start(48000, 512).isEmpty());
  const auto firstId = worker.streamId();
  fiddle::AudioConsumer consumer(file.getFullPathName().toStdString());
  juce::MemoryMappedFile mapping(file, juce::MemoryMappedFile::readWrite);
  auto &ring = *static_cast<fiddle::AudioStreamRing *>(mapping.getData());
  const auto base = fiddle::audioStreamTimeMs();
  // A one-second note deadline is unchanged by a 64-ms audio reserve.
  f.now = base;
  f.noteOn(1, 1000);
  f.mixer.routeNoteEvent(0, 1, juce::MidiMessage::noteOff(1, 60), base + 1200);
  const auto printFile = sandbox.directory.getChildFile("parallel-print.wav");
  REQUIRE(worker.startMixPrint(printFile, tailSeconds).isEmpty());
  REQUIRE(worker.beginMixPrintAt(base + 1000));
  REQUIRE(worker.endMixPrintAt(base + 1200));
  // Recording must keep the renderer awake even with transport inactive,
  // including the silent remainder of the selected tail.
  if (tailSeconds > 0) worker.setTransportActive(false);
  juce::AudioBuffer<float> out(2, 512);
  int firstSound = -1, lastSound = -1;
  for (int frame = 0; frame < 48000 * 3 / 2; frame += 512) {
    const auto deadline = juce::Time::getMillisecondCounterHiRes() + 3000;
    while (ring.writeFrame.load() < ring.readFrame.load() + 512 &&
           juce::Time::getMillisecondCounterHiRes() < deadline)
      juce::Thread::sleep(1);
    REQUIRE(ring.writeFrame.load() >= ring.readFrame.load() + 512);
    // Virtual host time makes timing exact, independent of test-machine speed;
    // the actual production worker still runs and publishes through the mmap.
    REQUIRE(ring.pull(out.getArrayOfWritePointers(), 2, 512, 48000,
                      base + frame * 1000.0 / 48000) == fiddle::AudioStreamRing::PullResult::audio);
    for (int i = 0; i < 512; ++i) {
      if (out.getSample(0, i) != 0) {
        if (firstSound < 0) firstSound = frame + i;
        lastSound = frame + i;
        REQUIRE(std::abs(out.getSample(0, i) - 0.1f) < 0.00001f);
      }
    }
  }
  REQUIRE(std::abs(firstSound - 48000) <= 1);
  REQUIRE(std::abs(lastSound - 57599) <= 1);
  REQUIRE(worker.mixPrintNeedsFinalizing(base + 1500));
  worker.stopMixPrint();
  REQUIRE(static_cast<juce::int64>(worker.mixPrintState()["droppedBlocks"]) == 0);
  juce::AudioFormatManager formats;
  formats.registerBasicFormats();
  std::unique_ptr<juce::AudioFormatReader> reader(formats.createReaderFor(printFile));
  REQUIRE(reader != nullptr);
  REQUIRE(std::abs(reader->lengthInSamples - (9600 + std::llround(tailSeconds * 48000))) <= 1);
  juce::AudioBuffer<float> printed(2, static_cast<int>(reader->lengthInSamples));
  REQUIRE(reader->read(&printed, 0, printed.getNumSamples(), 0, true, true));
  for (int channel = 0; channel < 2; ++channel)
    for (int i = 1; i + 1 < printed.getNumSamples(); ++i) {
      if (std::abs(i - 9600) <= 1) continue; // timestamp-to-sample rounding at note-off
      REQUIRE(std::abs(printed.getSample(channel, i) - (i < 9600 ? 0.1f : 0.0f)) < 0.00001f);
    }
  worker.setTransportActive(true);
  REQUIRE(static_cast<juce::int64>(worker.diagnostics()["controlWaitCount"]) == 0);
  REQUIRE(double(worker.diagnostics()["controlWaitMs"]) == 0.0);
  {
    fiddle::AudioProcessingGate::Control control;
    const auto written = ring.writeFrame.load();
    // Consume queued audio during state work. The worker must not publish a
    // fabricated silent block or advance DSP while its control gate is closed.
    (void)ring.pull(out.getArrayOfWritePointers(), 2, 512, 48000,
                    base + 1500);
    const auto deadline = juce::Time::getMillisecondCounterHiRes() + 3000;
    while (double(worker.diagnostics()["controlWaitMs"]) < 5.0 &&
           juce::Time::getMillisecondCounterHiRes() < deadline)
      juce::Thread::sleep(1);
    REQUIRE(ring.writeFrame.load() == written);
    REQUIRE(static_cast<juce::int64>(worker.diagnostics()["controlWaitCount"]) > 0);
    REQUIRE(double(worker.diagnostics()["controlWaitMs"]) >= 5.0);
  }
  worker.stop();
  REQUIRE(ring.active.load() == 0);
  worker.setTransportActive(false);
  REQUIRE(worker.start(44100, 1024).isEmpty());
  REQUIRE(static_cast<bool>(worker.diagnostics()["idle"]));
  REQUIRE(static_cast<juce::int64>(worker.diagnostics()["controlWaitCount"]) == 0);
  REQUIRE(double(worker.diagnostics()["controlWaitMs"]) == 0.0);
  REQUIRE(worker.streamId() != firstId);
  // Old inode stays valid but inactive; no cursor reset under an old reader.
  REQUIRE(ring.active.load() == 0 && ring.sampleRate == 48000);
  consumer.pullAudio(out.getArrayOfWritePointers(), 2, 512, 44100, worker.streamId());
  REQUIRE(consumer.diagnostics().unavailableFrames == 512);
  consumer.remap();
  consumer.pullAudio(out.getArrayOfWritePointers(), 2, 512, 44100, worker.streamId());
  REQUIRE(consumer.diagnostics().unavailableFrames == 512);
  REQUIRE(out.getMagnitude(0, 512) == 0); // freshly primed generation
  for (int i = 0; i < 10; ++i) {
    const auto deadline = juce::Time::getMillisecondCounterHiRes() + 3000;
    while (static_cast<juce::int64>(worker.diagnostics()["queuedFrames"]) <
               512 &&
           juce::Time::getMillisecondCounterHiRes() < deadline)
      juce::Thread::sleep(1);
    consumer.pullAudio(out.getArrayOfWritePointers(), 2, 512, 44100,
                       worker.streamId());
  }
  const auto idleDeadline = juce::Time::getMillisecondCounterHiRes() + 3000;
  while (static_cast<juce::int64>(worker.diagnostics()["idleBlocks"]) == 0 &&
         juce::Time::getMillisecondCounterHiRes() < idleDeadline)
    juce::Thread::sleep(1);
  REQUIRE(static_cast<juce::int64>(worker.diagnostics()["idleBlocks"]) > 0);
  REQUIRE(static_cast<bool>(worker.diagnostics()["idle"]));
  worker.notePerformanceActivity();
  REQUIRE(!static_cast<bool>(worker.diagnostics()["idle"]));
  worker.stop();
}

void testRenderAheadWorkerAndRemapping() {
  for (int workers : {1, 2, 4})
    for (double tail : {0.0, 0.1}) checkRenderAheadWorkerAndRemapping(workers, tail);
}

void testStemPrintRouting(int workers) {
  Sandbox sandbox;
  MixerFixture f;
  f.mixer.setRenderWorkerCount(workers);
  const auto a = f.instrument(0.2f, 1), b = f.instrument(0.1f, 2);
  REQUIRE(f.commands.addGroupBus("Strings", {a}));
  const auto group = f.mixer.getAllGroupBuses().back()->id;
  REQUIRE(f.commands.addGroupBus("Reverb", {}));
  const auto fx = f.mixer.getAllGroupBuses().back()->id;
  addEffect(f.mixer.getGroupBus(group)->audioEngine(), "group-gain-delay", 0.5f, 7);
  f.mixer.getGroupBus(group)->setGainDb(juce::Decibels::gainToDecibels(0.5f));
  fiddle::AudioSend send;
  send.id = "send"; send.busId = fx; send.gainDb = juce::Decibels::gainToDecibels(0.25f);
  REQUIRE(f.mixer.setStripSends(a, {send}));
  addEffect(f.mixer.getGroupBus(fx)->audioEngine(), "fx-gain-delay", 2.0f, 11);
  fiddle::MasterInsertSnapshot insert;
  insert.slotId = "master-delay"; insert.description = description(false);
  REQUIRE(f.mixer.masterAudio().insertProcessor(insert, 0,
      std::make_unique<SignalProcessor>(false, 0.5f, 13)));
  f.mixer.masterAudio().setGainDb(juce::Decibels::gainToDecibels(0.5f));
  f.mixer.refreshAudioRouting();
  f.now = 1000;
  fiddle::RealtimeMixPrinter printer;
  REQUIRE(printer.startStems(sandbox.directory, f.sampleRate, f.blockSize,
      {{group, "Strings"}, {fx, "Reverb"}}, true, 13).isEmpty());
  const auto files = printer.state()["files"];
  REQUIRE(printer.beginAt(f.now));
  f.noteOn(1, 2.0); f.noteOn(2, 3.0);
  std::vector<float> live;
  for (int block = 0; block < 8; ++block) {
    if (block == 4) f.mixer.setGroupBusMute(group, true);
    if (block == 6) { f.mixer.setGroupBusMute(group, false); f.mixer.setGroupBusSolo(fx, true); }
    juce::AudioBuffer<float> out(2, f.blockSize); out.clear();
    printer.renderAndPush(out, f.now, uint64_t(block * f.blockSize), [&](fiddle::BusPrintCapture *capture) {
      f.mixer.processBlock(out, f.now, capture);
    });
    live.insert(live.end(), out.getReadPointer(0), out.getReadPointer(0) + f.blockSize);
    f.now += 1000.0 * f.blockSize / f.sampleRate;
  }
  printer.stop();
  REQUIRE(!static_cast<bool>(printer.state()["incomplete"]));
  juce::AudioFormatManager formats; formats.registerBasicFormats();
  std::vector<juce::AudioBuffer<float>> audio;
  for (const auto &path : *files.getArray()) {
    std::unique_ptr<juce::AudioFormatReader> reader(formats.createReaderFor(juce::File(path.toString())));
    REQUIRE(reader && reader->lengthInSamples == 512);
    audio.emplace_back(2, 512);
    REQUIRE(reader->read(&audio.back(), 0, 512, 0, true, true));
  }
  for (int i = 0; i < 512; ++i) REQUIRE(audio[0].getSample(0, i) == live[i]);
  // Both bus stems and Master begin at the same latency-compensated note;
  // direct-to-Master instrument B appears only in Master.
  int onset = -1;
  for (int i = 0; i < 250; ++i) {
    const bool sounding = std::abs(live[i]) > 0.00001f;
    REQUIRE((audio[1].getSample(0, i) > 0.00001f) == sounding);
    REQUIRE((audio[2].getSample(0, i) > 0.00001f) == sounding);
    if (sounding) {
      if (onset < 0) onset = i;
      REQUIRE(std::abs(audio[1].getSample(0, i) - 0.05f) < 0.00001f);
      REQUIRE(std::abs(audio[2].getSample(0, i) - 0.1f) < 0.00001f);
      if (i < 150) REQUIRE(std::abs(live[i] - 0.0375f) < 0.00001f);
      if (i > 160) REQUIRE(std::abs(live[i] - 0.0625f) < 0.00001f);
    }
  }
  // Fixture routes MIDI directly rather than advancing it by Master latency.
  REQUIRE(onset >= 108 && onset <= 110);
  REQUIRE(audio[1].getMagnitude(0, 330, 40) == 0); // Bus mute.
  REQUIRE(audio[2].getSample(0, 350) > 0.09f); // Shared return still audible.
  REQUIRE(audio[1].getMagnitude(0, 450, 40) == 0); // FX-only solo.
  REQUIRE(std::abs(live[480] - 0.025f) < 0.00001f);
}

void testDoricoInstrumentBrowserCacheRoundTrip() {
  const auto tempDir = juce::File::createTempFile("fiddle_instr_cache_test");
  tempDir.deleteFile();
  REQUIRE(tempDir.createDirectory().wasOk());
  struct Cleanup {
    juce::File dir;
    ~Cleanup() { dir.deleteRecursively(); }
  } cleanup{tempDir};

  REQUIRE(tempDir.getChildFile("instruments.xml").replaceWithText(R"(<?xml version="1.0" encoding="utf-8"?>
<kScoreLibrary>
  <instruments>
    <entities>
      <InstrumentEntityDefinition>
        <name>Violin</name>
        <entityID>instrument.strings.violin</entityID>
        <musicXMLSoundID>strings.violin</musicXMLSoundID>
      </InstrumentEntityDefinition>
      <InstrumentEntityDefinition>
        <name>Drum Set</name>
        <entityID>instrument.drum.kit</entityID>
        <musicXMLSoundID>drum.group</musicXMLSoundID>
        <parentEntityID>instrument.drum.base</parentEntityID>
        <percussionKitDefinitionID>kit-definition.test.kit</percussionKitDefinitionID>
      </InstrumentEntityDefinition>
    </entities>
  </instruments>
</kScoreLibrary>)"));

  REQUIRE(tempDir.getChildFile("instrumentScoreOrders.xml").replaceWithText(R"(<?xml version="1.0" encoding="utf-8"?>
<kScoreLibrary>
  <instrumentScoreOrders>
    <entities>
      <InstrumentScoreOrderEntityDefinition>
        <name>Orchestral</name>
        <data>
          <instrumentIDs>instrument.strings.violin, instrument.drum.kit, instrument.extra.only</instrumentIDs>
        </data>
      </InstrumentScoreOrderEntityDefinition>
    </entities>
  </instrumentScoreOrders>
</kScoreLibrary>)"));

  REQUIRE(tempDir.getChildFile("kitDefinitions.xml").replaceWithText(R"(<?xml version="1.0" encoding="utf-8"?>
<kScoreLibrary>
  <kitDefinitions>
    <entities>
      <PercussionKitDefinitionDefinition>
        <entityID>kit-definition.test.kit</entityID>
        <kitDefinition>
          <percussionKitComponents>
            <percussionKitComponent>
              <instrumentEntityID>instrument.drum.snare</instrumentEntityID>
              <instrumentOrder>1</instrumentOrder>
            </percussionKitComponent>
            <percussionKitComponent>
              <instrumentEntityID>instrument.drum.kick</instrumentEntityID>
              <instrumentOrder>2</instrumentOrder>
            </percussionKitComponent>
          </percussionKitComponents>
        </kitDefinition>
      </PercussionKitDefinitionDefinition>
    </entities>
  </kitDefinitions>
</kScoreLibrary>)"));

  fiddle::DoricoInstrumentBrowser parsed;
  REQUIRE(parsed.loadFromDirectory(tempDir));
  REQUIRE(parsed.isLoaded());
  REQUIRE(parsed.getInstruments().size() == 2);
  REQUIRE(parsed.getInstruments()[1].kitInstruments.size() == 2);
  REQUIRE(parsed.getScoreOrder().size() == 3);
  REQUIRE(parsed.getInstrumentsAsVar().isArray());
  REQUIRE(parsed.getInstrumentsAsVar().getArray()->size() == 2);

  const std::string fp = "fp-v1";
  const std::string exported = parsed.exportCacheJson(fp);
  REQUIRE(!exported.empty());

  fiddle::DoricoInstrumentBrowser cached;
  REQUIRE(!cached.isLoaded());
  REQUIRE(!cached.loadFromCache("wrong-fp", exported));
  REQUIRE(!cached.isLoaded());
  REQUIRE(cached.loadFromCache(fp, exported));
  REQUIRE(cached.isLoaded());
  REQUIRE(cached.getInstruments().size() == 2);
  REQUIRE(cached.getInstruments()[0].entityID == "instrument.strings.violin");
  REQUIRE(cached.getInstruments()[0].isDefault);
  REQUIRE(cached.getInstruments()[1].entityID == "instrument.drum.kit");
  REQUIRE(!cached.getInstruments()[1].isDefault);
  REQUIRE(cached.getInstruments()[1].kitDefinitionID ==
          "kit-definition.test.kit");
  REQUIRE(cached.getInstruments()[1].kitInstruments ==
          parsed.getInstruments()[1].kitInstruments);
  REQUIRE(cached.getScoreOrder() == parsed.getScoreOrder());
  REQUIRE(cached.getInstrumentsAsVar().isArray());
  REQUIRE(cached.getInstrumentsAsVar().getArray()->size() == 2);
}

void testBranchSwitchReusesUnchangedPluginsAndAppliesStateInPlace() {
  Sandbox sandbox;
  const auto file = sandbox.directory.getChildFile("branch-reuse.sqlite");
  fiddle::FiddleDatabase db;
  REQUIRE(db.open(file));
  auto *repository = db.getLibraryRoutingRepository();
  fiddle::versioning::VersionStore versions(*db.getVersionStorage());
  const auto root = versions.initializeEmpty();
  const auto branch = versions.getVersion(root)->branchId;

  MixerFixture f;
  f.mixer.getFormatManager().addFormat(std::make_unique<TestPluginFormat>());
  std::vector<juce::String> ids;
  std::vector<SignalProcessor *> procs;
  for (int i = 1; i <= 3; ++i) {
    ids.push_back(f.instrument(0.1f * i, i));
    procs.push_back(SignalProcessor::lastCreated.load());
    fiddle::ChairRow chair;
    chair.id = "chair-" + std::to_string(i);
    chair.instrumentEntityId = "test.violin";
    chair.name = "Violin " + std::to_string(i);
    chair.family = "strings";
    chair.ordinal = i;
    chair.displayOrder = i;
    chair.flatIndex = i;
    REQUIRE(repository->upsertChair(chair));
    fiddle::LayerRow layer;
    layer.id = ids.back().toStdString();
    layer.chairId = chair.id;
    layer.patchId = "patch-" + std::to_string(i);
    layer.patchName = "Violin " + std::to_string(i);
    layer.libraryName = "Strings";
    REQUIRE(repository->upsertLayer(layer));
    auto *strip = f.mixer.getStrip(ids.back());
    strip->chairId = chair.id;
    strip->patchId = layer.patchId;
    strip->layerName = layer.patchName;
    strip->library = layer.libraryName;
    strip->family = chair.family;
  }
  REQUIRE(f.commands.addGroupBus("Strings", {ids[0], ids[1]}));
  auto *bus = f.mixer.getAllGroupBuses().front();
  addEffect(bus->audioEngine(), "bus-pre", 1.5f);
  addEffect(f.mixer.getStrip(ids[0])->audioEngine(), "strip-pre", 0.5f);
  fiddle::MasterInsertSnapshot master;
  master.slotId = "master-fx";
  master.description = description(false);
  REQUIRE(f.mixer.masterAudio().insertProcessor(
      master, 0, std::make_unique<SignalProcessor>(false, 0.75f)));
  for (auto *strip : f.mixer.getAllStrips())
    strip->refreshPluginStateCache();

  // Version A
  fiddle::StateManager state;
  state.setVersionStore(&versions);
  state.setRoutingRepository(repository);
  state.initialize(sandbox.directory.getChildFile("reuse-state.bin"));
  const auto savedA = state.saveCurrentState(f.mixer, branch, root);
  REQUIRE(savedA.kind == fiddle::versioning::ProjectSaveResult::Kind::Committed);
  const auto versionA = versions.getState(versions.getVersion(savedA.versionId)->stateHash);
  REQUIRE(versionA.has_value());
  const auto audioA = renderPassage(f);

  // Version B: change only strip 2's instrument state (0.2 -> 0.5).
  float changedAmount = 0.5f;
  REQUIRE(f.mixer.getStrip(ids[1])->applyPluginState(&changedAmount, sizeof(changedAmount), true));
  const auto savedB = state.saveCurrentState(f.mixer, branch, savedA.versionId);
  REQUIRE(savedB.kind == fiddle::versioning::ProjectSaveResult::Kind::Committed);
  const auto versionB = versions.getState(versions.getVersion(savedB.versionId)->stateHash);
  REQUIRE(versionB.has_value());

  // 1) Restore Version A while live mixer is at Version B:
  //    2 instruments untouched, 1 applied in-place, 0 created, 0 FX recreated.
  int finished = 0;
  std::set<juce::String> visitedEditors;
  auto callbacks = restoreCallbacks(finished);
  callbacks.wasInstrumentEditorVisited = [&visitedEditors](const juce::String &id) {
    return visitedEditors.count(id) > 0;
  };
  fiddle::ProjectRestoreService restore(f.mixer, versions, repository, callbacks);

  SignalProcessor::instancesCreated = 0;
  SignalProcessor::stateRestores = 0;
  const auto result1 = restore.restore(*versionA);
  REQUIRE(result1.accepted);
  REQUIRE(result1.instrumentsReusedUnchanged == 2);
  REQUIRE(result1.instrumentsReusedStateApplied == 1);
  REQUIRE(result1.instrumentsLoadedFresh == 0);
  pumpUntil([&] { return !restore.isLoading(); });
  REQUIRE(finished == 1);
  REQUIRE(SignalProcessor::instancesCreated == 0);
  REQUIRE(SignalProcessor::stateRestores == 1);
  requireSameAudio(renderPassage(f), audioA);

  // 2) Unsaved edit while editor was visited: mutate the live processor
  //    directly (leaving cachedPluginState equal to A) to simulate an unpolled
  //    vendor-editor edit before switching branches. Restoring Version A must
  //    still call setStateInformation on strip 0 to revert it.
  float unsavedAmount = 0.9f;
  procs[0]->setStateInformation(&unsavedAmount, sizeof(unsavedAmount));
  visitedEditors.insert(ids[0]);
  SignalProcessor::instancesCreated = 0;
  SignalProcessor::stateRestores = 0;
  const auto result2 = restore.restore(*versionA);
  REQUIRE(result2.accepted);
  REQUIRE(result2.instrumentsReusedUnchanged == 2);
  REQUIRE(result2.instrumentsReusedStateApplied == 1);
  REQUIRE(result2.instrumentsLoadedFresh == 0);
  pumpUntil([&] { return !restore.isLoading(); });
  REQUIRE(finished == 2);
  REQUIRE(SignalProcessor::instancesCreated == 0);
  REQUIRE(SignalProcessor::stateRestores == 1);
  // Verify live audio really reverted to A (0.1f), not unsaved 0.9f.
  requireSameAudio(renderPassage(f), audioA);
  visitedEditors.clear();

  // 3) Version C: drop layer 0, add a renamed-ID layer reusing uid 101 + a 4th
  //    layer needing a fresh load -> 3 reused, only 1 fresh instantiation.
  auto versionC = *versionA;
  versionC.routingState.layers[0].id = "layer-recreated-uuid";
  auto fourthLayer = versionC.routingState.layers[2];
  fourthLayer.id = "layer-fourth-fresh";
  fourthLayer.position = 1;
  versionC.routingState.layers.push_back(fourthLayer);
  SignalProcessor::instancesCreated = 0;
  SignalProcessor::stateRestores = 0;
  const auto result3 = restore.restore(versionC);
  REQUIRE(result3.accepted);
  REQUIRE(result3.instrumentsReusedUnchanged + result3.instrumentsReusedStateApplied == 3);
  REQUIRE(result3.instrumentsLoadedFresh == 1);
  pumpUntil([&] { return !restore.isLoading(); });
  REQUIRE(finished == 3);
  REQUIRE(SignalProcessor::instancesCreated == 1);
  REQUIRE(f.mixer.getStrip("layer-recreated-uuid") != nullptr);
  REQUIRE(f.mixer.getStrip("layer-fourth-fresh") != nullptr);
  REQUIRE(f.mixer.getStrip("layer-fourth-fresh")->hasPlugin());

  // 4) Pass 3: restore back to Version A with strip 0's instrument removed
  //    (pluginUid == 0) while keeping strip 0's insert FX rack intact.
  REQUIRE(restore.restore(*versionA).accepted);
  pumpUntil([&] { return !restore.isLoading(); });
  auto versionNoInstr = *versionA;
  const auto origBlob0Hash = versionNoInstr.routingState.layers[0].stripHash;
  auto emptyInstrBlob = *versions.getStripBlob(origBlob0Hash);
  emptyInstrBlob.pluginUid = 0;
  emptyInstrBlob.pluginState.clear();
  const auto emptyInstrHash = emptyInstrBlob.computeHash();
  versions.getStorage().putStripBlob(emptyInstrHash, emptyInstrBlob);
  versionNoInstr.routingState.layers[0].stripHash = emptyInstrHash;
  std::replace(versionNoInstr.stripHashes.begin(), versionNoInstr.stripHashes.end(),
               origBlob0Hash, emptyInstrHash);
  SignalProcessor::instancesCreated = 0;
  SignalProcessor::stateRestores = 0;
  const auto result4 = restore.restore(versionNoInstr);
  REQUIRE(result4.accepted);
  REQUIRE(result4.instrumentsReusedUnchanged == 2);
  REQUIRE(result4.instrumentsLoadedFresh == 0);
  pumpUntil([&] { return !restore.isLoading(); });
  REQUIRE(SignalProcessor::instancesCreated == 0); // strip-pre FX kept without reload!
  REQUIRE(SignalProcessor::stateRestores == 0);
  REQUIRE(!f.mixer.getStrip(ids[0])->hasPlugin());
  REQUIRE(f.mixer.getStrip(ids[0])->audioEngine().snapshot("strip-pre").has_value());
}

void testDoricoProjectPersistenceAcrossReopen() {
  Sandbox box;
  const auto dbFile = box.directory.getChildFile("fiddle.db");
  {
    fiddle::FiddleDatabase db;
    REQUIRE(db.open(dbFile));
    auto *repo = db.getDoricoProjectRepository();
    REQUIRE(repo != nullptr);
    fiddle::DoricoProjectRecord rec;
    rec.projectId = "proj-persist-1";
    rec.displayName = "clarinet-trio";
    rec.filePath = "/Users/mhc/Documents/Dorico Projects/clarinet-trio.dorico";
    rec.lastBranchId = "branch-1";
    rec.lastVersionId = "ver-1";
    rec.savedBranchName = "Main";
    REQUIRE(repo->upsert(rec));
    REQUIRE(repo->setPendingMove({"proj-persist-1"}, "branch-2", ""));
    REQUIRE(repo->rename("proj-persist-1", "Clarinet Trio (Final)"));
  }
  {
    fiddle::FiddleDatabase reopened;
    REQUIRE(reopened.open(dbFile));
    auto *repo = reopened.getDoricoProjectRepository();
    REQUIRE(repo != nullptr);
    const auto found = repo->findById("proj-persist-1");
    REQUIRE(found.has_value());
    REQUIRE(found->displayName == "Clarinet Trio (Final)");
    REQUIRE(found->nameIsCustom);
    REQUIRE(found->filePath ==
            "/Users/mhc/Documents/Dorico Projects/clarinet-trio.dorico");
    REQUIRE(found->lastBranchId == "branch-1");
    REQUIRE(found->lastVersionId == "ver-1");
    REQUIRE(found->pendingBranchId == "branch-2");
    REQUIRE(found->pendingVersionId.empty());
  }
}

} // namespace

int main(int argc, char **argv) {
  juce::ScopedJuceInitialiser_GUI juce;
  int failed = 0;
  const auto run = [&](const char *name, auto test) {
    try {
      test();
      std::cout << "PASS " << name << '\n';
    } catch (const std::exception &error) {
      ++failed;
      std::cerr << "FAIL " << name << ": " << error.what() << '\n';
    }
  };
  run("bridge documents survive version checkout and verify conservatively", testBridgeMapVersioningAndVerification);
  run("compiled bridge commands reach two downstream maps without leaking", testCompiledBridgeThroughMixer);
  run("layer expression map plays through the mixer as Dorico would", testLayerMapPlaysLikeDorico);
  run("written-length notes take the project's Dorico durations", testWrittenDurationsUseProjectOptions);
  run("same-pitch notes never overlap on a layer", testSamePitchNotesNeverOverlap);
  run("script timing caps, moves and controller changes reach the instrument", testScriptTimingAndControllers);
  run("pinned bridge dynamics take each layer's Dorico curve", testPinnedDynamicsUseLayerCurves);
  run("template installation assigns bridge maps by instrument section", testBridgeSectionsFromChairs);
  run("publishing refuses a revision whose beacon clashes", testBridgePublishRefusesClashingBeacon);
  run("production routing and audibility", testProductionRoutingAndAudibility);
  run("chair buses share their layers' routing, fader, inserts, mute and solo", [] { for (int workers : {1, 2, 4}) testChairBusesShareLayers(workers); });
  run("chair bus latency keeps chairs sample-aligned", [] { for (int workers : {1, 2, 4}) testChairBusLatencyAlignsChairs(workers); });
  run("a layer's MIDI channel remaps what its plug-in receives", testPluginMidiChannelRemapsWhatThePluginReceives);
  run("a fallback snapshot keeps a layer's MIDI channel", testFallbackSnapshotKeepsPluginMidiChannel);
  run("positions count stream frames, not clock time", [] {
    for (int workers : {1, 2}) for (int latency : {0, 48}) testPositionsCountStreamFramesNotClockTime(workers, latency);
  });
  run("runs and blocks without frames use presentation time", testFramedRunsFallBackWithoutFrames);
  run("frames compare only within a render stream", testFramesCompareOnlyWithinAStream);
  run("the transport keeps runs still to be rendered", testTransportKeepsRunsStillToBeRendered);
  run("each insert sees its input's score time", [] { for (int workers : {1, 2}) testInsertsSeeTheirInputsScoreTime(workers); });
  run("plug-ins follow Dorico's transport", [] {
    for (int workers : {1, 2}) for (int latency : {0, 48}) testPluginsFollowDoricoTransport(workers, latency);
  });
  run("older per-layer routing migrates to one chair bus", testChairRoutingMigration);
  run("synchronized stem files, routing, audibility and Master latency", [] {
    for (int workers : {1, 2, 4}) testStemPrintRouting(workers);
  });
  run("stereo balance, send taps and undo gestures", [] { for (int workers : {1, 2, 4}) testBalanceRoutingAndHistory(workers); });
  run("post-fader sends, solo-safe returns and history", [] { for (int workers : {1, 2, 4}) testPostFaderSends(workers); });
  run("pre-fader sends, mute/solo semantics and history", [] { for (int workers : {1, 2, 4}) testPreFaderSends(workers); });
  run("pre/post send sample alignment and device reprepare", [] { for (int workers : {1, 2, 4}) for (int latency : {7, 120}) testPreFaderSendLatency(workers, latency); });
  run("send tap JSON defaults and validation", testSendTapSerialization);
  run("send paths align samples and retain delayed audio across graph edits", [] { for (int workers : {1, 2, 4}) testSendLatencyAndContinuity(workers); });
  run("disabled sends preserve return effect tails", testSendReturnTails);
  run("parallel workers complete a block before admitting pending control", testParallelPoolCompletesAdmittedBlock);
  run("parallel layers match serial MIDI, routing, FX, bypass and undo samples", testParallelMixerEquivalence);
  run("expression-map imports undo and restore without source files", testExpressionMapUndoAndImportedPersistence);
  run("separate catalog history retains data and rejected redo", testLibraryCatalogHistory);
  run("library preview state survives structural history and duplication", testRetainedLibraryPreviews);
  run("meter snapshots avoid plugin queries and state capture", testMeterOnlySnapshots);
  run("plugin timings and buffer changes cover instruments and every FX path", testPluginTimingAndReprepare);
  run("save freezes each plugin state once for session and version persistence", testFrozenSaveCapturesEachPluginOnce);
  run("session database retains balance without inserts", testSessionBalancePersistence);
  run("UI bus removal and undo/redo", testBusRemovalThroughUiCommandsAndUndo);
  run("instrument program selection retains both states across undo", testProgramSelectionUndo);
  run("Lua history retains instances and missing restore placeholders", testLuaHistoryAndMissingRestore);
  run("Lua parameters are typed, ordered, checked and in place before on_reset", testLuaParameters);
  run("Lua parameter changes coalesce, reset and bypass with Undo", testLuaParamChangesAndUndo);
  run("Lua settings save with versions and carry over to a new file", testLuaSettingsSaved);
  run("Fiddle's own Lua scripts load and declare their parameters cleanly", testBundledLuaScripts);
  run("Lua layers play their saved copies until the new file is used", testLuaSavedCopies);
  run("Lua randomness repeats on every pass, per layer", testLuaRandomnessRepeatsEachPass);
  run("Lua scripts change notes, controllers and timing through the checked API", testLuaScriptApi);
  run("Lua scripts read note.dynamic and shape beat_stress and dynamic_delta across CC and velocity", testLuaBeatStressAndDynamicApi);
  run("MetronomeTempoTracker scales snap window with sample rate and tempo", testMetronomeTempoTrackerSnapWindow);
  run("MetronomeHealthTracker detects missing clicks during playback without false alarms", testMetronomeHealthTracker);
  run("instrument replacement undo preserves both edited states", testInstrumentReplacementStateUndo);
  run("batch library refresh preserves independent live, imported, pending and missing state", testLayerLibrarySetupUndo);
  run("FX add/remove cycles preserve edited and pending state on all racks", testFxStateUndo);
  run("chair create and atomic metadata edit undo", testChairCommandsUndo);
  run("percussion kit add, rename, delete and save", testKitCommandsUndo);
  run("percussion kit layers add and remove as one step", testKitLayerGroupUndo);
  run("chair deletion retains live layers, locks, FX and assignments", testChairDeletionRetainsLayers);
  run("chair layer removal restores assignment, live player and FX on undo", testChairLayerRemovalUndo);
  run("chair layer addition undo/redo retains original and asynchronously loaded players", testChairLayerAdditionUndo);
  run("sample alignment through strip and bus latency", testRealSampleLatencyAcrossDirectAndBusRoutes);
  run("panic clears sounding and future notes", testPanicClearsSoundingAndFutureNotes);
  run("graceful stop tolerates incomplete note tracking", testGracefulStopWithIncompleteNoteTracking);
  run("saved routing survives database reopen", testSnapshotSurvivesDatabaseReopenAndStateExchange);
  run("project settings and atomic compensated mixer undo", testProjectSettingsAndAtomicMixerUndo);
  run("persistent chair target and blend undo", testPersistentChairTargetAndBlendUndo);
  run("historical mixer save forks and survives reopen", testHistoricalMixerSaveForkSurvivesReopen);
  run("restore recreates audio after database reopen", testRestoreRecreatesAudioAfterDatabaseReopen);
  run("branch switch reuses unchanged instruments and inserts in place", testBranchSwitchReusesUnchangedPluginsAndAppliesStateInPlace);
  run("missing plug-ins and superseded restore", testMissingPluginsAndSupersededRestore);
  run("restore converts versions saved before chairs", testRestoreConvertsVersionsSavedBeforeChairs);
  run("cancelled rebuild retains published host state", testCancelledStateRebuildRetainsPublishedBlob);
  run("render-ahead worker preserves note deadlines and remaps generations", testRenderAheadWorkerAndRemapping);
  run("variable block lengths preserve instrument and FX samples", testVariableBlockContinuity);
  run("variable block lengths preserve MIDI note deadlines", testVariableBlockMidiTiming);
  run("undo disposal retains in-flight graphs without re-preparing", testUndoRetainsInFlightGraph);
  run("concurrent MIDI, expression-map edits and inspector snapshots", testConcurrentMidiInspectorChanges);
  run("Dorico instrument browser cache round-trip and fingerprint validation", testDoricoInstrumentBrowserCacheRoundTrip);
  run("Dorico project associations and pending moves survive database reopen", testDoricoProjectPersistenceAcrossReopen);
  return failed == 0 ? 0 : 1;
}
