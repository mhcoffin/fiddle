#include "MixerModel.h"
#include "HostTransport.h"
#include "NoteInspection.h"

#include "HarmonicAnalysisService.h"
#include "MasterInstrumentList.h"

namespace fiddle {

MixerModel::MixerModel() {
  formatManager_.addFormat(std::make_unique<juce::VST3PluginFormat>());
  commitAudioGraph();
  startTimer(100);
}

MixerModel::~MixerModel() {
  stopTimer();
  clear();
  audioGraph_.publish(nullptr);
  jassert(audioGraph_.readerCount() == 0);
  timerCallback();
}

void MixerModel::clear() {
  retireDetached(detachAllKeepAlive());
}

MixerModel::DetachedState MixerModel::detachAllKeepAlive() {
  DetachedState detached;
  std::lock_guard<std::mutex> lock(stripsMutex_);
  detached.strips.swap(strips_);
  detached.groupBuses.swap(groupBuses_);
  detached.chairBuses.swap(chairBuses_);
  commitAudioGraph();
  return detached;
}

void MixerModel::retireDetached(DetachedState &&unused) {
  std::lock_guard<std::mutex> lock(retiredStripMutex_);
  for (auto &s : unused.strips) {
    if (!s)
      continue;
    s->closeEditor();
    s->unloadPlugin();
    s->audioEngine().closeEditors();
    trashStrips_.emplace_back(std::move(s));
  }
  for (auto &bus : unused.groupBuses) {
    if (!bus)
      continue;
    bus->audioEngine().closeEditors();
    trashGroupBuses_.emplace_back(std::move(bus));
  }
  for (auto &bus : unused.chairBuses) {
    if (!bus)
      continue;
    bus->audioEngine().closeEditors();
    trashGroupBuses_.emplace_back(std::move(bus));
  }
}

GroupBus *MixerModel::insertChairBus(std::shared_ptr<GroupBus> bus) {
  if (!bus || !bus->isChairBus())
    return nullptr;
  bus->prepareIfNeeded(currentSampleRate_, currentBlockSize_);
  std::lock_guard<std::mutex> lock(stripsMutex_);
  for (const auto &existing : chairBuses_)
    if (existing->id == bus->id)
      return existing.get();
  auto *inserted = bus.get();
  chairBuses_.push_back(std::move(bus));
  commitAudioGraph();
  return inserted;
}

juce::String MixerModel::addStrip() {
  auto strip = std::make_unique<MixerStrip>();
  strip->id = juce::Uuid().toString();
  strip->updatePluginSlotId();
  strip->library = "";

  juce::String newId = strip->id;
  std::lock_guard<std::mutex> lock(stripsMutex_);
  strip->prepareToPlay(currentSampleRate_, currentBlockSize_);
  strips_.push_back(std::move(strip));
  commitAudioGraph();
  return newId;
}

bool MixerModel::removeStrip(const juce::String &id) {
  std::shared_ptr<MixerStrip> removedStrip;
  {
    std::lock_guard<std::mutex> lock(stripsMutex_);
    for (auto it = strips_.begin(); it != strips_.end(); ++it) {
      if ((*it)->id == id) {
        removedStrip = std::move(*it);
        strips_.erase(it);
        commitAudioGraph();
        break;
      }
    }
  }

  if (removedStrip) {
    removedStrip->unloadPlugin();
    std::lock_guard<std::mutex> lock(retiredStripMutex_);
    trashStrips_.emplace_back(std::move(removedStrip));
    return true;
  }
  return false;
}

std::shared_ptr<MixerStrip>
MixerModel::removeStripKeepAlive(const juce::String &id) {
  std::lock_guard<std::mutex> lock(stripsMutex_);
  for (auto it = strips_.begin(); it != strips_.end(); ++it) {
    if ((*it)->id == id) {
      auto strip = std::move(*it);
      strips_.erase(it);
      commitAudioGraph();
      return strip;
    }
  }
  return nullptr;
}

void MixerModel::insertStripAt(std::shared_ptr<MixerStrip> strip, int index) {
  std::lock_guard<std::mutex> lock(stripsMutex_);
  strip->updatePluginSlotId();
  strip->prepareIfNeeded(currentSampleRate_, currentBlockSize_);
  int idx = juce::jlimit(0, (int)strips_.size(), index);
  strips_.insert(strips_.begin() + idx, std::move(strip));
  commitAudioGraph();
}

int MixerModel::stripIndex(const juce::String &id) const {
  std::lock_guard<std::mutex> lock(stripsMutex_);
  for (int i = 0; i < (int)strips_.size(); ++i) {
    if (strips_[i]->id == id)
      return i;
  }
  return -1;
}

StripSnapshot MixerModel::snapshotStrip(const juce::String &id) const {
  StripSnapshot snap;
  std::lock_guard<std::mutex> lock(stripsMutex_);
  for (int i = 0; i < (int)strips_.size(); ++i) {
    if (strips_[i]->id == id) {
      auto &s = strips_[i];
      snap.id = s->id;
      snap.library = s->library;
      snap.family = s->family;
      snap.isSolo = s->isSolo;
      const auto state = s->realtimeState();
      snap.muted = state.muted;
      snap.soloed = state.soloed;
      snap.inputPort = state.inputPort;
      snap.inputChannel = state.inputChannel;
      snap.pluginUid = s->pluginUid;
      snap.gainDb = state.gainDb;
      snap.expressionMapEntityID =
          s->expressionMap ? s->expressionMap->entityID : "";
      if (const auto *bus = findChairBusLocked(chairBusKey(*s))) {
        snap.directOutputBusId = bus->directOutputBusId;
        snap.sends = bus->sends;
      }
      snap.index = i;
      break;
    }
  }
  return snap;
}

MixerStrip *MixerModel::getStrip(const juce::String &id) {
  std::lock_guard<std::mutex> lock(stripsMutex_);
  for (auto &s : strips_) {
    if (s->id == id)
      return s.get();
  }
  return nullptr;
}

std::vector<MixerStrip *> MixerModel::getAllStrips() {
  std::lock_guard<std::mutex> lock(stripsMutex_);
  std::vector<MixerStrip *> result;
  result.reserve(strips_.size());
  for (auto &s : strips_)
    result.push_back(s.get());
  return result;
}

juce::String MixerModel::addGroupBus(const juce::String &name) {
  auto bus = std::make_unique<GroupBus>();
  bus->id = juce::Uuid().toString();
  bus->name = name.trim().isNotEmpty() ? name.trim() : "Group";
  bus->prepareIfNeeded(currentSampleRate_, currentBlockSize_);
  const auto id = bus->id;
  std::lock_guard<std::mutex> lock(stripsMutex_);
  groupBuses_.push_back(std::move(bus));
  commitAudioGraph();
  return id;
}

void MixerModel::insertGroupBusAt(std::shared_ptr<GroupBus> bus, int index) {
  if (!bus || bus->id.isEmpty())
    return;
  bus->prepareIfNeeded(currentSampleRate_, currentBlockSize_);
  std::lock_guard<std::mutex> lock(stripsMutex_);
  index = juce::jlimit(0, static_cast<int>(groupBuses_.size()), index);
  groupBuses_.insert(groupBuses_.begin() + index, std::move(bus));
  commitAudioGraph();
}

bool MixerModel::removeGroupBus(const juce::String &id) {
  auto removed = removeGroupBusKeepAlive(id);
  if (!removed)
    return false;
  std::lock_guard<std::mutex> lock(retiredStripMutex_);
  trashGroupBuses_.push_back(std::move(removed));
  return true;
}

std::shared_ptr<GroupBus>
MixerModel::removeGroupBusKeepAlive(const juce::String &id) {
  std::lock_guard<std::mutex> lock(stripsMutex_);
  const auto found = std::find_if(
      groupBuses_.begin(), groupBuses_.end(),
      [&id](const auto &bus) { return bus->id == id; });
  if (found == groupBuses_.end())
    return nullptr;
  for (auto &chair : chairBuses_) {
    if (chair->directOutputBusId == id)
      chair->directOutputBusId.clear();
    auto &sends = chair->sends;
    sends.erase(std::remove_if(sends.begin(), sends.end(),
                              [&](const auto &send) { return send.busId == id; }), sends.end());
  }
  auto removed = std::move(*found);
  groupBuses_.erase(found);
  commitAudioGraph();
  return removed;
}

int MixerModel::groupBusIndex(const juce::String &id) const {
  std::lock_guard<std::mutex> lock(stripsMutex_);
  for (int index = 0; index < static_cast<int>(groupBuses_.size()); ++index)
    if (groupBuses_[static_cast<std::size_t>(index)]->id == id)
      return index;
  return -1;
}

bool MixerModel::renameGroupBus(const juce::String &id,
                                const juce::String &name) {
  const auto cleaned = name.trim();
  if (cleaned.isEmpty())
    return false;
  std::lock_guard<std::mutex> lock(stripsMutex_);
  for (auto &bus : groupBuses_) {
    if (bus->id == id) {
      bus->name = cleaned;
      return true;
    }
  }
  return false;
}

bool MixerModel::moveGroupBus(const juce::String &id, int newIndex) {
  std::lock_guard<std::mutex> lock(stripsMutex_);
  const auto found = std::find_if(
      groupBuses_.begin(), groupBuses_.end(),
      [&id](const auto &bus) { return bus->id == id; });
  if (found == groupBuses_.end())
    return false;
  const int oldIndex = static_cast<int>(found - groupBuses_.begin());
  newIndex = juce::jlimit(0, static_cast<int>(groupBuses_.size()) - 1,
                         newIndex);
  if (oldIndex == newIndex)
    return true;
  auto bus = std::move(*found);
  groupBuses_.erase(found);
  groupBuses_.insert(groupBuses_.begin() + newIndex, std::move(bus));
  commitAudioGraph();
  return true;
}

bool MixerModel::setGroupBusGain(const juce::String &id, float gainDb) {
  if (auto *bus = getGroupBus(id)) {
    bus->setGainDb(gainDb);
    return true;
  }
  return false;
}

bool MixerModel::setGroupBusMute(const juce::String &id, bool muted) {
  if (auto *bus = getGroupBus(id)) {
    bus->setMuted(muted);
    return true;
  }
  return false;
}

bool MixerModel::setGroupBusSolo(const juce::String &id, bool soloed) {
  if (auto *bus = getGroupBus(id)) {
    bus->setSoloed(soloed);
    return true;
  }
  return false;
}

GroupBus *MixerModel::getGroupBus(const juce::String &id) {
  std::lock_guard<std::mutex> lock(stripsMutex_);
  return findAnyBusLocked(id);
}

GroupBus *MixerModel::findAnyBusLocked(const juce::String &id) const {
  for (auto &bus : groupBuses_)
    if (bus->id == id)
      return bus.get();
  for (auto &bus : chairBuses_)
    if (bus->id == id)
      return bus.get();
  return nullptr;
}

bool MixerModel::isAudioBus(const juce::String &id) const {
  std::lock_guard<std::mutex> lock(stripsMutex_);
  return std::any_of(groupBuses_.begin(), groupBuses_.end(),
                     [&](const auto &bus) { return bus->id == id; });
}

juce::String MixerModel::chairBusKey(const MixerStrip &strip) {
  return strip.chairId.isNotEmpty() ? strip.chairId : "strip:" + strip.id;
}

GroupBus *MixerModel::findChairBusLocked(const juce::String &key) const {
  for (auto &bus : chairBuses_)
    if (bus->chairKey == key)
      return bus.get();
  return nullptr;
}

GroupBus *MixerModel::ensureChairBusLocked(const juce::String &key) {
  if (auto *found = findChairBusLocked(key))
    return found;
  auto bus = std::make_shared<GroupBus>();
  bus->chairKey = key;
  bus->id = chairBusId(key);
  bus->prepareIfNeeded(currentSampleRate_, currentBlockSize_);
  auto *created = bus.get();
  chairBuses_.push_back(std::move(bus));
  if (onChairBusCreated)
    onChairBusCreated(*created);
  return created;
}

GroupBus *MixerModel::ensureChairBus(const juce::String &key) {
  if (key.isEmpty())
    return nullptr;
  std::lock_guard<std::mutex> lock(stripsMutex_);
  return ensureChairBusLocked(key);
}

GroupBus *MixerModel::chairBusFor(const juce::String &chairBusOrLayerId) {
  std::lock_guard<std::mutex> lock(stripsMutex_);
  for (auto &bus : chairBuses_)
    if (bus->id == chairBusOrLayerId)
      return bus.get();
  for (auto &strip : strips_)
    if (strip->id == chairBusOrLayerId)
      return ensureChairBusLocked(chairBusKey(*strip));
  return nullptr;
}

std::vector<GroupBus *> MixerModel::getAllChairBuses() {
  std::lock_guard<std::mutex> lock(stripsMutex_);
  std::vector<GroupBus *> result;
  result.reserve(chairBuses_.size());
  for (auto &bus : chairBuses_)
    result.push_back(bus.get());
  return result;
}

std::vector<GroupBus *> MixerModel::getAllBuses() {
  std::lock_guard<std::mutex> lock(stripsMutex_);
  std::vector<GroupBus *> result;
  result.reserve(groupBuses_.size() + chairBuses_.size());
  for (auto &bus : groupBuses_)
    result.push_back(bus.get());
  for (auto &bus : chairBuses_)
    result.push_back(bus.get());
  return result;
}

std::vector<GroupBus *> MixerModel::getAllGroupBuses() {
  std::lock_guard<std::mutex> lock(stripsMutex_);
  std::vector<GroupBus *> result;
  result.reserve(groupBuses_.size());
  for (auto &bus : groupBuses_)
    result.push_back(bus.get());
  return result;
}

bool MixerModel::setChairBusOutput(const juce::String &chairBusId,
                                   const juce::String &busId) {
  std::lock_guard<std::mutex> lock(stripsMutex_);
  auto *chair = findAnyBusLocked(chairBusId);
  if (!chair || !chair->isChairBus())
    return false;
  if (busId.isNotEmpty() &&
      std::none_of(groupBuses_.begin(), groupBuses_.end(),
                   [&busId](const auto &item) { return item->id == busId; }))
    return false;
  chair->directOutputBusId = busId;
  commitAudioGraph();
  return true;
}

bool MixerModel::setStripDirectOutput(const juce::String &stripId,
                                      const juce::String &busId) {
  auto *chair = chairBusFor(stripId);
  return chair && setChairBusOutput(chair->id, busId);
}

juce::String MixerModel::stripOutputBusId(const juce::String &stripId) const {
  std::lock_guard<std::mutex> lock(stripsMutex_);
  for (const auto &strip : strips_)
    if (strip->id == stripId)
      if (const auto *chair = findChairBusLocked(chairBusKey(*strip)))
        return chair->directOutputBusId;
  return {};
}

std::vector<AudioSend> MixerModel::stripSends(const juce::String &stripId) const {
  std::lock_guard<std::mutex> lock(stripsMutex_);
  for (const auto &strip : strips_)
    if (strip->id == stripId)
      if (const auto *chair = findChairBusLocked(chairBusKey(*strip)))
        return chair->sends;
  return {};
}

void MixerModel::refreshAudioRouting() {
  std::lock_guard<std::mutex> lock(stripsMutex_);
  commitAudioGraph();
}

bool MixerModel::setStripSends(const juce::String &stripId, std::vector<AudioSend> sends) {
  auto *chair = chairBusFor(stripId);
  return chair && setChairBusSends(chair->id, std::move(sends));
}

bool MixerModel::setChairBusSends(const juce::String &chairBusId, std::vector<AudioSend> sends) {
  std::lock_guard<std::mutex> lock(stripsMutex_);
  auto *chair = findAnyBusLocked(chairBusId);
  if (!chair || !chair->isChairBus()) return false;
  std::set<juce::String> ids, destinations;
  for (const auto &send : sends) {
    if (send.id.isEmpty() || !ids.insert(send.id).second ||
        !destinations.insert(send.busId).second || !std::isfinite(send.gainDb) ||
        send.gainDb < -120 || send.gainDb > 12 ||
        std::none_of(groupBuses_.begin(), groupBuses_.end(),
                     [&](const auto &b) { return b->id == send.busId; })) return false;
  }
  if (chair->sends == sends) return false;
  const bool audioChanged = chair->sends.size() != sends.size() ||
      !std::equal(sends.begin(), sends.end(), chair->sends.begin(),
                   [](const auto &a, const auto &b) { return a.sameAudioRoute(b); });
  chair->sends = std::move(sends);
  if (audioChanged) commitAudioGraph(); // A presentation-only edit must not touch DSP.
  return true;
}

juce::String MixerModel::groupBusesToJson() const {
  juce::Array<juce::var> values;
  std::lock_guard<std::mutex> lock(stripsMutex_);
  for (const auto &bus : groupBuses_)
    values.add(bus->toJson());
  return juce::JSON::toString(juce::var(values), true);
}

juce::String MixerModel::chairBusesToJson() const {
  juce::Array<juce::var> values;
  std::lock_guard<std::mutex> lock(stripsMutex_);
  for (const auto &bus : chairBuses_)
    values.add(bus->toJson());
  return juce::JSON::toString(juce::var(values), true);
}

juce::AudioPluginFormatManager &MixerModel::getFormatManager() {
  return formatManager_;
}

int MixerModel::size() const {
  std::lock_guard<std::mutex> lock(stripsMutex_);
  return static_cast<int>(strips_.size());
}

juce::var MixerModel::toVar() const {
  juce::Array<juce::var> arr;
  std::lock_guard<std::mutex> lock(stripsMutex_);
  for (const auto &s : strips_) {
    auto json = s->toJson();
    // A layer's output and sends are its chair bus's (docs/chair-buses.md).
    if (auto *object = json.getDynamicObject())
      object->setProperty("chairBusId", chairBusId(chairBusKey(*s)));
    arr.add(json);
  }
  return juce::var(arr);
}

juce::String MixerModel::toJson() const {
  return juce::JSON::toString(toVar(), true);
}

juce::var MixerModel::meterLevels() const {
  auto *result = new juce::DynamicObject();
  auto *strips = new juce::DynamicObject();
  auto *buses = new juce::DynamicObject();
  auto *stereoStrips = new juce::DynamicObject();
  auto *stereoBuses = new juce::DynamicObject();
  result->setProperty("stereoStrips", juce::var(stereoStrips));
  result->setProperty("stereoBuses", juce::var(stereoBuses));
  auto *stereoChairs = new juce::DynamicObject();
  result->setProperty("stereoChairs", juce::var(stereoChairs));
  result->setProperty("master", masterAudio_.meter().toJson());
  result->setProperty("loudness", masterAudio_.loudness().toJson());
  result->setProperty("strips", juce::var(strips));
  result->setProperty("buses", juce::var(buses));
  // This is the message-thread collection lock, never acquired by rendering.
  std::lock_guard<std::mutex> lock(stripsMutex_);
  for (const auto &strip : strips_) {
    juce::Array<juce::var> levels;
    levels.add(static_cast<double>(strip->peakDb()));
    levels.add(static_cast<double>(strip->peakHoldDb()));
    strips->setProperty(strip->id, juce::var(levels));
    stereoStrips->setProperty(strip->id, strip->meter().toJson());
  }
  for (const auto &bus : groupBuses_) {
    juce::Array<juce::var> levels;
    levels.add(static_cast<double>(bus->peakDb()));
    levels.add(static_cast<double>(bus->peakHoldDb()));
    buses->setProperty(bus->id, juce::var(levels));
    stereoBuses->setProperty(bus->id, bus->meter().toJson());
  }
  // Chair bus meters, by chair bus ID, for the chair strip.
  for (const auto &bus : chairBuses_)
    stereoChairs->setProperty(bus->id, bus->meter().toJson());
  result->setProperty("masterPeakDb", static_cast<double>(masterAudio_.peakDb()));
  return juce::var(result);
}

juce::var MixerModel::pluginTimings(double now) {
  juce::Array<juce::var> rows;
  // Collection ownership is message-thread only; audio never takes this lock.
  std::lock_guard<std::mutex> lock(stripsMutex_);
  for (const auto &strip : strips_) {
    const auto owner = strip->layerName + " / " + strip->library +
                       " [" + strip->id + "]";
    strip->appendPluginTimings(rows, owner, now);
  }
  for (const auto &bus : groupBuses_)
    bus->audioEngine().appendPluginTimings(rows, "Bus: " + bus->name, now);
  for (const auto &bus : chairBuses_)
    bus->audioEngine().appendPluginTimings(rows, "Chair bus: " + bus->chairKey, now);
  masterAudio_.appendPluginTimings(rows, now);
  return juce::var(rows);
}

double MixerModel::maximumPathLatencyMs() const {
  auto graph = audioGraph_.read();
  double longest = 0;
  if (graph.get()) for (const auto &route : graph.get()->stripRoutes) {
    const auto path = route.strip->audioEngine().latencyMs() +
        1000.0 * route.downstreamLatency / currentSampleRate_.load();
    longest = std::max(longest, path);
  }
  return longest + masterAudio_.latencyMs();
}

void MixerModel::capturePluginStateCachesForSave() {
  // Keep the capture coherent and report its total duration as one control
  // pause. Nested HostedPluginSlot gates are recursive on this thread.
  AudioProcessingGate::Control control;
  std::lock_guard<std::mutex> lock(stripsMutex_);
  for (const auto &strip : strips_) {
    strip->refreshPluginStateCache();
    strip->audioEngine().capturePluginStateCaches();
  }
  for (const auto &bus : groupBuses_)
    bus->audioEngine().capturePluginStateCaches();
  for (const auto &bus : chairBuses_)
    bus->audioEngine().capturePluginStateCaches();
  masterAudio_.capturePluginStateCaches();
}

void MixerModel::processBlock(juce::AudioBuffer<float> &audioBuffer,
                              double currentTime, BusPrintCapture *capture,
                              StreamFrame streamFrame) {
  AudioProcessingGate::Render render;
  if (!render) { audioBuffer.clear(); return; }
  if (audioBuffer.getNumSamples() <= 0 || audioBuffer.getNumSamples() > currentBlockSize_) {
    audioBuffer.clear();
    return;
  }
  auto graphRead = audioGraph_.read();
  auto *graph = graphRead.get();
  if (!graph)
    return;
  // Buses and Master see this block's score position; each strip names its
  // own latency-advanced one (docs/host-transport.md).
  TransportPlayHead::BlockScope transportBlock(
      currentTime, currentSampleRate_.load(std::memory_order_relaxed),
      audioBuffer.getNumSamples(), streamFrame);

  // Pre-compute whether any strip is soloed
  bool anySoloed = false;
  for (const auto &route : graph->stripRoutes) {
    if (route.strip->isSoloed()) {
      anySoloed = true;
      break;
    }
  }

  bool anyBusSoloed = false;
  for (auto *bus : graph->groupBuses) {
    bus->beginBlock(audioBuffer.getNumSamples());
    anyBusSoloed |= bus->isSoloed();
  }
  bool anyChairSoloed = false;
  for (auto &chair : graph->chairRoutes) {
    chair.bus->beginBlock(audioBuffer.getNumSamples());
    anyChairSoloed |= chair.bus->isSoloed();
  }

  if (renderPool_.count() > 1 && graph->stripRoutes.size() > 1) {
    struct Block {
      ActiveAudioGraph &graph;
      double time;
      int frames;
      bool anySoloed;
      StreamFrame streamFrame;
    } block{*graph, currentTime, audioBuffer.getNumSamples(), anySoloed, streamFrame};
    const auto renderStrip = [](void *context, size_t index) {
      auto &b = *static_cast<Block *>(context);
      auto &route = b.graph.stripRoutes[index];
      juce::AudioBuffer<float> scratch(route.scratch.getArrayOfWritePointers(), 2, b.frames);
      scratch.clear();
      route.strip->processBlock(scratch, b.time, b.anySoloed, true, nullptr, b.streamFrame);
    };
    const auto helperPluginMs = renderPool_.process(graph->stripRoutes.size(), &block,
                                                   renderStrip, render);
    PluginRenderDiagnostics::addBlockWork(helperPluginMs);
  } else {
    for (auto &route : graph->stripRoutes) {
      juce::AudioBuffer<float> scratch(route.scratch.getArrayOfWritePointers(), 2,
                                       audioBuffer.getNumSamples());
      scratch.clear();
      route.strip->processBlock(scratch, currentTime, anySoloed, true, nullptr, streamFrame);
    }
  }

  // Layers sum into their chair bus in stable strip order.
  const int frames = audioBuffer.getNumSamples();
  for (const auto &route : graph->stripRoutes) {
    auto &input = graph->chairRoutes[route.chairIndex].bus->inputBuffer();
    for (int channel = 0; channel < 2; ++channel)
      input.addFrom(channel, 0, route.scratch, channel, 0, frames);
  }

  // Each chair bus then fans out to its output and sends. Soloing an audio bus
  // keeps the sends of chairs routed to it audible (solo-safe returns);
  // soloing a return alone auditions its wet signal. Other chairs cannot leak
  // through shared returns.
  for (size_t i = 0; i < graph->groupBuses.size(); ++i)
    graph->busAudible[i] = !anyBusSoloed || graph->groupBuses[i]->isSoloed();
  const double rate = currentSampleRate_.load(std::memory_order_relaxed);
  const auto scoreAhead = [rate](int latencySamples) {
    return rate > 0.0 ? 1000.0 * latencySamples / rate : 0.0;
  };
  for (auto &chair : graph->chairRoutes) {
    // A chair rack's input is its layers' output, still ahead of the score
    // by the rack's own latency and everything after it.
    const int chairAhead = chair.bus->audioEngine().latencySamples() + chair.downstreamLatency;
    TransportPlayHead::BlockScope chairBlock(currentTime + scoreAhead(chairAhead), rate,
                                             frames, streamFrame.ahead(chairAhead));
    const bool chairAudible = !anyChairSoloed || chair.bus->isSoloed();
    auto *preFaderTap = chair.preFaderScratch.getNumChannels() ? &chair.preFaderScratch : nullptr;
    juce::AudioBuffer<float> tap;
    if (preFaderTap)
      tap.setDataToReferTo(preFaderTap->getArrayOfWritePointers(), 2, frames);
    chair.bus->processInPlace(frames, chairAudible, preFaderTap ? &tap : nullptr);
    const auto &output = chair.bus->inputBuffer();
    const bool selectedSource = chair.destination && chair.destination->isSoloed();
    const bool directAudible = !anyBusSoloed || selectedSource;
    auto &destination = chair.destination ? chair.destination->inputBuffer() : audioBuffer;
    chair.delay->addTo(destination, output, frames, directAudible ? 1.0f : 0.0f);
    for (const auto &send : chair.sends) {
      const bool audible = send.enabled && (!anyBusSoloed || selectedSource || send.destination->isSoloed());
      send.delay->addTo(send.destination->inputBuffer(), send.preFader ? tap : output,
                        frames, audible ? send.gain : 0.0f);
      if (audible)
        graph->busAudible[send.destinationIndex] = true;
    }
  }
  for (size_t i = 0; i < graph->groupBuses.size(); ++i) {
    auto *bus = graph->groupBuses[i];
    // Chair outputs and sends arrive aligned to this rack's latency.
    const int busAhead = bus->audioEngine().latencySamples();
    TransportPlayHead::BlockScope busBlock(currentTime + scoreAhead(busAhead), rate, frames,
                                           streamFrame.ahead(busAhead));
    bus->processTo(audioBuffer, graph->busAudible[i],
                   capture ? capture->targetFor(bus->id) : nullptr);
  }

  if (capture)
    capture->latencyChanged = capture->masterLatency != masterAudio_.latencySamples();

  masterAudio_.processBlock(audioBuffer);
}

void MixerModel::decayMeters(double seconds) {
  const double rate = currentSampleRate_.load(std::memory_order_relaxed);
  const int frames = static_cast<int>(juce::jlimit(0.0, 1.0, seconds) * rate);
  if (frames <= 0) return;
  // Same lifetime rules as processBlock; meters are written only here and
  // there, both on the render thread.
  AudioProcessingGate::Render render;
  if (!render) return;
  auto graphRead = audioGraph_.read();
  if (auto *graph = graphRead.get()) {
    for (auto &route : graph->stripRoutes) route.strip->meter().process(nullptr, frames, rate);
    for (auto &chair : graph->chairRoutes) chair.bus->meter().process(nullptr, frames, rate);
    for (auto *bus : graph->groupBuses) bus->meter().process(nullptr, frames, rate);
  }
  masterAudio_.meter().process(nullptr, frames, rate);
}

void MixerModel::prepareToPlay(double sampleRate, int blockSize) {
  AudioProcessingGate::Control control;
  std::lock_guard<std::mutex> lock(stripsMutex_);
  currentSampleRate_ = sampleRate;
  currentBlockSize_ = blockSize;
  for (auto &strip : strips_) {
    strip->prepareToPlay(sampleRate, blockSize);
  }
  for (auto &bus : groupBuses_)
    bus->prepareToPlay(sampleRate, blockSize);
  for (auto &bus : chairBuses_)
    bus->prepareToPlay(sampleRate, blockSize);
  masterAudio_.prepareToPlay(sampleRate, blockSize);
  commitAudioGraph(true); // Device changes also reset compensation histories.
  renderPool_.configure(renderWorkers_.load(), sampleRate, blockSize);
}

void MixerModel::setRenderWorkerCount(int count) {
  AudioProcessingGate::Control control;
  renderWorkers_.store(ParallelRenderPool::validCount(count));
  renderPool_.configure(renderWorkers_.load(), currentSampleRate_.load(), currentBlockSize_);
}

void MixerModel::routeNoteEvent(int port, int channel,
                                const juce::MidiMessage &msg,
                                double triggerTime) {
  auto graphRead = audioGraph_.read();
  auto *graph = graphRead.get();
  if (!graph)
    return;

  for (const auto &route : graph->stripRoutes) {
    auto *strip = route.strip;
    if (strip->matchesInput(port, channel)) {
      strip->addDelayedMessage(triggerTime, msg);
    }
  }
}

void MixerModel::routeCCEvent(int port, int channel,
                              const juce::MidiMessage &msg) {
  auto graphRead = audioGraph_.read();
  auto *graph = graphRead.get();
  if (!graph)
    return;

  double now = juce::Time::getMillisecondCounterHiRes();
  for (const auto &route : graph->stripRoutes) {
    auto *strip = route.strip;
    if (strip->matchesInput(port, channel)) {
      strip->addDelayedMessage(now, msg);
    }
  }
}

juce::MidiMessage
MixerModel::instructionToMidi(const fiddle::MidiInstruction &instr,
                              int noteChannel) {
  int ch = instr.channel() > 0 ? instr.channel() : noteChannel;
  switch (instr.type()) {
  case fiddle::MidiInstruction::CC:
    return juce::MidiMessage::controllerEvent(ch, instr.param1(),
                                              instr.param2());
  case fiddle::MidiInstruction::KEY_SWITCH:
    return juce::MidiMessage::noteOn(ch, instr.param1(),
                                     (juce::uint8)instr.param2());
  case fiddle::MidiInstruction::PROGRAM_CHANGE:
    return juce::MidiMessage::programChange(ch, instr.param1());
  case fiddle::MidiInstruction::PITCH_BEND:
    return juce::MidiMessage::pitchWheel(ch, (instr.param1() << 7) |
                                                 instr.param2());
  case fiddle::MidiInstruction::CHANNEL_PRESSURE:
    return juce::MidiMessage::channelPressureChange(ch, instr.param1());
  case fiddle::MidiInstruction::NOTE_ON:
    return juce::MidiMessage::noteOn(ch, instr.param1(), (juce::uint8)instr.param2());
  case fiddle::MidiInstruction::NOTE_OFF:
    return juce::MidiMessage::noteOff(ch, instr.param1(), (juce::uint8)instr.param2());
  default:
    return juce::MidiMessage(); // empty
  }
}

void MixerModel::captureInstruction(MidiCaptureLog &log, double timeMs,
                                    const fiddle::MidiInstruction &instr,
                                    int noteChannel,
                                    const juce::String &label) {
  int ch = instr.channel() > 0 ? instr.channel() : noteChannel;
  switch (instr.type()) {
  case fiddle::MidiInstruction::CC:
    log.record(timeMs, ch, CapturedMidiEvent::CC, instr.param1(),
               instr.param2(), label);
    break;
  case fiddle::MidiInstruction::KEY_SWITCH:
  case fiddle::MidiInstruction::NOTE_ON:
    log.record(timeMs, ch, CapturedMidiEvent::NoteOn, instr.param1(),
               instr.param2(), label);
    break;
  case fiddle::MidiInstruction::NOTE_OFF:
    log.record(timeMs, ch, CapturedMidiEvent::NoteOff, instr.param1(),
               instr.param2(), label);
    break;
  case fiddle::MidiInstruction::PROGRAM_CHANGE:
    log.record(timeMs, ch, CapturedMidiEvent::ProgramChange, instr.param1(), 0,
               label);
    break;
  default:
    break;
  }
}

namespace {
// Dorico's note as it reached the mixer, before any layer changed it.
MixerStrip::NoteIdentity noteIdentity(const fiddle::Note &note) {
  return {note.id(), note.channel(), note.note_number()};
}
} // namespace

void MixerModel::routeAnnotatedNoteOn(int port, int channel, fiddle::Note &inputNote,
                                      double triggerTimeMs) {
  // ── Read tonal context from the harmonic analysis service ─────────────
  // The service is fed by MainComponent (onNoteEvent), so we just read.
  TonalContext tonalCtx;
  if (harmonicService_) {
    TonalContext keyCtx = harmonicService_->getContext();
    tonalCtx = HarmonicAnalysisService::annotateNote(
        keyCtx, static_cast<int>(inputNote.note_number()));
  }

  auto graphRead = audioGraph_.read();
  auto *graph = graphRead.get();
  if (!graph)
    return;

  // Preserve Dorico's structured input before any strip-specific Lua or
  // expression-map annotator mutates the shared Note.
  const auto incomingRecord =
      makeIncomingNoteRecord(inputNote, currentSampleRate_, false);

  for (auto *strip : graph->strips) {
    if (!strip->matchesInput(port, channel))
      continue;

    auto midiLock = strip->lockMidiState();
    // Each layer gets the same original input, not a previous layer's mutation.
    auto note = inputNote;
    // Run the annotator — it populates note.pre_note() and during_note()
    AnnotatorContext ctx;
    ctx.stripChannel = channel + 1; // convert 0-based to 1-based
    ctx.currentTimeMs = triggerTimeMs;
    ctx.sampleRate = currentSampleRate_;
    ctx.tonalContext = tonalCtx; // inject tonal context
    ctx.tempoBpm = tempoBpm();
    ctx.doricoDurationPercents = doricoDurationPercents();
    ctx.doricoSwitchLeadTicks = doricoSwitchLeadTicks_.load(std::memory_order_relaxed);
    ctx.doricoDynamics = doricoDynamics();
    ctx.layerDynamics = strip->expressionMap
                            ? strip->expressionMap->dynamicsOverrides.over(ctx.doricoDynamics)
                            : ctx.doricoDynamics;
    ctx.isUnpitched = strip->percussionMap != nullptr;
    strip->annotator->onNoteStart(note, ctx);
    // A switch's millisecondsBefore moves the note and its MIDI earlier.
    const double startMs = triggerTimeMs + strip->annotator->noteStartOffsetMs();

    // The inspector always receives the input note. If this strip has an
    // expression map, enrich it with the resolver's decision and MIDI output.
    auto stripInput = incomingRecord;
    stripInput.expressionMapAssigned = strip->expressionMap != nullptr;
    strip->pushAnnotation(mergeNoteInspection(
        stripInput, strip->annotator->lastAnnotationRecord()));
    if (strip->annotator->noteSuppressed())
      continue; // e.g. no percussion-map entry covers it

    // ── Latching keyswitches: release old, latch new ──────────────
    // Collect the new keyswitch notes from pre_note instructions
    std::set<MixerStrip::HeldKS> newKS;
    double newKSMs = startMs; // when the first new keyswitch goes
    for (const auto &instr : note.pre_note()) {
      if (instr.type() == fiddle::MidiInstruction::KEY_SWITCH) {
        int ch = instr.channel() > 0 ? instr.channel() : (int)note.channel();
        newKS.insert({ch, instr.param1()});
        newKSMs = std::min(newKSMs, startMs + instr.delay_ms());
      }
    }

    // Schedule pre_note instructions first (new keyswitches before releasing
    // old)
    for (const auto &instr : note.pre_note()) {
      double t = startMs + instr.delay_ms();
      juce::MidiMessage msg = instructionToMidi(instr, (int)note.channel());
      strip->addDelayedMessage(t, msg);
      captureInstruction(strip->emittedCapture, t, instr, (int)note.channel());
    }

    // Release keyswitches that are no longer needed (after new ones are sent)
    if (!newKS.empty()) {
      for (const auto &old : strip->heldKeyswitchNotes) {
        if (newKS.find(old) == newKS.end()) {
          // Same time as the new keyswitches, after them in send order.
          double releaseTime = newKSMs;
          strip->addDelayedMessage(
              releaseTime, juce::MidiMessage::noteOff(
                               old.channel, old.noteNumber, (juce::uint8)64));
          strip->emittedCapture.record(releaseTime, old.channel,
                                       CapturedMidiEvent::NoteOff,
                                       old.noteNumber, 64);
        }
      }
      strip->heldKeyswitchNotes = newKS;
    }

    // Schedule during_note instructions before noteOn (matches Dorico ordering)
    for (const auto &instr : note.during_note()) {
      double t = startMs + instr.delay_ms();
      juce::MidiMessage msg = instructionToMidi(instr, (int)note.channel());
      strip->addDelayedMessage(t, msg);
      captureInstruction(strip->emittedCapture, t, instr, (int)note.channel());
      // Track any keyswitches in during_note too
      if (instr.type() == fiddle::MidiInstruction::KEY_SWITCH) {
        int ch = instr.channel() > 0 ? instr.channel() : (int)note.channel();
        strip->heldKeyswitchNotes.insert({ch, instr.param1()});
      }
    }

    // Schedule the noteOn itself
    juce::MidiMessage noteOnMsg =
        juce::MidiMessage::noteOn((int)note.channel(), (int)note.note_number(),
                                  (juce::uint8)note.start_velocity());
    strip->scheduleNoteOn(startMs, noteOnMsg);
    strip->emittedCapture.record(
        startMs, (int)note.channel(), CapturedMidiEvent::NoteOn,
        (int)note.note_number(), (int)note.start_velocity());

    // A note with a longest length (a script's max_length_ms) gets its
    // note-off now; Dorico's can only bring it earlier (routeAnnotatedNoteOff).
    const double noteOffMs = strip->annotator->scheduledNoteOffMs();
    if (noteOffMs > 0) {
      const double noteOffTime = strip->scheduleCappedNoteOff(
          noteIdentity(inputNote), startMs + noteOffMs,
          juce::MidiMessage::noteOff((int)note.channel(), (int)note.note_number(), (juce::uint8)64));
      strip->emittedCapture.record(noteOffTime, (int)note.channel(),
                                   CapturedMidiEvent::NoteOff,
                                   (int)note.note_number(), 64);
    }
  }
}

void MixerModel::routeAnnotatedNoteOff(int port, int channel,
                                       fiddle::Note &inputNote,
                                       double triggerTimeMs) {
  // Note removal from the HMM is handled internally by the
  // HarmonicAnalysisService (via onNoteEvent called from MainComponent).
  // No action needed here.

  auto graphRead = audioGraph_.read();
  auto *graph = graphRead.get();
  if (!graph)
    return;

  for (auto *strip : graph->strips) {
    if (!strip->matchesInput(port, channel))
      continue;

    auto midiLock = strip->lockMidiState();
    auto note = inputNote;
    // Run the annotator — it populates note.post_note() and durationAdjustMs()
    AnnotatorContext ctx;
    ctx.stripChannel = channel + 1;
    ctx.currentTimeMs = triggerTimeMs;
    ctx.sampleRate = currentSampleRate_;
    ctx.tempoBpm = tempoBpm();
    ctx.doricoDurationPercents = doricoDurationPercents();
    ctx.doricoSwitchLeadTicks = doricoSwitchLeadTicks_.load(std::memory_order_relaxed);
    ctx.doricoDynamics = doricoDynamics();
    strip->annotator->onNoteEnd(note, ctx);
    if (strip->annotator->noteSuppressed())
      continue; // its note-on was withheld

    // Update the last annotation record with duration info
    if (!strip->recentAnnotations_.empty()) {
      strip->recentAnnotations_.back().durationAdjustMs =
          strip->annotator->durationAdjustMs();
    }

    // Apply duration adjustment (negative = early noteOff, positive = late)
    const double requestedOffMs = triggerTimeMs + strip->annotator->durationAdjustMs();

    // Determine the switch label from the most recent annotation
    juce::String switchLabel;
    if (!strip->recentAnnotations_.empty()) {
      const auto &baseName = strip->recentAnnotations_.back().baseSwitchName;
      if (!baseName.empty())
        switchLabel = juce::String(baseName);
    }

    // Schedule the noteOff at adjusted time (with switch label, matching
    // Dorico). A capped note's note-off is already scheduled: this one only
    // moves it earlier.
    double adjustedTime = 0.0;
    if (const auto capped = strip->finishCappedNote(noteIdentity(inputNote), requestedOffMs)) {
      adjustedTime = *capped;
    } else {
      juce::MidiMessage noteOffMsg = juce::MidiMessage::noteOff(
          (int)note.channel(), (int)note.note_number(), (juce::uint8)64);
      // Ends before a later note of the same pitch on this layer.
      adjustedTime = strip->scheduleNoteOff(requestedOffMs, noteOffMsg);
      strip->emittedCapture.record(adjustedTime, (int)note.channel(),
                                   CapturedMidiEvent::NoteOff,
                                   (int)note.note_number(), 64, switchLabel);
    }

    // Schedule post_note instructions (relative to adjusted noteOff time)
    for (const auto &instr : note.post_note()) {
      double t = adjustedTime + instr.delay_ms();
      juce::MidiMessage msg = instructionToMidi(instr, (int)note.channel());
      strip->addDelayedMessage(t, msg);
      captureInstruction(strip->emittedCapture, t, instr, (int)note.channel());
      // Track any keyswitches in post_note as latched
      if (instr.type() == fiddle::MidiInstruction::KEY_SWITCH) {
        int ch = instr.channel() > 0 ? instr.channel() : (int)note.channel();
        strip->heldKeyswitchNotes.insert({ch, instr.param1()});
      }
    }
  }
}

double MixerModel::tempoBpm() const {
  return harmonicService_ ? harmonicService_->currentBpmSnapshot() : 120.0;
}

void MixerModel::transportStarted(double triggerTimeMs) {
  auto graphRead = audioGraph_.read();
  auto *graph = graphRead.get();
  if (!graph)
    return;

  for (auto *strip : graph->strips) {
    if (strip->inputChannel() < 0)
      continue; // unassigned: receives no Dorico notes
    AnnotatorContext ctx;
    ctx.stripChannel = strip->inputChannel() + 1;
    ctx.currentTimeMs = triggerTimeMs;
    ctx.sampleRate = currentSampleRate_;
    ctx.tempoBpm = tempoBpm();
    ctx.doricoDurationPercents = doricoDurationPercents();
    ctx.doricoSwitchLeadTicks = doricoSwitchLeadTicks_.load(std::memory_order_relaxed);
    ctx.doricoDynamics = doricoDynamics();
    auto midiLock = strip->lockMidiState();
    std::vector<fiddle::MidiInstruction> init;
    strip->annotator->onTransportStart(ctx, init);
    for (const auto &instr : init) {
      strip->addDelayedMessage(triggerTimeMs, instructionToMidi(instr, ctx.stripChannel));
      captureInstruction(strip->emittedCapture, triggerTimeMs, instr, ctx.stripChannel);
    }
  }
}

void MixerModel::releaseAllKeyswitches(double triggerTimeMs) {
  auto graphRead = audioGraph_.read();
  auto *graph = graphRead.get();
  if (!graph)
    return;

  for (auto *strip : graph->strips) {
    auto midiLock = strip->lockMidiState();
    for (const auto &ks : strip->heldKeyswitchNotes) {
      juce::MidiMessage noteOffMsg = juce::MidiMessage::noteOff(
          ks.channel, ks.noteNumber, (juce::uint8)64);
      strip->addDelayedMessage(triggerTimeMs, noteOffMsg);
      strip->emittedCapture.record(triggerTimeMs, ks.channel,
                                   CapturedMidiEvent::NoteOff, ks.noteNumber,
                                   64);
    }
    strip->heldKeyswitchNotes.clear();
  }
}

void MixerModel::gracefulStop(const std::vector<fiddle::Note> &activeNotes,
                              double releaseMs,
                              const std::map<int, uint8_t> &channelCC1) {
  auto graphRead = audioGraph_.read();
  auto *graph = graphRead.get();
  if (!graph)
    return;

  releaseMs = juce::jmax(0.0, releaseMs);
  const double now = juce::Time::getMillisecondCounterHiRes();

  // 1. Clear all pending delayed messages
  for (auto *strip : graph->strips) {
    strip->clearDelayedMessages();
  }

  // 2. Release latched keyswitches immediately
  for (auto *strip : graph->strips) {
    auto midiLock = strip->lockMidiState();
    for (const auto &ks : strip->heldKeyswitchNotes) {
      strip->addDelayedMessage(
          0.0, juce::MidiMessage::noteOff(ks.channel, ks.noteNumber,
                                          (juce::uint8)64));
    }
    strip->heldKeyswitchNotes.clear();
  }

  // 3. Ramp CC1 (expression) down to 0 over the release window.
  //    Notes stay sounding so the ramp audibly fades them out.
  constexpr int kRampSteps = 10;
  const double stepMs = releaseMs / kRampSteps;

  // Collect unique (port, channel_0based) pairs from active notes
  std::set<std::pair<int, int>> activeChannels;
  for (const auto &note : activeNotes) {
    activeChannels.insert({(int)note.port(), (int)note.channel() - 1});
  }

  for (const auto &[port, ch0] : activeChannels) {
    int ch1 = ch0 + 1; // 1-based for MIDI messages and CC lookup
    auto it = channelCC1.find(ch1);
    int startVal = (it != channelCC1.end()) ? (int)it->second : 127;
    if (startVal <= 0)
      continue;

    for (int i = 1; i <= kRampSteps; ++i) {
      const int val = startVal - (startVal * i / kRampSteps);
      const double t = now + (stepMs * i);
      for (auto *strip : graph->strips) {
        if (strip->matchesInput(port, ch0)) {
          strip->addDelayedMessage(
              t, juce::MidiMessage::controllerEvent(ch1, 1, val));
        }
      }
    }
  }

  // 4. Send note-OFF for each active note after ramp completes
  const double noteOffTime = now + releaseMs;
  for (const auto &note : activeNotes) {
    int port = (int)note.port();
    int channel = (int)note.channel() - 1; // Dorico 1-based → 0-based
    for (auto *strip : graph->strips) {
      if (strip->matchesInput(port, channel)) {
        strip->addDelayedMessage(
            noteOffTime, juce::MidiMessage::noteOff((int)note.channel(),
                                                    (int)note.note_number(),
                                                    (juce::uint8)64));
      }
    }
  }

  // 5. Schedule All Sound Off + Reset Controllers shortly after note-offs
  const double killTime = noteOffTime + 50.0;
  for (auto *strip : graph->strips) {
    for (int ch = 1; ch <= 16; ++ch) {
      strip->addDelayedMessage(killTime, juce::MidiMessage::allSoundOff(ch));
      strip->addDelayedMessage(killTime,
                               juce::MidiMessage::allControllersOff(ch));
    }
  }
}

void MixerModel::routeAnnotatedCC(int port, int channel,
                                  const fiddle::MidiEvent &event,
                                  const juce::MidiMessage &msg,
                                  double triggerTimeMs) {
  auto graphRead = audioGraph_.read();
  auto *graph = graphRead.get();
  if (!graph)
    return;

  // Scripts see the key and chord (docs/lua-scripts.md).
  const TonalContext tonalCtx = harmonicService_ ? harmonicService_->getContext() : TonalContext{};

  for (auto *strip : graph->strips) {
    if (!strip->matchesInput(port, channel))
      continue;

    AnnotatorContext ctx;
    ctx.stripChannel = channel + 1;
    ctx.currentTimeMs = triggerTimeMs;

    ctx.sampleRate = currentSampleRate_;
    ctx.tempoBpm = tempoBpm();
    ctx.doricoDurationPercents = doricoDurationPercents();
    ctx.doricoSwitchLeadTicks = doricoSwitchLeadTicks_.load(std::memory_order_relaxed);
    ctx.doricoDynamics = doricoDynamics();
    ctx.tonalContext = tonalCtx;
    auto midiLock = strip->lockMidiState();
    const double t = triggerTimeMs + strip->annotator->controllerOffsetMs();

    // A layer's scripts may change or drop a controller before the rest of
    // its chain sees it.
    const fiddle::MidiEvent *seen = &event;
    fiddle::MidiEvent changed;
    juce::MidiMessage out = msg;
    int outChannel = channel + 1;
    if (event.has_cc()) {
      int number = (int)event.cc().controller_number();
      int value = (int)event.cc().controller_value();
      if (!strip->annotator->transformCC(number, value, outChannel, ctx))
        continue;
      number = std::clamp(number, 0, 127);
      value = std::clamp(value, 0, 127);
      outChannel = std::clamp(outChannel, 1, 16);
      if (number != (int)event.cc().controller_number() ||
          value != (int)event.cc().controller_value() || outChannel != channel + 1) {
        changed = event;
        changed.set_channel((uint32_t)outChannel);
        changed.mutable_cc()->set_controller_number((uint32_t)number);
        changed.mutable_cc()->set_controller_value((uint32_t)value);
        seen = &changed;
        out = juce::MidiMessage::controllerEvent(outChannel, number, value);
      }
    }

    if (strip->annotator->onCC(*seen, ctx)) {
      strip->addDelayedMessage(t, out);
      if (seen->has_cc()) {
        strip->emittedCapture.record(t, outChannel,
                                     CapturedMidiEvent::CC,
                                     (int)seen->cc().controller_number(),
                                     (int)seen->cc().controller_value());
      }
    } else {
      std::vector<fiddle::MidiInstruction> replacements;
      strip->annotator->translateCC(*seen, ctx, replacements);
      for (const auto &instr : replacements) {
        strip->addDelayedMessage(t, instructionToMidi(instr, outChannel));
        captureInstruction(strip->emittedCapture, t, instr, outChannel);
      }
    }
  }
}

void MixerModel::recordIncomingMidi(int port, int channel,
                                    CapturedMidiEvent::Type type, int p1,
                                    int p2, double timeMs) {
  auto graphRead = audioGraph_.read();
  auto *graph = graphRead.get();
  if (!graph)
    return;

  for (auto *strip : graph->strips) {
    if (!strip->matchesInput(port, channel))
      continue;

    auto midiLock = strip->lockMidiState();
    // Feed event to the incoming switch tracker (if present)
    if (strip->incomingTracker)
      strip->incomingTracker->onMidi(type, p1, p2, timeMs);

    // For NoteOff of real notes, resolve matching switch names
    juce::String label;
    if (type == CapturedMidiEvent::NoteOff && strip->incomingTracker &&
        !strip->incomingTracker->isKeyswitch(p1)) {
      auto names = strip->incomingTracker->resolveNoteOff(p1, timeMs);
      for (size_t i = 0; i < names.size(); ++i) {
        if (i > 0)
          label += "|";
        label += juce::String(names[i]);
      }
    }

    strip->incomingCapture.record(timeMs, channel + 1, type, p1, p2, label);
  }
}

void MixerModel::allNotesOff() {
  auto graphRead = audioGraph_.read();
  auto *graph = graphRead.get();
  if (!graph)
    return;

  for (auto *strip : graph->strips) {
    strip->allNotesOff();
  }
}

void MixerModel::panicStrips(int port, int channel) {
  auto graphRead = audioGraph_.read();
  auto *graph = graphRead.get();
  if (!graph)
    return;

  for (auto *strip : graph->strips) {
    if (strip->matchesInput(port, channel)) {
      strip->allNotesOff();
    }
  }
}

bool MixerModel::setStripMute(const juce::String &id, bool mute) {
  std::lock_guard<std::mutex> lock(stripsMutex_);
  for (auto &s : strips_) {
    if (s->id == id) {
      s->setMuted(mute);
      return true;
    }
  }
  return false;
}

bool MixerModel::setStripSolo(const juce::String &id, bool solo) {
  std::lock_guard<std::mutex> lock(stripsMutex_);
  for (auto &s : strips_) {
    if (s->id == id) {
      s->setSoloed(solo);
      return true;
    }
  }
  return false;
}

void MixerModel::syncStripsToInstruments(
    const MasterInstrumentList &masterList) {
  // Build expected set from the channel map, which uses persistent
  // assignments for port/channel (not flat-index recomputation).
  struct Entry {
    int port;
    int channel;
    juce::String label;
    juce::String family;
    bool isSolo;
  };
  std::vector<Entry> expected;
  std::set<std::pair<int, int>> expectedSet;

  juce::String mapJson = masterList.getChannelMapAsJson();
  auto parsed = juce::JSON::parse(mapJson);
  if (auto *arr = parsed.getArray()) {
    for (const auto &item : *arr) {
      if (auto *obj = item.getDynamicObject()) {
        int port = (int)obj->getProperty("port");
        int ch = (int)obj->getProperty("channel");

        // Skip the reserved metronome channel (port 0, channel 0).
        // It is a tempo-analysis signal, not an audio instrument.
        if (port == 0 && ch == 0)
          continue;

        juce::String label = obj->getProperty("label").toString();
        juce::String family = obj->getProperty("family").toString();
        bool solo = (bool)obj->getProperty("isSolo");
        expected.push_back({port, ch, label, family, solo});
        expectedSet.insert({port, ch});
      }
    }
  }

  std::unique_lock<std::mutex> lock(stripsMutex_);
  std::vector<std::shared_ptr<MixerStrip>> removedStrips;

  // Remove strips whose port/channel is no longer in the expected set
  for (auto it = strips_.begin(); it != strips_.end();) {
    const auto state = (*it)->realtimeState();
    auto key = std::make_pair(state.inputPort, state.inputChannel);
    if (expectedSet.find(key) == expectedSet.end()) {
      removedStrips.push_back(std::move(*it));
      it = strips_.erase(it);
    } else {
      ++it;
    }
  }
  // Build a lookup from port/channel to expected entry
  std::map<std::pair<int, int>, const Entry *> expectedMap;
  for (const auto &e : expected)
    expectedMap[{e.port, e.channel}] = &e;

  // Update family/name on existing strips and build existing set
  std::set<std::pair<int, int>> existingSet;
  for (auto &s : strips_) {
    const auto state = s->realtimeState();
    auto key = std::make_pair(state.inputPort, state.inputChannel);
    existingSet.insert(key);
    auto it2 = expectedMap.find(key);
    if (it2 != expectedMap.end()) {
      s->family = it2->second->family;
      s->isSolo = it2->second->isSolo;
    }
  }

  // Add strips for new instruments
  for (const auto &entry : expected) {
    auto key = std::make_pair(entry.port, entry.channel);
    if (existingSet.find(key) == existingSet.end()) {
      auto strip = std::make_unique<MixerStrip>();
      strip->id = juce::Uuid().toString();
      strip->updatePluginSlotId();
      strip->library = "";
      strip->family = entry.family;
      strip->isSolo = entry.isSolo;
      strip->setInputAssignment(entry.port, entry.channel);
      strip->prepareToPlay(currentSampleRate_, currentBlockSize_);
      strips_.push_back(std::move(strip));
    }
  }
  commitAudioGraph();
  lock.unlock();

  if (!removedStrips.empty()) {
    for (auto &strip : removedStrips)
      strip->unloadPlugin();
    std::lock_guard<std::mutex> trashLock(retiredStripMutex_);
    for (auto &strip : removedStrips)
      trashStrips_.push_back(std::move(strip));
  }
}

void MixerModel::setHarmonicService(HarmonicAnalysisService *service) {
  harmonicService_ = service;
}

void MixerModel::commitAudioGraph(bool resetDelays) {
  auto previous = audioGraph_.read();
  auto current = std::make_unique<ActiveAudioGraph>();
  current->stripOwners = strips_;
  current->busOwners = groupBuses_;
  std::map<juce::String, GroupBus *> busById;
  for (auto &bus : groupBuses_) {
    current->groupBuses.push_back(bus.get());
    busById.emplace(bus->id, bus.get());
  }
  current->busAudible.resize(current->groupBuses.size());
  for (auto &s : strips_)
    ensureChairBusLocked(chairBusKey(*s));
  current->busOwners.insert(current->busOwners.end(), chairBuses_.begin(), chairBuses_.end());

  auto reuse = [](int samples, const std::shared_ptr<RouteDelay> &delay) {
    return delay && delay->samples() == samples ? delay : std::make_shared<RouteDelay>(samples);
  };
  // Chair buses with at least one layer, in order of their first layer.
  std::map<GroupBus *, size_t> chairIndex;
  for (auto &s : strips_) {
    auto *bus = findChairBusLocked(chairBusKey(*s));
    if (chairIndex.count(bus)) continue;
    chairIndex.emplace(bus, current->chairRoutes.size());
    GroupBus *destination = nullptr;
    if (bus->directOutputBusId.isNotEmpty()) {
      const auto found = busById.find(bus->directOutputBusId);
      if (found != busById.end())
        destination = found->second;
      else
        bus->directOutputBusId.clear();
    }
    ChairRoute route;
    route.bus = bus;
    route.destination = destination;
    const int directLatency = destination ? destination->audioEngine().latencySamples() : 0;
    const int postLatency = bus->audioEngine().postFaderLatencySamples();
    route.downstreamLatency = directLatency;
    for (const auto &send : bus->sends) {
      const auto found = busById.find(send.busId);
      if (found == busById.end()) continue;
      // Keep disabled sends in the latency topology: enabling a send must not
      // retime the dry path or flush its delay line. A pre-fader tap skips the
      // chair's post-fader FX, so those samples are added back as delay.
      route.downstreamLatency = std::max(route.downstreamLatency,
          found->second->audioEngine().latencySamples() - (send.preFader ? postLatency : 0));
      route.sends.push_back({send.id, found->second,
                             juce::Decibels::decibelsToGain(send.gainDb, -120.0f), send.enabled, {}, 0, send.preFader});
    }
    if (std::any_of(route.sends.begin(), route.sends.end(), [](const auto &send) { return send.preFader; }))
      route.preFaderScratch.setSize(2, currentBlockSize_);
    const ChairRoute *old = nullptr;
    if (!resetDelays && previous.get())
      for (const auto &candidate : previous.get()->chairRoutes)
        if (candidate.bus == bus) { old = &candidate; break; }
    route.delay = reuse(route.downstreamLatency - directLatency,
                        old && old->destination == destination ? old->delay : nullptr);
    for (auto &send : route.sends) {
      send.destinationIndex = static_cast<size_t>(std::distance(current->groupBuses.begin(),
          std::find(current->groupBuses.begin(), current->groupBuses.end(), send.destination)));
      std::shared_ptr<RouteDelay> oldDelay;
      if (old)
        for (const auto &candidate : old->sends)
          if (candidate.id == send.id && candidate.destination == send.destination && candidate.preFader == send.preFader)
            oldDelay = candidate.delay;
      send.delay = reuse(route.downstreamLatency + (send.preFader ? postLatency : 0)
                          - send.destination->audioEngine().latencySamples(), oldDelay);
    }
    current->chairRoutes.push_back(std::move(route));
  }

  for (auto &s : strips_) {
    current->strips.push_back(s.get());
    StripRoute route;
    route.strip = s.get();
    route.chairIndex = chairIndex.at(findChairBusLocked(chairBusKey(*s)));
    route.scratch.setSize(2, currentBlockSize_);
    const auto &chair = current->chairRoutes[route.chairIndex];
    // MIDI lead covers the layer's own rack; downstream is everything after it.
    route.downstreamLatency = chair.bus->audioEngine().latencySamples() + chair.downstreamLatency;
    s->setDownstreamLatencySamples(route.downstreamLatency);
    current->stripRoutes.push_back(std::move(route));
  }
  audioGraph_.publish(std::move(current));
}

void MixerModel::timerCallback() {
  std::vector<std::shared_ptr<MixerStrip>> stripsToDelete;
  std::vector<std::shared_ptr<GroupBus>> busesToDelete;

  audioGraph_.reclaimRetiredWith(
      [this, &stripsToDelete, &busesToDelete] {
        std::lock_guard<std::mutex> lock(retiredStripMutex_);
        stripsToDelete.swap(trashStrips_);
        busesToDelete.swap(trashGroupBuses_);
      },
      [](ActiveAudioGraph &) {});

  // Reclamation always happens on the message thread, never in processBlock.
  {
    std::lock_guard<std::mutex> lock(stripsMutex_);
    for (auto &strip : strips_)
      strip->reclaimRetiredPluginRuntimes();
  }
  stripsToDelete.clear();
  busesToDelete.clear();
}

int MixerModel::getPlaybackDelayMs() const { return playbackDelayMs_; }

ChairLevelState MixerModel::captureChairLevel(const std::string &id) const {
  std::lock_guard<std::mutex> lock(stripsMutex_);
  ChairLevelState level;
  double power = 0;
  const bool anySolo = std::any_of(strips_.begin(), strips_.end(),
      [](const auto &s) { return s->isSoloed(); });
  for (const auto &strip : strips_) {
    if (strip->chairId.toStdString() != id) continue;
    const double p = strip->gainDb() <= -120 ? 0 : std::pow(10.0, strip->gainDb() / 10.0);
    level.weights[strip->id.toStdString()] = p;
    if (strip->isActive() && !strip->isMuted() && (!anySolo || strip->isSoloed())) power += p;
  }
  level.targetDb = power > 0 ? 10 * std::log10(power) : -120;
  return level;
}

void MixerModel::initialiseLegacyChairLevels() {
  // Old projects stored only a lock flag. Capture once, after layers are loaded.
  for (const auto &id : lockedChairIds_) {
    if (chairLevels_.count(id)) continue;
    auto level = captureChairLevel(id);
    if (!level.weights.empty()) chairLevels_[id] = std::move(level);
  }
}

void MixerModel::setPlaybackDelayMs(int ms) { playbackDelayMs_ = std::clamp(ms, 0, 5000); }

} // namespace fiddle
