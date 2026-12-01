#include "MixerStrip.h"
#include "LuaParamJson.h"
#include "HostTransport.h"

#include "ExpressionMapAnnotator.h"
#include "LuaAnnotator.h"
#include "LuaPlugin.h"
#include "BridgeSections.h"
#include "PercussionMapAnnotator.h"
#include <algorithm>
#include <cmath>
#include <filesystem>

namespace fiddle {

MixerStrip::MixerStrip() { rebuildAnnotatorChain(); }

MixerStrip::~MixerStrip() = default;

MixerStrip::RealtimeState MixerStrip::realtimeState() const noexcept {
  const auto assignment = inputAssignment_.load(std::memory_order_relaxed);
  return {
      active_.load(std::memory_order_relaxed),
      muted_.load(std::memory_order_relaxed),
      soloed_.load(std::memory_order_relaxed),
      static_cast<int32_t>(assignment >> 32),
      static_cast<int32_t>(assignment),
      gainDb_.load(std::memory_order_relaxed),
      meter_.peak(),
      meter_.hold(),
  };
}

bool MixerStrip::isActive() const noexcept {
  return active_.load(std::memory_order_relaxed);
}

void MixerStrip::setActive(bool shouldBeActive) noexcept {
  active_.store(shouldBeActive, std::memory_order_relaxed);
}

bool MixerStrip::isMuted() const noexcept {
  return muted_.load(std::memory_order_relaxed);
}

void MixerStrip::setMuted(bool shouldBeMuted) noexcept {
  muted_.store(shouldBeMuted, std::memory_order_relaxed);
}

bool MixerStrip::isSoloed() const noexcept {
  return soloed_.load(std::memory_order_relaxed);
}

void MixerStrip::setSoloed(bool shouldBeSoloed) noexcept {
  soloed_.store(shouldBeSoloed, std::memory_order_relaxed);
}

int MixerStrip::inputPort() const noexcept {
  return static_cast<int32_t>(
      inputAssignment_.load(std::memory_order_relaxed) >> 32);
}

int MixerStrip::inputChannel() const noexcept {
  return static_cast<int32_t>(inputAssignment_.load(std::memory_order_relaxed));
}

bool MixerStrip::matchesInput(int port, int channel) const noexcept {
  return inputAssignment_.load(std::memory_order_relaxed) ==
         packInputAssignment(port, channel);
}

void MixerStrip::setInputAssignment(int port, int channel) noexcept {
  inputAssignment_.store(packInputAssignment(port, channel),
                         std::memory_order_relaxed);
}

float MixerStrip::gainDb() const noexcept {
  return gainDb_.load(std::memory_order_relaxed);
}

void MixerStrip::setGainDb(float gain) noexcept {
  gainDb_.store(gain, std::memory_order_relaxed);
}

float MixerStrip::peakDb() const noexcept {
  return meter_.peak();
}

float MixerStrip::peakHoldDb() const noexcept {
  return meter_.hold();
}

juce::MemoryBlock MixerStrip::cachedPluginState() const {
  if (pendingInstrument_) return pendingInstrument_->state;
  return instrumentSlot_.cachedState();
}

bool MixerStrip::hasPlugin() const noexcept {
  return instrumentSlot_.hasProcessor();
}

bool MixerStrip::capturePluginState(juce::MemoryBlock &destination) const {
  if (pendingInstrument_) { destination = pendingInstrument_->state; return true; }
  return instrumentSlot_.captureState(destination);
}

bool MixerStrip::applyPluginState(const void *data, int sizeInBytes,
                                  bool refreshCache) {
  return instrumentSlot_.applyState(data, sizeInBytes, refreshCache);
}

bool MixerStrip::capturePluginProgramState(
    HostedPluginSlot::ProgramState &destination) {
  return instrumentSlot_.captureProgramState(destination);
}

bool MixerStrip::selectPluginProgram(
    int programIndex, HostedPluginSlot::ProgramState &result) {
  return instrumentSlot_.selectProgram(programIndex, result);
}

bool MixerStrip::restorePluginProgramState(
    const HostedPluginSlot::ProgramState &state) {
  return instrumentSlot_.restoreProgramState(state);
}

bool MixerStrip::setPluginProgram(int programIndex) {
  return instrumentSlot_.setProgram(programIndex);
}

void MixerStrip::setPluginBypassed(bool bypassed) noexcept {
  instrumentSlot_.setBypassed(bypassed);
}

bool MixerStrip::isPluginBypassed() const noexcept {
  return instrumentSlot_.isBypassed();
}

HostedPluginStatus MixerStrip::pluginStatus() const noexcept {
  return instrumentSlot_.status();
}

const juce::String &MixerStrip::pluginError() const noexcept {
  return instrumentSlot_.lastError();
}

const PluginCompatibility &MixerStrip::pluginCompatibility() const noexcept {
  return instrumentSlot_.compatibility();
}

void MixerStrip::updatePluginSlotId() {
  instrumentSlot_.setId(PluginSlotId::instrumentFor(id));
}

bool MixerStrip::consumePluginChangeNotification() noexcept {
  return instrumentSlot_.consumeChangeNotification();
}

bool MixerStrip::consumePluginExplicitEditNotification() noexcept {
  return instrumentSlot_.consumeExplicitEditNotification();
}

bool MixerStrip::consumePluginNonParameterStateChangeNotification() noexcept {
  return instrumentSlot_.consumeNonParameterStateChangeNotification();
}

uint64_t MixerStrip::pluginParameterFingerprint() const {
  return instrumentSlot_.parameterFingerprint();
}

void MixerStrip::refreshPluginStateCache() {
  instrumentSlot_.refreshStateCache();
}

ExpressionMapAssignment MixerStrip::snapshotExpressionMap() const {
  auto lock = lockMidiState();
  return {expressionMap, expressionMapPath, expressionMapSourceXml};
}

void MixerStrip::setExpressionMapAssignment(
    ExpressionMapAssignment assignment) {
  auto lock = lockMidiState();
  expressionMap = std::move(assignment.data);
  expressionMapPath = std::move(assignment.sourcePath);
  expressionMapSourceXml = std::move(assignment.sourceXml);
  if (expressionMap) {
    incomingTracker = std::make_unique<IncomingSwitchTracker>(expressionMap);
  } else {
    incomingTracker.reset();
  }
  rebuildAnnotatorChain();
}

PercussionMapAssignment MixerStrip::snapshotPercussionMap() const {
  auto lock = lockMidiState();
  return {percussionMap, percussionMapSourceXml, percussionPlayAs};
}

void MixerStrip::setPercussionMapAssignment(PercussionMapAssignment assignment) {
  auto lock = lockMidiState();
  percussionMap = std::move(assignment.map);
  percussionMapSourceXml = percussionMap ? std::move(assignment.sourceXml) : juce::String();
  percussionPlayAs = percussionMap ? std::move(assignment.playAs) : std::string();
  rebuildAnnotatorChain();
}

void MixerStrip::setInstrumentEntityId(const juce::String &entityId) {
  auto lock = lockMidiState();
  if (instrumentEntityId == entityId)
    return;
  instrumentEntityId = entityId;
  rebuildAnnotatorChain();
}

void MixerStrip::setExpressionMap(std::shared_ptr<ExpressionMapData> em) {
  setExpressionMapAssignment({std::move(em), {}, {}});
}

namespace {
// A layer's own seed for a script, so two layers running it don't jitter in
// step, and the same layer plays the same way every time.
void seedForLayer(LuaPlugin &plugin, const juce::String &layerId) {
  plugin.setSeed(LuaPlugin::seedFor(layerId.toStdString() + "/" +
                                    std::filesystem::path(plugin.filePath()).filename().string()));
}
} // namespace

void MixerStrip::addLuaPlugin(std::shared_ptr<LuaPlugin> plugin) {
  auto lock = lockMidiState();
  if (plugin) {
    seedForLayer(*plugin, id);
    luaPlugins.push_back(std::move(plugin));
    rebuildAnnotatorChain();
  }
}

void MixerStrip::setLuaPlugins(std::vector<std::shared_ptr<LuaPlugin>> plugins) {
  auto lock = lockMidiState();
  luaPlugins.clear();
  luaPlugins.reserve(plugins.size());
  for (auto &plugin : plugins) {
    if (plugin) {
      seedForLayer(*plugin, id);
      luaPlugins.push_back(std::move(plugin));
    }
  }
  rebuildAnnotatorChain();
}

void MixerStrip::removeLuaPlugin(size_t index) {
  auto lock = lockMidiState();
  if (index < luaPlugins.size()) {
    luaPlugins.erase(luaPlugins.begin() + (ptrdiff_t)index);
    rebuildAnnotatorChain();
  }
}

void MixerStrip::insertLuaPlugin(size_t index,
                                 std::shared_ptr<LuaPlugin> plugin) {
  auto lock = lockMidiState();
  if (plugin) {
    seedForLayer(*plugin, id);
    if (index >= luaPlugins.size())
      luaPlugins.push_back(std::move(plugin));
    else
      luaPlugins.insert(luaPlugins.begin() + (ptrdiff_t)index,
                        std::move(plugin));
    rebuildAnnotatorChain();
  }
}

std::vector<std::string> MixerStrip::getLuaPluginFileNames() const {
  auto lock = lockMidiState();
  std::vector<std::string> names;
  for (const auto &p : luaPlugins) {
    std::filesystem::path fp(p->filePath());
    names.push_back(fp.filename().string());
  }
  return names;
}

std::vector<std::string> MixerStrip::getLuaPluginSources() const {
  auto lock = lockMidiState();
  std::vector<std::string> sources;
  for (const auto &p : luaPlugins)
    sources.push_back(p->source());
  return sources;
}

std::vector<std::string> MixerStrip::getLuaPluginStates() const {
  auto lock = lockMidiState();
  std::vector<std::string> states;
  for (const auto &p : luaPlugins)
    states.push_back(p->savedState());
  return states;
}

bool MixerStrip::replaceLuaPlugin(const std::shared_ptr<LuaPlugin> &plugin,
                                  std::shared_ptr<LuaPlugin> replacement) {
  auto lock = lockMidiState();
  const auto found = std::find(luaPlugins.begin(), luaPlugins.end(), plugin);
  if (!replacement || found == luaPlugins.end())
    return false;
  seedForLayer(*replacement, id);
  *found = std::move(replacement);
  rebuildAnnotatorChain();
  return true;
}

void MixerStrip::rebuildAnnotatorChain() {
  auto lock = lockMidiState();
  auto chain = std::make_unique<AnnotatorChain>();
  for (auto &plugin : luaPlugins)
    chain->add(std::make_unique<LuaAnnotator>(plugin));
  if (percussionMap)
    chain->add(std::make_unique<PercussionMapAnnotator>(percussionMap, instrumentEntityId.toStdString(),
                                                        percussionPlayAs));
  if (expressionMap)
    chain->add(std::make_unique<ExpressionMapAnnotator>(expressionMap));
  else
    chain->add(std::make_unique<PassthroughAnnotator>());
  annotator = std::move(chain);
}

void MixerStrip::setAnnotatorChainForTesting(std::unique_ptr<AnnotatorChain> chain) {
  auto lock = lockMidiState();
  annotator = std::move(chain);
}

void MixerStrip::pushAnnotation(const AnnotationRecord &rec) {
  auto lock = lockMidiState();
  recentAnnotations_.push_back(rec);
  while (recentAnnotations_.size() > kMaxAnnotations)
    recentAnnotations_.pop_front();
}

void MixerStrip::clearAnnotations() {
  auto lock = lockMidiState();
  recentAnnotations_.clear();
  if (annotator)
    annotator->resetState();
}

juce::var MixerStrip::annotationRecordToVar(const AnnotationRecord &r) {
  auto *obj = new juce::DynamicObject();

  obj->setProperty("noteNumber", r.noteNumber);
  obj->setProperty("inputChannel", r.inputChannel);
  obj->setProperty("expressionMapAssigned", r.expressionMapAssigned);

  // Input techniques
  {
    juce::Array<juce::var> arr;
    for (const auto &t : r.inputTechniques)
      arr.add(juce::String(t));
    obj->setProperty("inputTechniques", juce::var(arr));
  }
  {
    auto *techniques = new juce::DynamicObject();
    for (const auto &[dimension, display] : r.receivedTechniques)
      techniques->setProperty(juce::String(dimension), juce::String(display));
    obj->setProperty("receivedTechniques", juce::var(techniques));
  }
  {
    auto *dimensions = new juce::DynamicObject();
    for (const auto &[dimension, value] : r.receivedDimensions)
      dimensions->setProperty(juce::String(dimension), value);
    obj->setProperty("receivedDimensions", juce::var(dimensions));
  }
  {
    juce::Array<juce::var> arr;
    for (const auto &dimension : r.defaultTechniqueDimensions)
      arr.add(juce::String(dimension));
    obj->setProperty("defaultTechniqueDimensions", juce::var(arr));
  }

  // Match resolution
  if (!r.percussion.mapName.empty()) {
    const auto &p = r.percussion;
    auto *percussion = new juce::DynamicObject();
    percussion->setProperty("mapName", juce::String(p.mapName));
    percussion->setProperty("instrument", juce::String(p.instrument));
    percussion->setProperty("entryName", juce::String(p.entryName));
    juce::Array<juce::var> techniques, keys;
    for (const auto &t : p.entryTechniques)
      techniques.add(juce::String(t));
    for (const int k : p.keyswitches)
      keys.add(k);
    percussion->setProperty("entryTechniques", juce::var(techniques));
    percussion->setProperty("pitch", p.pitch);
    percussion->setProperty("keyswitches", juce::var(keys));
    percussion->setProperty("instrumentFallback", p.instrumentFallback);
    percussion->setProperty("playedAs", juce::String(p.playedAs));
    percussion->setProperty("withheld", juce::String(p.withheld));
    percussion->setProperty("warning", juce::String(p.warning));
    obj->setProperty("percussion", juce::var(percussion));
  }

  obj->setProperty("lengthCategory", static_cast<int>(r.lengthCategory));
  obj->setProperty("baseSwitchName", juce::String(r.baseSwitchName));
  {
    juce::Array<juce::var> arr;
    for (const auto &t : r.baseTechniqueIDs)
      arr.add(juce::String(t));
    obj->setProperty("baseTechniqueIDs", juce::var(arr));
  }
  {
    juce::Array<juce::var> arr;
    for (const auto &n : r.addOnNames)
      arr.add(juce::String(n));
    obj->setProperty("addOnNames", juce::var(arr));
  }
  {
    juce::Array<juce::var> arr;
    for (const auto &t : r.unmatchedTechniques)
      arr.add(juce::String(t));
    obj->setProperty("unmatchedTechniques", juce::var(arr));
  }

  // Candidates (Tier 3)
  if (!r.candidates.empty()) {
    juce::Array<juce::var> arr;
    for (const auto &c : r.candidates) {
      auto *cObj = new juce::DynamicObject();
      cObj->setProperty("name", juce::String(c.name));
      cObj->setProperty("score", c.score);
      cObj->setProperty("isSubset", c.isSubset);
      if (!c.conditionString.empty())
        cObj->setProperty("condition", juce::String(c.conditionString));
      juce::Array<juce::var> tArr;
      for (const auto &t : c.techniqueIDs)
        tArr.add(juce::String(t));
      cObj->setProperty("techniqueIDs", juce::var(tArr));
      arr.add(juce::var(cObj));
    }
    obj->setProperty("candidates", juce::var(arr));
  }

  // MIDI actions
  {
    juce::Array<juce::var> arr;
    for (const auto &a : r.midiActionsEmitted) {
      auto *aObj = new juce::DynamicObject();
      aObj->setProperty("type", static_cast<int>(a.type));
      aObj->setProperty("param1", a.param1);
      aObj->setProperty("param2", a.param2);
      arr.add(juce::var(aObj));
    }
    obj->setProperty("midiActionsEmitted", juce::var(arr));
  }
  obj->setProperty("redundancySkipped", r.redundancySkipped);

  // Modifiers
  obj->setProperty("velocityBefore", r.velocityBefore);
  obj->setProperty("velocityAfter", r.velocityAfter);
  obj->setProperty("transposeApplied", r.transposeApplied);

  // Dynamics + duration
  obj->setProperty("dynamicsRouting", juce::String(r.dynamicsRouting));
  obj->setProperty("durationAdjustMs", r.durationAdjustMs);

  return juce::var(obj);
}

juce::String MixerStrip::getAnnotationRecordsAsJson() const {
  std::deque<AnnotationRecord> snapshot;
  {
    auto lock = lockMidiState();
    snapshot = recentAnnotations_;
  }
  juce::Array<juce::var> arr;
  for (const auto &rec : snapshot)
    arr.add(annotationRecordToVar(rec));
  return juce::JSON::toString(juce::var(arr), true);
}

void MixerStrip::prepareToPlay(double sampleRate, int blockSize) {
  AudioProcessingGate::Control control;
  prepared_ = true;
  currentSampleRate_.store(sampleRate, std::memory_order_relaxed);
  currentBlockSize_.store(blockSize, std::memory_order_relaxed);
  processMidiBuffer_.ensureSize(128 * 1024);
  instrumentSlot_.prepareToPlay(sampleRate, blockSize);
  audioEngine_.prepareToPlay(sampleRate, blockSize);
}

double MixerStrip::advancedTime(double triggerTime) const noexcept {
  // Each strip may have a different insert-rack and destination-bus latency.
  // Advance MIDI independently so direct and grouped paths remain aligned.
  return triggerTime > 0.0 ? juce::jmax(0.0, triggerTime - midiAdvanceMs()) : triggerTime;
}

void MixerStrip::addDelayedMessage(double triggerTime,
                                   const juce::MidiMessage &msg, uint64_t tag) {
  triggerTime = advancedTime(triggerTime);
  const int channel = pluginMidiChannel();
  if (channel > 0 && msg.getChannel() > 0 && msg.getChannel() != channel) {
    auto onChannel = msg;
    onChannel.setChannel(channel);
    midiScheduler_.schedule(triggerTime, onChannel, tag);
    return;
  }
  midiScheduler_.schedule(triggerTime, msg, tag);
}

void MixerStrip::setPluginMidiChannel(int channel) {
  channel = juce::jlimit(0, 16, channel);
  if (pluginMidiChannel_.exchange(channel, std::memory_order_relaxed) != channel)
    allNotesOff();
}

double MixerStrip::midiAdvanceMs() const noexcept {
  const auto sampleRate = currentSampleRate_.load(std::memory_order_relaxed);
  const auto downstream =
      downstreamLatencySamples_.load(std::memory_order_relaxed);
  return audioEngine_.latencyMs() +
         (sampleRate > 0.0 ? 1000.0 * downstream / sampleRate : 0.0);
}

int MixerStrip::midiAdvanceSamples() const noexcept {
  return audioEngine_.latencySamples() +
         downstreamLatencySamples_.load(std::memory_order_relaxed);
}

namespace {
// Older note-offs cannot overlap notes still to come; drop their records.
constexpr double kPitchHistoryMs = 60000.0;
template <typename Offs> void dropOldOffs(Offs &offs, double now) {
  offs.erase(std::remove_if(offs.begin(), offs.end(),
                            [&](const auto &off) { return off.time < now - kPitchHistoryMs; }),
             offs.end());
}
} // namespace

void MixerStrip::scheduleNoteOn(double triggerTime, const juce::MidiMessage &noteOn) {
  auto lock = lockMidiState();
  const int channel = noteOn.getChannel(), pitch = noteOn.getNoteNumber();
  auto &notes = pitchNotes_[{channel, pitch}];
  // An earlier note whose off is already scheduled past this start is ended
  // just before it instead.
  const double end = triggerTime - kSamePitchGapMs;
  for (auto &off : notes.offs) {
    if (off.time <= end || off.onTime >= triggerTime)
      continue;
    retimeNoteOff(channel, pitch, off, std::max(off.onTime, end));
  }
  dropOldOffs(notes.offs, triggerTime);
  notes.onTimes.push_back(triggerTime);
  addDelayedMessage(triggerTime, noteOn);
}

double MixerStrip::scheduleNoteOff(double triggerTime, const juce::MidiMessage &noteOff) {
  auto lock = lockMidiState();
  const auto key = std::make_pair(noteOff.getChannel(), noteOff.getNoteNumber());
  auto &notes = pitchNotes_[key];
  double onTime = -std::numeric_limits<double>::infinity();
  if (!notes.onTimes.empty()) {
    onTime = notes.onTimes.front();
    notes.onTimes.pop_front();
  }
  return addNoteOff(notes, key, onTime, triggerTime, noteOff).time;
}

MixerStrip::PitchNotes::Off MixerStrip::addNoteOff(PitchNotes &notes, std::pair<int, int> key,
                                                   double onTime, double triggerTime,
                                                   const juce::MidiMessage &noteOff) {
  // A note-off before its note-on would leave the note sounding.
  triggerTime = std::max(triggerTime, onTime);
  // A later note of this pitch has already been scheduled: end before it.
  // A capped note's start is with its note-off. A note-off without a
  // note-on has no place among them.
  const auto endBefore = [&](double later) {
    if (later > onTime && triggerTime > later - kSamePitchGapMs)
      triggerTime = std::max(onTime, later - kSamePitchGapMs);
  };
  if (std::isfinite(onTime)) {
    for (const double later : notes.onTimes)
      endBefore(later);
    for (const auto &other : notes.offs)
      endBefore(other.onTime);
  }
  const PitchNotes::Off off{midiScheduler_.nextTag(), triggerTime, onTime};
  addDelayedMessage(triggerTime, noteOff, off.tag);
  notes.offs.push_back(off);
  dropOldOffs(notes.offs, triggerTime);
  if (notes.onTimes.empty() && notes.offs.empty())
    pitchNotes_.erase(key);
  return off;
}

// Moved in place: a note-off already sent isn't sent again.
void MixerStrip::retimeNoteOff(int channel, int pitch, PitchNotes::Off &off, double time) {
  midiScheduler_.retime(off.tag, advancedTime(time));
  const double previous = off.time;
  off.time = time;
  emittedCapture.retimeNoteOff(previous, channel, pitch, off.time);
}

double MixerStrip::scheduleCappedNoteOff(const NoteIdentity &note, double triggerTime,
                                         const juce::MidiMessage &noteOff) {
  auto lock = lockMidiState();
  const auto key = std::make_pair(noteOff.getChannel(), noteOff.getNoteNumber());
  auto &notes = pitchNotes_[key];
  // The note-on just scheduled is the newest.
  double onTime = -std::numeric_limits<double>::infinity();
  if (!notes.onTimes.empty()) {
    onTime = notes.onTimes.back();
    notes.onTimes.pop_back();
  }
  const auto off = addNoteOff(notes, key, onTime, triggerTime, noteOff);
  cappedNotes_[note] = {key.first, key.second, off.tag};
  return off.time;
}

std::optional<double> MixerStrip::finishCappedNote(const NoteIdentity &note, double triggerTime) {
  auto lock = lockMidiState();
  const auto found = cappedNotes_.find(note);
  if (found == cappedNotes_.end())
    return std::nullopt;
  const auto capped = found->second;
  cappedNotes_.erase(found);
  if (const auto pitch = pitchNotes_.find({capped.channel, capped.pitch}); pitch != pitchNotes_.end())
    for (auto &off : pitch->second.offs)
      if (off.tag == capped.tag) {
        if (const double end = std::max(off.onTime, triggerTime); end < off.time)
          retimeNoteOff(capped.channel, capped.pitch, off, end);
        return off.time;
      }
  // Its note-off was sent long ago and its record dropped.
  return triggerTime;
}

void MixerStrip::setDownstreamLatencySamples(int samples) noexcept {
  downstreamLatencySamples_.store(juce::jmax(0, samples),
                                  std::memory_order_relaxed);
}

void MixerStrip::clearDelayedMessages() {
  auto lock = lockMidiState();
  pitchNotes_.clear();
  cappedNotes_.clear();
  midiScheduler_.requestClear();
}

void MixerStrip::allNotesOff() {
  auto lock = lockMidiState();
  heldKeyswitchNotes.clear();
  pitchNotes_.clear();
  cappedNotes_.clear();
  midiScheduler_.requestPanic();
}

void MixerStrip::processBlock(juce::AudioBuffer<float> &audioBuffer,
                              double currentTime, bool anySoloed,
                              bool routeAudible, juce::AudioBuffer<float> *preFaderOutput,
                              StreamFrame streamFrame) {
  if (preFaderOutput) preFaderOutput->clear();
  AudioProcessingGate::Render render;
  if (!render) return;
  // Effective audibility: active AND not muted AND (no solos active OR
  // this strip soloed)
  const bool audible = routeAudible &&
                       active_.load(std::memory_order_relaxed) &&
                       !muted_.load(std::memory_order_relaxed) &&
                       (!anySoloed || soloed_.load(std::memory_order_relaxed));
  processMidiBuffer_.clear();

  const int numSamples = audioBuffer.getNumSamples();
  if (numSamples <= 0 || numSamples > currentBlockSize_.load(std::memory_order_relaxed))
    return; // Never advance MIDI or processor state for unsupported blocks.
  const double sampleRate = currentSampleRate_.load(std::memory_order_relaxed);
  bool metered = false;
  midiScheduler_.renderBlock(currentTime, sampleRate, numSamples,
                             processMidiBuffer_);
  // This block's MIDI was advanced by the strip's latency; its plug-ins see
  // the score position that MIDI belongs to (docs/host-transport.md).
  TransportPlayHead::BlockScope transportBlock(
      currentTime + midiAdvanceMs(), sampleRate, numSamples,
      streamFrame.ahead(midiAdvanceSamples()));

  auto runtimeRead = instrumentSlot_.readRuntime();
  auto *runtime = runtimeRead.get();
  if (runtime) {
    int numSamples = audioBuffer.getNumSamples();

    // Safety check just in case tempBuffer isn't sized
    if (runtime->scratchBuffer.getNumChannels() > 0 &&
        runtime->scratchBuffer.getNumSamples() >= numSamples) {
      juce::AudioBuffer<float> block(runtime->scratchBuffer.getArrayOfWritePointers(),
                                     runtime->scratchBuffer.getNumChannels(), numSamples);
      block.clear();
      // Always process plugin (MIDI stays in sync even when muted)
      if (instrumentSlot_.isBypassed()) {
        // Bypassing an instrument means silence, while consuming scheduled
        // MIDI so stale events are not replayed when it is enabled again.
      } else {
        runtime->processBlock(block,
                                         processMidiBuffer_);
      }

      const float db = gainDb_.load(std::memory_order_relaxed);
      const bool faderAudible = audible && db > -120.0f;
      const float effectiveGain =
          faderAudible ? juce::Decibels::decibelsToGain(db, -120.0f) : 0.0f;
      audioEngine_.processBlock(block, effectiveGain, audible ? preFaderOutput : nullptr);
      meter_.process(faderAudible ? &block : nullptr, numSamples, sampleRate);
      metered = true;

      if (faderAudible) {
        // The per-strip graph has already applied the fader gain. Mix its
        // stereo output into the buffer that will feed the Master graph.
        const int channelsToSum =
            juce::jmin((int)audioBuffer.getNumChannels(),
                       runtime->scratchBuffer.getNumChannels());
        for (int i = 0; i < channelsToSum; ++i) {
          audioBuffer.addFrom(i, 0, runtime->scratchBuffer, i, 0, numSamples);
        }
      }
    }
  }
  if (!metered) meter_.process(nullptr, numSamples, sampleRate);
}

MixerStrip::InstrumentSnapshot MixerStrip::snapshotInstrument() const {
  if (pendingInstrument_) {
    auto result = *pendingInstrument_;
    result.bypassed = instrumentSlot_.isBypassed();
    return result;
  }
  InstrumentSnapshot result{instrumentSlot_.description(), {}};
  result.bypassed = instrumentSlot_.isBypassed();
  if (!instrumentSlot_.captureState(result.state))
    result.state = instrumentSlot_.cachedState();
  return result;
}

void MixerStrip::loadPlugin(const juce::PluginDescription &desc,
                            juce::AudioPluginFormatManager &formatManager,
                            std::function<void(bool)> onComplete,
                            const juce::MemoryBlock &initialState) {
  const bool hasInitialState = !initialState.isEmpty();
  pendingInstrument_ = InstrumentSnapshot{desc, initialState};
  instrumentSlot_.loadPlugin(
      desc, formatManager, currentSampleRate_.load(std::memory_order_relaxed),
      currentBlockSize_.load(std::memory_order_relaxed),
      [this, desc, initialState, onComplete = std::move(onComplete)](
          bool success, const juce::String &error) {
        pendingInstrument_.reset();
        if (success) {
          pluginUid = desc.uniqueId;
          if (!initialState.isEmpty())
            applyPluginState(initialState.getData(),
                             static_cast<int>(initialState.getSize()), false);
        } else if (!instrumentSlot_.hasProcessor()) {
          pluginUid = desc.uniqueId;
          instrumentSlot_.markMissing(desc, initialState, error);
        }
        if (onComplete)
          onComplete(success);
      },
      hasInitialState);
}

bool MixerStrip::installInstrumentProcessor(
    const juce::PluginDescription &description,
    std::unique_ptr<juce::AudioProcessor> processor, juce::String &error) {
  if (!instrumentSlot_.installProcessor(
          description, std::move(processor), currentSampleRate_.load(),
          currentBlockSize_.load(), error))
    return false;
  pluginUid = description.uniqueId;
  pendingInstrument_.reset();
  return true;
}

void MixerStrip::markPluginLoading(const juce::PluginDescription &desc,
                                   const juce::MemoryBlock &initialState) {
  pendingInstrument_ = InstrumentSnapshot{desc, initialState};
  pluginUid = desc.uniqueId;
  instrumentSlot_.markLoading(desc, initialState);
}

void MixerStrip::markPluginMissing(int uid, const juce::MemoryBlock &state,
                                   const juce::String &error) {
  pendingInstrument_.reset();
  juce::PluginDescription description;
  description.name = "Missing plug-in " + juce::String(uid);
  description.pluginFormatName = "VST3";
  description.uniqueId = uid;
  description.isInstrument = true;
  instrumentSlot_.markMissing(description, state, error);
  pluginUid = uid;
}

void MixerStrip::unloadPlugin() {
  pendingInstrument_.reset();
  instrumentSlot_.unload();
  pluginUid = 0;
}

void MixerStrip::reclaimRetiredPluginRuntimes() {
  instrumentSlot_.reclaimRetiredRuntimes();
}

uint64_t MixerStrip::droppedMidiMessageCount() const noexcept {
  return midiScheduler_.droppedMessageCount();
}

void MixerStrip::showEditor() {
  const auto title = library.isNotEmpty()
                         ? library
                         : instrumentSlot_.description().name;
  instrumentSlot_.showEditor(title, [this] {
    if (onEditorVisibilityChanged)
      onEditorVisibilityChanged();
  });
  if (onEditorVisibilityChanged)
    onEditorVisibilityChanged();
}

void MixerStrip::closeEditor() {
  const bool wasVisible = isEditorVisible();
  instrumentSlot_.closeEditor();
  if (wasVisible && onEditorVisibilityChanged)
    onEditorVisibilityChanged();
}

bool MixerStrip::isEditorVisible() const noexcept {
  return instrumentSlot_.isEditorVisible();
}

void MixerStrip::toggleEditor() {
  if (!isEditorVisible()) {
    showEditor();
    return;
  }
  instrumentSlot_.closeEditor();
  if (onEditorVisibilityChanged)
    onEditorVisibilityChanged();
}

std::optional<MixerStrip::ProgramInfo> MixerStrip::programInfo() const {
  auto *processor = instrumentSlot_.activeProcessor();
  if (!processor)
    return std::nullopt;
  AudioProcessingGate::Control control;
  ProgramInfo info;
  info.programIndex = processor->getCurrentProgram();
  info.numPrograms = processor->getNumPrograms();
  info.programName = processor->getProgramName(info.programIndex);
  info.programNames.ensureStorageAllocated(info.numPrograms);
  for (int i = 0; i < info.numPrograms; ++i)
    info.programNames.add(processor->getProgramName(i));
  return info;
}

juce::var MixerStrip::toJson() const {
  auto *obj = new juce::DynamicObject();
  obj->setProperty("id", id);
  obj->setProperty("library", library);
  obj->setProperty("family", family);
  obj->setProperty("isSolo", isSolo);
  obj->setProperty("chairId", chairId);
  obj->setProperty("patchId", patchId);
  obj->setProperty("libraryId", libraryId);
  obj->setProperty("layerName", layerName);
  obj->setProperty("missingPatchReference", missingPatchReference);
  const auto state = realtimeState();
  obj->setProperty("active", state.active);
  obj->setProperty("muted", state.muted);
  obj->setProperty("soloed", state.soloed);
  obj->setProperty("inputPort", state.inputPort);
  obj->setProperty("inputChannel", state.inputChannel);
  obj->setProperty("pluginUid", pluginUid);
  obj->setProperty("hasPlugin", hasPlugin());
  obj->setProperty("instrumentEditorOpen", isEditorVisible());
  obj->setProperty("pluginSlotId", instrumentSlot_.id().value);
  obj->setProperty("pluginStatus",
                   HostedPluginSlot::statusName(instrumentSlot_.status()));
  obj->setProperty("pluginError", instrumentSlot_.lastError());
  obj->setProperty("pluginBypassed", instrumentSlot_.isBypassed());
  obj->setProperty("pluginCompatibility",
                   instrumentSlot_.compatibility().toJson());
  obj->setProperty("gainDb", (double)state.gainDb);
  obj->setProperty("peakDb", (double)state.peakDb);
  obj->setProperty("peakHoldDb", (double)state.peakHoldDb);
  obj->setProperty("audio", audioEngine_.toJson());
  obj->setProperty("expressionMapName",
                   expressionMap ? juce::String(expressionMap->name) : "");
  obj->setProperty("expressionMapEntityID",
                   expressionMap ? juce::String(expressionMap->entityID) : "");
  obj->setProperty("percussionMapName",
                   percussionMap ? juce::String(percussionMap->name) : "");
  obj->setProperty("percussionMapEntityID",
                   percussionMap ? juce::String(percussionMap->entityId) : "");
  if (percussionMap) {
    // Play as: the map's instruments, the layer's choice, and what Dorico's
    // rule picks without one (docs/library-percussion-maps.md).
    juce::Array<juce::var> instruments;
    for (const auto &id : percussionMap->instrumentsInOrder())
      instruments.add(juce::String(id));
    bool automaticFallback = false;
    const auto automatic =
        percussionMap->instrumentFor(instrumentEntityId.toStdString(), {}, automaticFallback);
    obj->setProperty("percussionMapInstruments", instruments);
    obj->setProperty("percussionPlayAs", juce::String(percussionPlayAs));
    obj->setProperty("percussionAutomatic", juce::String(automatic));
    obj->setProperty("percussionAutomaticFallback", automaticFallback);
  }
  obj->setProperty("pluginMidiChannel", pluginMidiChannel());
  obj->setProperty("instrumentEntityId", instrumentEntityId);
  obj->setProperty("unpitchedPercussion",
                   bridgeSectionForInstrument(instrumentEntityId) == BridgeSection::UnpitchedPercussion);

  if (const auto info = programInfo()) {
    obj->setProperty("programIndex", info->programIndex);
    obj->setProperty("programName", info->programName);
    obj->setProperty("numPrograms", info->numPrograms);

    // Emit all program names so the UI can show a dropdown.
    juce::Array<juce::var> names;
    for (const auto &name : info->programNames)
      names.add(name);
    obj->setProperty("programNames", names);
  }

  // Lua plugin chain info. Parameter values change under the MIDI-state
  // lock (LuaPlugin::setParamValue); the file checks read the disk, so they
  // run after it's released and MIDI never waits on them.
  {
    std::vector<std::shared_ptr<LuaPlugin>> plugins;
    juce::Array<juce::var> luaArr;
    {
      auto midiLock = lockMidiState();
      plugins = luaPlugins;
      for (size_t i = 0; i < plugins.size(); ++i) {
        auto *lObj = new juce::DynamicObject();
        const auto &meta = plugins[i]->meta();
        lObj->setProperty("index", (int)i);
        lObj->setProperty("name", juce::String(meta.name));
        lObj->setProperty("filePath", juce::String(meta.filePath));
        lObj->setProperty("loaded", plugins[i]->isLoaded());
        // Why a script doesn't run (an error, or the earlier script API).
        if (!plugins[i]->isLoaded())
          lObj->setProperty("loadError", juce::String::fromUTF8(plugins[i]->lastError().c_str()));
        lObj->setProperty("fileName", juce::String(std::filesystem::path(plugins[i]->filePath()).filename().string()));
        lObj->setProperty("enabled", plugins[i]->isEnabled());
        lObj->setProperty("description", juce::String::fromUTF8(meta.description.c_str()));
        lObj->setProperty("params", luaParamsToVar(*plugins[i]));
        juce::Array<juce::var> paramErrors;
        for (const auto &error : meta.paramErrors)
          paramErrors.add(juce::String::fromUTF8(error.c_str()));
        lObj->setProperty("paramErrors", paramErrors);
        juce::Array<juce::var> paramNotes;
        for (const auto &note : plugins[i]->paramNotes())
          paramNotes.add(juce::String::fromUTF8(note.c_str()));
        lObj->setProperty("paramNotes", paramNotes);
        luaArr.add(juce::var(lObj));
      }
    }
    for (size_t i = 0; i < plugins.size(); ++i) {
      auto *lObj = luaArr.getReference(static_cast<int>(i)).getDynamicObject();
      // A layer runs the copy saved with its version: whether the file on
      // disk still matches it (docs/lua-scripts.md). fileStatus() first: a
      // changed file clears the error.
      lObj->setProperty("fileStatus", juce::String(LuaPlugin::fileStatusName(plugins[i]->fileStatus())));
      lObj->setProperty("fileError", juce::String(plugins[i]->fileError()));
    }
    obj->setProperty("luaPlugins", luaArr);
  }

  return juce::var(obj);
}

} // namespace fiddle
