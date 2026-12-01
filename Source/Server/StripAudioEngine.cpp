#include "StripAudioEngine.h"
#include "HostTransport.h"

#include <algorithm>
#include <cstring>
#include <utility>
#include <cmath>

namespace fiddle {
struct StripFaderState {
  std::atomic<float> gain{1.0f};
  std::atomic<float> balance{0.0f};
  // Render-thread only, valid solely during the synchronous graph call.
  juce::AudioBuffer<float> *preFaderTap = nullptr;
};
void StripAudioEngine::appendPluginTimings(juce::Array<juce::var> &rows,
                                           const juce::String &owner, double now) {
  for (const auto &entry : preFaderInserts_)
    entry->hosted->appendTiming(rows, owner, "Pre-fader FX", now);
  for (const auto &entry : postFaderInserts_)
    entry->hosted->appendTiming(rows, owner, "Post-fader FX", now);
}
namespace {

constexpr auto kNoUpdate = juce::AudioProcessorGraph::UpdateKind::none;

class StripGainProcessor final : public juce::AudioProcessor {
public:
  explicit StripGainProcessor(std::shared_ptr<StripFaderState> state)
      : juce::AudioProcessor(
            BusesProperties()
                .withInput("Input", juce::AudioChannelSet::stereo(), true)
                .withOutput("Output", juce::AudioChannelSet::stereo(), true)),
        state_(std::move(state)) {}

  const juce::String getName() const override { return "Strip Gain"; }
  void prepareToPlay(double sampleRate, int) override {
    rampLength_ = juce::jmax(1, static_cast<int>(sampleRate * 0.01));
    lastBalance_ = state_->balance.load(std::memory_order_relaxed);
    current_[0] = 1.0f - juce::jmax(0.0f, lastBalance_);
    current_[1] = 1.0f + juce::jmin(0.0f, lastBalance_);
    remaining_ = 0;
  }
  void releaseResources() override {}
  void processBlock(juce::AudioBuffer<float> &audio,
                    juce::MidiBuffer &) override {
    if (auto *tap = state_->preFaderTap) {
      jassert(tap->getNumChannels() >= 2 && tap->getNumSamples() >= audio.getNumSamples());
      for (int ch = 0; ch < 2; ++ch)
        tap->copyFrom(ch, 0, audio, ch, 0, audio.getNumSamples());
    }
    applyFader(audio);
  }
  void processBlock(juce::AudioBuffer<double> &audio,
                    juce::MidiBuffer &) override {
    applyFader(audio);
  }
  double getTailLengthSeconds() const override { return 0.0; }
  bool acceptsMidi() const override { return false; }
  bool producesMidi() const override { return false; }
  bool isMidiEffect() const override { return false; }
  bool hasEditor() const override { return false; }
  juce::AudioProcessorEditor *createEditor() override { return nullptr; }
  int getNumPrograms() override { return 1; }
  int getCurrentProgram() override { return 0; }
  void setCurrentProgram(int) override {}
  const juce::String getProgramName(int) override { return {}; }
  void changeProgramName(int, const juce::String &) override {}
  void getStateInformation(juce::MemoryBlock &) override {}
  void setStateInformation(const void *, int) override {}

  bool isBusesLayoutSupported(const BusesLayout &layout) const override {
    return layout.getMainInputChannelSet() == juce::AudioChannelSet::stereo() &&
           layout.getMainOutputChannelSet() == juce::AudioChannelSet::stereo();
  }

private:
  template <typename Sample> void applyFader(juce::AudioBuffer<Sample> &audio) {
    const float balance = state_->balance.load(std::memory_order_relaxed);
    if (balance != lastBalance_) {
      lastBalance_ = balance;
      remaining_ = rampLength_;
    }
    const float target[2] = {1.0f - juce::jmax(0.0f, balance),
                             1.0f + juce::jmin(0.0f, balance)};
    const auto gain = static_cast<Sample>(state_->gain.load(std::memory_order_relaxed));
    const int frames = audio.getNumSamples();
    const int ramp = juce::jmin(frames, remaining_);
    for (int channel = 0; channel < juce::jmin(2, audio.getNumChannels()); ++channel) {
      if (ramp > 0) {
        const float next = current_[channel] + (target[channel] - current_[channel]) * ramp / remaining_;
        audio.applyGainRamp(channel, 0, ramp, gain * current_[channel], gain * next);
        current_[channel] = next;
      }
      // JUCE's constant-gain path uses vector operations; no per-sample loop.
      if (frames > ramp)
        audio.applyGain(channel, ramp, frames - ramp, gain * target[channel]);
    }
    remaining_ -= ramp;
  }
  std::shared_ptr<StripFaderState> state_;
  float current_[2]{1.0f, 1.0f}, lastBalance_ = 0.0f;
  int rampLength_ = 441, remaining_ = 0;
};

class HostedStripEffectProcessor final : public juce::AudioProcessor {
public:
  /// @p precedingLatency: samples of latency earlier in the rack, so the
  /// plug-in's playhead names the score time of the audio it receives.
  HostedStripEffectProcessor(std::shared_ptr<HostedPluginSlot> slot, int precedingLatency)
      : juce::AudioProcessor(
            BusesProperties()
                .withInput("Input", juce::AudioChannelSet::stereo(), true)
                .withOutput("Output", juce::AudioChannelSet::stereo(), true)),
        slot_(std::move(slot)), precedingLatency_(precedingLatency) {
    if (auto *processor = slot_->activeProcessor())
      setLatencySamples(slot_->isBypassed() ? 0 : processor->getLatencySamples());
  }

  const juce::String getName() const override { return "Hosted Strip Effect"; }
  void prepareToPlay(double, int) override {}
  void releaseResources() override {}
  void processBlock(juce::AudioBuffer<float> &audio,
                    juce::MidiBuffer &midi) override {
    TransportPlayHead::BlockScope scope(TransportPlayHead::BlockScope::Shift{-precedingLatency_});
    slot_->processBlock(audio, midi);
  }
  void processBlock(juce::AudioBuffer<double> &audio,
                    juce::MidiBuffer &) override {
    audio.clear();
  }
  double getTailLengthSeconds() const override {
    if (auto *processor = slot_->activeProcessor())
      return processor->getTailLengthSeconds();
    return 0.0;
  }
  bool acceptsMidi() const override { return false; }
  bool producesMidi() const override { return false; }
  bool isMidiEffect() const override { return false; }
  bool hasEditor() const override { return false; }
  juce::AudioProcessorEditor *createEditor() override { return nullptr; }
  int getNumPrograms() override { return 1; }
  int getCurrentProgram() override { return 0; }
  void setCurrentProgram(int) override {}
  const juce::String getProgramName(int) override { return {}; }
  void changeProgramName(int, const juce::String &) override {}
  void getStateInformation(juce::MemoryBlock &) override {}
  void setStateInformation(const void *, int) override {}

  bool isBusesLayoutSupported(const BusesLayout &layout) const override {
    return layout.getMainInputChannelSet() == juce::AudioChannelSet::stereo() &&
           layout.getMainOutputChannelSet() == juce::AudioChannelSet::stereo();
  }

private:
  std::shared_ptr<HostedPluginSlot> slot_;
  int precedingLatency_ = 0;
};

bool connectStereo(juce::AudioProcessorGraph &graph,
                   const juce::AudioProcessorGraph::Node::Ptr &source,
                   const juce::AudioProcessorGraph::Node::Ptr &destination) {
  if (source == nullptr || destination == nullptr)
    return false;
  bool connected = true;
  for (int channel = 0; channel < 2; ++channel) {
    connected &= graph.addConnection(
        {{source->nodeID, channel}, {destination->nodeID, channel}}, kNoUpdate);
  }
  return connected;
}

juce::var insertToJson(const AudioInsertSnapshot &insert) {
  auto *object = new juce::DynamicObject();
  object->setProperty("slotId", insert.slotId);
  object->setProperty("formatName", insert.description.pluginFormatName);
  object->setProperty("pluginUid", insert.description.uniqueId);
  object->setProperty("fileOrIdentifier", insert.description.fileOrIdentifier);
  object->setProperty("manufacturer", insert.description.manufacturerName);
  object->setProperty("name", insert.description.name);
  object->setProperty("category", insert.description.category);
  object->setProperty("pluginVersion", insert.description.version);
  object->setProperty("numInputChannels", insert.description.numInputChannels);
  object->setProperty("numOutputChannels", insert.description.numOutputChannels);
  object->setProperty("bypassed", insert.bypassed);
  object->setProperty("pluginState", insert.pluginState.toBase64Encoding());
  return juce::var(object);
}

AudioInsertSnapshot insertFromJson(const juce::var &value) {
  AudioInsertSnapshot insert;
  const auto *object = value.getDynamicObject();
  if (!object)
    return insert;
  insert.slotId = object->getProperty("slotId").toString();
  insert.description.pluginFormatName =
      object->getProperty("formatName").toString();
  insert.description.uniqueId =
      static_cast<int>(object->getProperty("pluginUid"));
  insert.description.fileOrIdentifier =
      object->getProperty("fileOrIdentifier").toString();
  insert.description.manufacturerName =
      object->getProperty("manufacturer").toString();
  insert.description.name = object->getProperty("name").toString();
  insert.description.category = object->getProperty("category").toString();
  insert.description.version =
      object->getProperty("pluginVersion").toString();
  insert.description.numInputChannels =
      static_cast<int>(object->getProperty("numInputChannels"));
  insert.description.numOutputChannels =
      static_cast<int>(object->getProperty("numOutputChannels"));
  insert.description.isInstrument = false;
  insert.bypassed = static_cast<bool>(object->getProperty("bypassed"));
  insert.pluginState.fromBase64Encoding(
      object->getProperty("pluginState").toString());
  return insert;
}

} // namespace

juce::MemoryBlock serializeStripAudioSnapshot(const StripAudioSnapshot &state) {
  auto *root = new juce::DynamicObject();
  root->setProperty("version", 1);
  juce::Array<juce::var> pre;
  for (const auto &insert : state.preFaderInserts)
    pre.add(insertToJson(insert));
  root->setProperty("preFader", juce::var(pre));
  juce::Array<juce::var> post;
  for (const auto &insert : state.postFaderInserts)
    post.add(insertToJson(insert));
  root->setProperty("postFader", juce::var(post));
  // Optional default preserves hashes of existing centered projects.
  if (state.balance != 0.0f) root->setProperty("balance", state.balance);
  const auto json = juce::JSON::toString(juce::var(root), false).toStdString();
  return juce::MemoryBlock(json.data(), json.size());
}

StripAudioSnapshot deserializeStripAudioSnapshot(const void *data,
                                                 std::size_t size) {
  StripAudioSnapshot result;
  if (!data || size == 0)
    return result;
  const auto parsed = juce::JSON::parse(
      juce::String::fromUTF8(static_cast<const char *>(data),
                             static_cast<int>(size)));
  const auto *root = parsed.getDynamicObject();
  if (!root || static_cast<int>(root->getProperty("version")) != 1)
    return result;
  const auto append = [](const juce::var &value,
                         std::vector<AudioInsertSnapshot> &destination) {
    const auto *array = value.getArray();
    if (!array)
      return;
    for (const auto &item : *array) {
      auto insert = insertFromJson(item);
      if (insert.slotId.isNotEmpty())
        destination.push_back(std::move(insert));
    }
  };
  append(root->getProperty("preFader"), result.preFaderInserts);
  append(root->getProperty("postFader"), result.postFaderInserts);
  const auto balance = root->getProperty("balance");
  if (balance.isDouble() || balance.isInt() || balance.isInt64()) {
    const auto value = static_cast<float>(double(balance));
    if (std::isfinite(value) && value >= -1.0f && value <= 1.0f)
      result.balance = value;
  }
  return result;
}

bool StripAudioEngine::setBalance(float value) noexcept {
  if (!std::isfinite(value) || value < -1.0f || value > 1.0f) return false;
  return faderState_->balance.exchange(value, std::memory_order_relaxed) != value;
}

float StripAudioEngine::balance() const noexcept {
  return faderState_->balance.load(std::memory_order_relaxed);
}

StripAudioEngine::StripAudioEngine()
    : faderState_(std::make_shared<StripFaderState>()) {
  graph_.setPlayConfigDetails(2, 2, sampleRate_, blockSize_);
  rebuildGraph();
}

StripAudioEngine::~StripAudioEngine() {
  alive_->store(false, std::memory_order_release);
  onChanged_ = nullptr;
  prepared_.store(false, std::memory_order_release);
  graph_.releaseResources();
  graph_.clear(kNoUpdate);
  preFaderInserts_.clear();
  postFaderInserts_.clear();
}

void StripAudioEngine::prepareToPlay(double sampleRate, int blockSize) {
  AudioProcessingGate::Control control;
  sampleRate_ = sampleRate > 0.0 ? sampleRate : 44100.0;
  blockSize_ = juce::jmax(1, blockSize);
  midiScratch_.ensureSize(1024);
  for (const auto position : {StripInsertPosition::preFader,
                              StripInsertPosition::postFader})
    for (const auto &entry : rack(position))
      entry->hosted->prepareToPlay(sampleRate_, blockSize_);
  graph_.setPlayConfigDetails(2, 2, sampleRate_, blockSize_);
  graph_.prepareToPlay(sampleRate_, blockSize_);
  // Vendor latency may change during prepare (e.g. after a sample-rate change).
  rebuildGraph();
  prepared_.store(true, std::memory_order_release);
  latencySamples_.store(graph_.getLatencySamples(), std::memory_order_release);
}

void StripAudioEngine::releaseResources() {
  AudioProcessingGate::Control control;
  prepared_.store(false, std::memory_order_release);
  graph_.releaseResources();
}

void StripAudioEngine::processBlock(juce::AudioBuffer<float> &audio,
                                    float effectiveGain, juce::AudioBuffer<float> *preFaderTap) {
  AudioProcessingGate::Render render;
  if (!render) return;
  faderState_->gain.store(effectiveGain, std::memory_order_release);
  if (!prepared_.load(std::memory_order_acquire) ||
      audio.getNumChannels() < 2)
    return;

  juce::AudioBuffer<float> stereo(audio.getArrayOfWritePointers(), 2,
                                  audio.getNumSamples());
  midiScratch_.clear();
  faderState_->preFaderTap = preFaderTap;
  graph_.processBlock(stereo, midiScratch_);
  faderState_->preFaderTap = nullptr;

  for (int channel = 2; channel < audio.getNumChannels(); ++channel)
    audio.clear(channel, 0, audio.getNumSamples());
}

void StripAudioEngine::setOnChanged(ChangeCallback callback) {
  onChanged_ = std::move(callback);
}

void StripAudioEngine::setOnEditorVisibilityChanged(ChangeCallback callback) {
  onEditorVisibilityChanged_ = std::move(callback);
}

StripAudioEngine::Rack &
StripAudioEngine::rack(StripInsertPosition position) noexcept {
  return position == StripInsertPosition::preFader ? preFaderInserts_
                                                   : postFaderInserts_;
}

const StripAudioEngine::Rack &
StripAudioEngine::rack(StripInsertPosition position) const noexcept {
  return position == StripInsertPosition::preFader ? preFaderInserts_
                                                   : postFaderInserts_;
}

int StripAudioEngine::insertCount(StripInsertPosition position) const noexcept {
  return static_cast<int>(rack(position).size());
}

int StripAudioEngine::indexOf(const juce::String &slotId,
                              StripInsertPosition position) const noexcept {
  const auto &entries = rack(position);
  for (int index = 0; index < static_cast<int>(entries.size()); ++index)
    if (entries[static_cast<std::size_t>(index)]->id == slotId)
      return index;
  return -1;
}

std::shared_ptr<StripAudioEngine::Entry>
StripAudioEngine::find(const juce::String &slotId) const {
  for (const auto position : {StripInsertPosition::preFader,
                              StripInsertPosition::postFader})
    for (const auto &entry : rack(position))
      if (entry->id == slotId)
        return entry;
  return nullptr;
}

std::optional<StripInsertPosition>
StripAudioEngine::positionOf(const juce::String &slotId) const {
  if (indexOf(slotId, StripInsertPosition::preFader) >= 0)
    return StripInsertPosition::preFader;
  if (indexOf(slotId, StripInsertPosition::postFader) >= 0)
    return StripInsertPosition::postFader;
  return std::nullopt;
}

std::optional<AudioInsertSnapshot>
StripAudioEngine::snapshot(const juce::String &slotId, bool captureLiveState) const {
  const auto entry = find(slotId);
  if (!entry)
    return std::nullopt;
  AudioInsertSnapshot result;
  result.slotId = entry->id;
  result.description = entry->description;
  result.bypassed = entry->hosted->isBypassed();
  if (!captureLiveState || !entry->hosted->captureState(result.pluginState))
    result.pluginState = entry->hosted->cachedState();
  if (!entry->hosted->hasProcessor() &&
      (entry->hosted->status() == HostedPluginStatus::loading ||
       entry->hosted->status() == HostedPluginStatus::empty))
    result.pluginState = entry->pendingState;
  return result;
}

std::vector<juce::PluginDescription> StripAudioEngine::insertDescriptions() const {
  std::vector<juce::PluginDescription> descriptions;
  for (const auto *rack : {&preFaderInserts_, &postFaderInserts_})
    for (const auto &entry : *rack)
      descriptions.push_back(entry->description);
  return descriptions;
}

StripAudioSnapshot StripAudioEngine::snapshotAll(bool captureLiveState) const {
  StripAudioSnapshot result;
  result.balance = balance();
  const auto append = [this, captureLiveState](const Rack &entries,
                             std::vector<AudioInsertSnapshot> &destination) {
    destination.reserve(entries.size());
    for (const auto &entry : entries)
      if (const auto value = snapshot(entry->id, captureLiveState))
        destination.push_back(*value);
  };
  append(preFaderInserts_, result.preFaderInserts);
  append(postFaderInserts_, result.postFaderInserts);
  return result;
}

bool StripAudioEngine::insert(const AudioInsertSnapshot &snapshot,
                              StripInsertPosition position, int index,
                              juce::AudioPluginFormatManager &formatManager,
                              LoadCompletion completion, bool notify) {
  if (snapshot.slotId.isEmpty() || find(snapshot.slotId))
    return false;
  const auto compatibility = PluginCompatibility::fromDescription(
      snapshot.description, PluginSlotRole::effect);
  if (!compatibility.compatible) {
    if (completion)
      completion(false, compatibility.reason);
    return false;
  }

  auto entry = std::make_shared<Entry>();
  entry->pendingState = snapshot.pluginState;
  entry->requestedBypassed = snapshot.bypassed;
  entry->id = snapshot.slotId;
  entry->description = snapshot.description;
  entry->hosted = std::make_shared<HostedPluginSlot>(PluginSlotRole::effect);
  entry->hosted->setId({snapshot.slotId});
  entry->hosted->setBypassed(snapshot.bypassed);
  auto &entries = rack(position);
  index = juce::jlimit(0, static_cast<int>(entries.size()), index);
  entries.insert(entries.begin() + index, entry);
  rebuildGraph();
  notifyChanged(notify);

  const bool hasInitialState = !snapshot.pluginState.isEmpty();
  const std::weak_ptr<std::atomic<bool>> weakAlive = alive_;
  entry->hosted->loadPlugin(
      snapshot.description, formatManager, sampleRate_, blockSize_,
      [this, weakAlive, entry, state = snapshot.pluginState,
       completion = std::move(completion),
       notify](bool success, const juce::String &error) mutable {
        const auto alive = weakAlive.lock();
        if (!alive || !alive->load(std::memory_order_acquire))
          return;
        if (success) {
          if (!state.isEmpty())
            entry->hosted->applyState(state.getData(),
                                      static_cast<int>(state.getSize()), false);
          entry->hosted->setBypassed(entry->requestedBypassed);
        } else {
          entry->hosted->markMissing(entry->description, state, error);
          entry->hosted->setBypassed(entry->requestedBypassed);
        }
        entry->parameterFingerprint = entry->hosted->parameterFingerprint();
        if (find(entry->id) == entry) {
          rebuildGraph();
          notifyChanged(notify);
        }
        if (completion)
          completion(success, error);
      },
      hasInitialState);
  return true;
}

bool StripAudioEngine::insertProcessor(
    const AudioInsertSnapshot &snapshot, StripInsertPosition position,
    int index, std::unique_ptr<juce::AudioProcessor> processor, bool notify) {
  if (snapshot.slotId.isEmpty() || find(snapshot.slotId) || !processor)
    return false;
  auto entry = std::make_shared<Entry>();
  entry->id = snapshot.slotId;
  entry->description = snapshot.description;
  entry->hosted = std::make_shared<HostedPluginSlot>(PluginSlotRole::effect);
  entry->hosted->setId({snapshot.slotId});
  juce::String error;
  if (!entry->hosted->installProcessor(snapshot.description,
                                       std::move(processor), sampleRate_,
                                       blockSize_, error))
    return false;
  if (!snapshot.pluginState.isEmpty())
    entry->hosted->applyState(snapshot.pluginState.getData(),
                              static_cast<int>(snapshot.pluginState.getSize()));
  entry->hosted->setBypassed(snapshot.bypassed);
  entry->parameterFingerprint = entry->hosted->parameterFingerprint();
  auto &entries = rack(position);
  index = juce::jlimit(0, static_cast<int>(entries.size()), index);
  entries.insert(entries.begin() + index, std::move(entry));
  rebuildGraph();
  notifyChanged(notify);
  return true;
}

bool StripAudioEngine::remove(const juce::String &slotId, bool notify) {
  const auto position = positionOf(slotId);
  if (!position)
    return false;
  auto &entries = rack(*position);
  const auto iterator = std::find_if(
      entries.begin(), entries.end(),
      [&](const auto &entry) { return entry->id == slotId; });
  (*iterator)->hosted->closeEditor();
  (*iterator)->hosted->unload();
  entries.erase(iterator);
  rebuildGraph();
  notifyChanged(notify);
  return true;
}

void StripAudioEngine::clear(bool notify) {
  for (const auto position : {StripInsertPosition::preFader,
                              StripInsertPosition::postFader}) {
    for (const auto &entry : rack(position)) {
      entry->hosted->closeEditor();
      entry->hosted->unload();
    }
    rack(position).clear();
  }
  rebuildGraph();
  notifyChanged(notify);
}

namespace {
bool sameInsertPluginIdentity(const juce::PluginDescription &a,
                              const juce::PluginDescription &b) {
  if (a.uniqueId != b.uniqueId || a.pluginFormatName != b.pluginFormatName)
    return false;
  if (a.fileOrIdentifier.isNotEmpty() && b.fileOrIdentifier.isNotEmpty() &&
      a.fileOrIdentifier != b.fileOrIdentifier)
    return false;
  return true;
}
} // namespace

void StripAudioEngine::reconcile(
    const StripAudioSnapshot &snapshot,
    juce::AudioPluginFormatManager &formatManager,
    const std::function<LoadCompletion()> &makeCompletion, bool notify) {
  setBalance(snapshot.balance);

  if (preFaderInserts_.empty() && postFaderInserts_.empty() &&
      snapshot.preFaderInserts.empty() && snapshot.postFaderInserts.empty()) {
    notifyChanged(notify);
    return;
  }

  std::vector<std::shared_ptr<Entry>> pool;
  pool.reserve(preFaderInserts_.size() + postFaderInserts_.size());
  for (auto &entry : preFaderInserts_)
    pool.push_back(std::move(entry));
  for (auto &entry : postFaderInserts_)
    pool.push_back(std::move(entry));
  preFaderInserts_.clear();
  postFaderInserts_.clear();

  struct TargetSlot {
    StripInsertPosition position;
    const AudioInsertSnapshot *snapshot = nullptr;
    int matchedPoolIndex = -1;
  };
  std::vector<TargetSlot> targets;
  targets.reserve(snapshot.preFaderInserts.size() +
                  snapshot.postFaderInserts.size());
  for (const auto &s : snapshot.preFaderInserts)
    targets.push_back({StripInsertPosition::preFader, &s, -1});
  for (const auto &s : snapshot.postFaderInserts)
    targets.push_back({StripInsertPosition::postFader, &s, -1});

  std::vector<bool> claimed(pool.size(), false);
  auto canReuse = [](const Entry &entry, const AudioInsertSnapshot &target) {
    if (!entry.hosted || entry.hosted->status() != HostedPluginStatus::loaded ||
        !entry.hosted->hasProcessor())
      return false;
    if (!sameInsertPluginIdentity(entry.description, target.description))
      return false;
    // Do not leak non-empty state into a target that saved empty default state.
    if (target.pluginState.isEmpty() && !entry.hosted->cachedState().isEmpty())
      return false;
    return true;
  };

  // Pass 1: exact slotId match.
  for (auto &target : targets) {
    for (std::size_t i = 0; i < pool.size(); ++i) {
      if (!claimed[i] && pool[i]->id == target.snapshot->slotId &&
          canReuse(*pool[i], *target.snapshot)) {
        claimed[i] = true;
        target.matchedPoolIndex = static_cast<int>(i);
        break;
      }
    }
  }
  // Pass 2: cross-slot match on same plugin identity (preferring identical state).
  for (auto &target : targets) {
    if (target.matchedPoolIndex >= 0)
      continue;
    int fallback = -1;
    for (std::size_t i = 0; i < pool.size(); ++i) {
      if (claimed[i] || !canReuse(*pool[i], *target.snapshot))
        continue;
      if (pool[i]->hosted->cachedState() == target.snapshot->pluginState) {
        fallback = static_cast<int>(i);
        break;
      }
      if (fallback < 0)
        fallback = static_cast<int>(i);
    }
    if (fallback >= 0) {
      claimed[static_cast<std::size_t>(fallback)] = true;
      target.matchedPoolIndex = fallback;
    }
  }

  struct PendingLoad {
    std::shared_ptr<Entry> entry;
    AudioInsertSnapshot snapshot;
    LoadCompletion completion;
  };
  std::vector<PendingLoad> pendingLoads;

  for (const auto &target : targets) {
    const auto &snap = *target.snapshot;
    if (snap.slotId.isEmpty() || find(snap.slotId))
      continue;

    if (target.matchedPoolIndex >= 0) {
      auto reused = pool[static_cast<std::size_t>(target.matchedPoolIndex)];
      const bool editorVisited =
          reused->editor.seen || editorVisible_(*reused->hosted);
      const auto existingState = reused->hosted->cachedState();
      if (reused->id != snap.slotId) {
        reused->hosted->closeEditor();
        reused->id = snap.slotId;
        reused->hosted->setId({snap.slotId});
      }
      bool stateOk = true;
      if (!snap.pluginState.isEmpty() &&
          (editorVisited || existingState != snap.pluginState)) {
        stateOk = reused->hosted->applyState(
            snap.pluginState.getData(),
            static_cast<int>(snap.pluginState.getSize()), false);
      }
      if (stateOk) {
        reused->editor = {};
        reused->pendingState = snap.pluginState;
        reused->description = snap.description;
        reused->requestedBypassed = snap.bypassed;
        reused->hosted->setBypassed(snap.bypassed);
        (void)reused->hosted->consumeChangeNotification();
        (void)reused->hosted->consumeExplicitEditNotification();
        (void)reused->hosted->consumeNonParameterStateChangeNotification();
        reused->parameterFingerprint = reused->hosted->parameterFingerprint();
        rack(target.position).push_back(std::move(reused));
        continue;
      }
      reused->hosted->closeEditor();
      reused->hosted->unload();
    }

    const auto compatibility = PluginCompatibility::fromDescription(
        snap.description, PluginSlotRole::effect);
    if (!compatibility.compatible) {
      if (makeCompletion) {
        auto done = makeCompletion();
        if (done)
          done(false, compatibility.reason);
      }
      continue;
    }

    auto entry = std::make_shared<Entry>();
    entry->pendingState = snap.pluginState;
    entry->requestedBypassed = snap.bypassed;
    entry->id = snap.slotId;
    entry->description = snap.description;
    entry->hosted = std::make_shared<HostedPluginSlot>(PluginSlotRole::effect);
    entry->hosted->setId({snap.slotId});
    entry->hosted->setBypassed(snap.bypassed);
    rack(target.position).push_back(entry);
    pendingLoads.push_back(
        {std::move(entry), snap, makeCompletion ? makeCompletion() : nullptr});
  }

  for (std::size_t i = 0; i < pool.size(); ++i) {
    if (!claimed[i] && pool[i]) {
      pool[i]->hosted->closeEditor();
      pool[i]->hosted->unload();
    }
  }

  rebuildGraph();
  notifyChanged(notify);

  const std::weak_ptr<std::atomic<bool>> weakAlive = alive_;
  for (auto &load : pendingLoads) {
    const bool hasInitialState = !load.snapshot.pluginState.isEmpty();
    auto entry = std::move(load.entry);
    auto state = std::move(load.snapshot.pluginState);
    auto completion = std::move(load.completion);
    entry->hosted->loadPlugin(
        load.snapshot.description, formatManager, sampleRate_, blockSize_,
        [this, weakAlive, entry, state = std::move(state),
         completion = std::move(completion),
         notify](bool success, const juce::String &error) mutable {
          const auto alive = weakAlive.lock();
          if (!alive || !alive->load(std::memory_order_acquire))
            return;
          if (success) {
            if (!state.isEmpty())
              entry->hosted->applyState(state.getData(),
                                        static_cast<int>(state.getSize()),
                                        false);
            entry->hosted->setBypassed(entry->requestedBypassed);
          } else {
            entry->hosted->markMissing(entry->description, state, error);
            entry->hosted->setBypassed(entry->requestedBypassed);
          }
          entry->parameterFingerprint = entry->hosted->parameterFingerprint();
          if (find(entry->id) == entry) {
            rebuildGraph();
            notifyChanged(notify);
          }
          if (completion)
            completion(success, error);
        },
        hasInitialState);
  }
}

bool StripAudioEngine::move(const juce::String &slotId,
                            StripInsertPosition newPosition, int newIndex,
                            bool notify) {
  const auto oldPosition = positionOf(slotId);
  if (!oldPosition)
    return false;
  auto &source = rack(*oldPosition);
  const int oldIndex = indexOf(slotId, *oldPosition);
  auto entry = source[static_cast<std::size_t>(oldIndex)];
  source.erase(source.begin() + oldIndex);
  auto &destination = rack(newPosition);
  newIndex = juce::jlimit(0, static_cast<int>(destination.size()), newIndex);
  destination.insert(destination.begin() + newIndex, std::move(entry));
  rebuildGraph();
  notifyChanged(notify);
  return true;
}

bool StripAudioEngine::setBypassed(const juce::String &slotId, bool bypassed,
                                   bool notify) {
  AudioProcessingGate::Control control;
  const auto entry = find(slotId);
  if (!entry)
    return false;
  entry->hosted->setBypassed(bypassed);
  entry->requestedBypassed = bypassed;
  // HostedPluginSlot bypass is a zero-latency pass-through, not delayed dry.
  rebuildGraph();
  notifyChanged(notify);
  return true;
}

bool StripAudioEngine::showEditor(const juce::String &slotId,
                                  const juce::String &stripName) {
  const auto entry = find(slotId);
  if (!entry || !entry->hosted->hasProcessor())
    return false;
  const std::weak_ptr<std::atomic<bool>> weakAlive = alive_;
  entry->hosted->showEditor(
      stripName + " - " + entry->description.name, [this, weakAlive] {
        const auto alive = weakAlive.lock();
        if (alive && alive->load(std::memory_order_acquire) &&
            onEditorVisibilityChanged_)
          onEditorVisibilityChanged_();
      });
  return true;
}

bool StripAudioEngine::toggleEditor(const juce::String &slotId,
                                    const juce::String &stripName) {
  const auto entry = find(slotId);
  if (!entry || !entry->hosted->hasProcessor())
    return false;
  if (entry->hosted->isEditorVisible())
    entry->hosted->closeEditor();
  else
    return showEditor(slotId, stripName);
  return true;
}

void StripAudioEngine::closeEditors() {
  for (const auto position : {StripInsertPosition::preFader, StripInsertPosition::postFader})
    for (const auto &entry : rack(position)) entry->hosted->closeEditor();
}

bool StripAudioEngine::consumePluginChanges(bool suppressPlaybackChanges) {
  bool changed = false;
  bool latencyChanged = false;
  const auto now = juce::Time::getMillisecondCounter();
  for (const auto position : {StripInsertPosition::preFader,
                              StripInsertPosition::postFader}) {
    for (const auto &entry : rack(position)) {
      entry->editor.observe(editorVisible_(*entry->hosted), now);
      const bool explicitEdit =
          entry->hosted->consumeExplicitEditNotification();
      const bool nonParameterStateChanged =
          entry->hosted->consumeNonParameterStateChangeNotification();
      if (!entry->hosted->consumeChangeNotification() && !explicitEdit &&
          !nonParameterStateChanged)
        continue;
      const int currentLatency = entry->hosted->activeProcessor()
                                     ? entry->hosted->activeProcessor()
                                           ->getLatencySamples()
                                     : 0;
      latencyChanged |= entry->graphLatencySamples != currentLatency;
      // Keep latency handling live, but don't acquire the rendering gate just
      // to fingerprint a playback notification. Rebaseline after playback.
      if (suppressPlaybackChanges && !explicitEdit)
        continue;
      const auto fingerprint = entry->hosted->parameterFingerprint();
      const bool parametersChanged = entry->parameterFingerprint &&
                                     *entry->parameterFingerprint != fingerprint;
      entry->parameterFingerprint = fingerprint;
      // Only the user's edits make the project unsaved, not the plug-in
      // changing its own state with its editor closed.
      if (!isUserPluginEdit(explicitEdit, parametersChanged || nonParameterStateChanged,
                            entry->editor.recentlyOpen(now)))
        continue;
      entry->hosted->refreshStateCache();
      changed = true;
    }
  }
  if (latencyChanged) {
    rebuildGraph();
    latencyDisplayChanged_ = true;
  }
  if (changed)
    notifyChanged(true);
  return changed;
}

bool StripAudioEngine::refreshPluginStateCaches() {
  bool changed = false;
  const auto now = juce::Time::getMillisecondCounter();
  for (const auto position : {StripInsertPosition::preFader,
                              StripInsertPosition::postFader}) {
    for (const auto &entry : rack(position)) {
      entry->editor.observe(editorVisible_(*entry->hosted), now);
      const auto fingerprint = entry->hosted->parameterFingerprint();
      if (!entry->parameterFingerprint) {
        entry->parameterFingerprint = fingerprint;
        continue;
      }
      if (*entry->parameterFingerprint == fingerprint)
        continue;
      entry->parameterFingerprint = fingerprint;
      if (!isUserPluginEdit(false, true, entry->editor.recentlyOpen(now)))
        continue;
      entry->hosted->refreshStateCache();
      changed = true;
    }
  }
  if (changed)
    notifyChanged(true);
  return changed;
}

void StripAudioEngine::capturePluginStateCaches() {
  for (const auto position : {StripInsertPosition::preFader,
                              StripInsertPosition::postFader})
    for (const auto &entry : rack(position))
      entry->hosted->refreshStateCache();
}

void StripAudioEngine::captureVisitedEditorStateCaches() {
  for (const auto position : {StripInsertPosition::preFader,
                              StripInsertPosition::postFader}) {
    for (const auto &entry : rack(position)) {
      if (entry->hosted->status() != HostedPluginStatus::loaded)
        continue;
      if (entry->editor.seen || editorVisible_(*entry->hosted) ||
          entry->hosted->cachedState().isEmpty()) {
        entry->hosted->refreshStateCache();
      }
    }
  }
}

void StripAudioEngine::captureParameterFingerprints() {
  for (const auto position : {StripInsertPosition::preFader,
                              StripInsertPosition::postFader})
    for (const auto &entry : rack(position))
      entry->parameterFingerprint = entry->hosted->parameterFingerprint();
}

juce::var StripAudioEngine::toJson() const {
  auto *object = new juce::DynamicObject();
  object->setProperty("balance", balance());
  object->setProperty("latencySamples", latencySamples());
  object->setProperty("latencyMs", latencyMs());
  const auto append = [](const Rack &entries, StripInsertPosition position) {
    juce::Array<juce::var> result;
    for (int index = 0; index < static_cast<int>(entries.size()); ++index) {
      const auto &entry = entries[static_cast<std::size_t>(index)];
      auto *slot = new juce::DynamicObject();
      slot->setProperty("id", entry->id);
      slot->setProperty("position", index);
      slot->setProperty("section", position == StripInsertPosition::preFader
                                               ? "preFader"
                                               : "postFader");
      slot->setProperty("pluginUid", entry->description.uniqueId);
      slot->setProperty("name", entry->description.name);
      slot->setProperty("manufacturer", entry->description.manufacturerName);
      slot->setProperty("format", entry->description.pluginFormatName);
      slot->setProperty("bypassed", entry->hosted->isBypassed());
      slot->setProperty("editorOpen", entry->hosted->isEditorVisible());
      slot->setProperty("status",
                        HostedPluginSlot::statusName(entry->hosted->status()));
      slot->setProperty("error", entry->hosted->lastError());
      result.add(juce::var(slot));
    }
    return juce::var(result);
  };
  object->setProperty("preFaderInserts",
                      append(preFaderInserts_, StripInsertPosition::preFader));
  object->setProperty(
      "postFaderInserts",
      append(postFaderInserts_, StripInsertPosition::postFader));
  object->setProperty(
      "insertCount",
      static_cast<int>(preFaderInserts_.size() + postFaderInserts_.size()));
  return juce::var(object);
}

int StripAudioEngine::latencySamples() const noexcept {
  return latencySamples_.load(std::memory_order_acquire);
}

double StripAudioEngine::latencyMs() const noexcept {
  return sampleRate_ > 0.0
             ? 1000.0 * static_cast<double>(latencySamples()) / sampleRate_
             : 0.0;
}

void StripAudioEngine::rebuildGraph() {
  AudioProcessingGate::Control control;
  graph_.clear(kNoUpdate);
  auto previous = graph_.addNode(
      std::make_unique<juce::AudioProcessorGraph::AudioGraphIOProcessor>(
          juce::AudioProcessorGraph::AudioGraphIOProcessor::audioInputNode),
      std::nullopt, kNoUpdate);

  int precedingLatency = 0;
  const auto appendRack = [this, &previous, &precedingLatency](const Rack &entries) {
    for (const auto &entry : entries) {
      entry->graphLatencySamples =
          entry->hosted->activeProcessor()
              ? entry->hosted->activeProcessor()->getLatencySamples()
              : 0;
      auto effect = std::make_unique<HostedStripEffectProcessor>(entry->hosted,
                                                                 precedingLatency);
      precedingLatency += effect->getLatencySamples();
      auto node = graph_.addNode(std::move(effect), std::nullopt, kNoUpdate);
      connectStereo(graph_, previous, node);
      previous = std::move(node);
    }
  };
  appendRack(preFaderInserts_);

  auto gain = graph_.addNode(std::make_unique<StripGainProcessor>(faderState_),
                             std::nullopt, kNoUpdate);
  connectStereo(graph_, previous, gain);
  previous = std::move(gain);

  appendRack(postFaderInserts_);
  int postLatency = 0;
  for (const auto &entry : postFaderInserts_)
    if (!entry->hosted->isBypassed()) postLatency += entry->graphLatencySamples;
  postFaderLatencySamples_.store(postLatency, std::memory_order_release);
  auto output = graph_.addNode(
      std::make_unique<juce::AudioProcessorGraph::AudioGraphIOProcessor>(
          juce::AudioProcessorGraph::AudioGraphIOProcessor::audioOutputNode),
      std::nullopt, kNoUpdate);
  connectStereo(graph_, previous, output);
  graph_.rebuild();
  latencySamples_.store(graph_.getLatencySamples(), std::memory_order_release);
}

void StripAudioEngine::notifyChanged(bool notify) {
  if (notify && onChanged_)
    onChanged_();
}

} // namespace fiddle
