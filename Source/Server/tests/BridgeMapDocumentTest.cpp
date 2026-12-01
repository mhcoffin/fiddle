#include "BridgeMapDocument.h"
#include "BridgeSections.h"
#include "NoteStreamTracker.h"
#include "NoteInspection.h"
#include "ProjectSettings.h"
#include "PlaybackTemplateRecord.h"
#include <functional>
#include <iostream>
#include <stdexcept>

using namespace fiddle;
namespace {
#define CHECK(x) do { if (!(x)) throw std::runtime_error(std::string("line ") + std::to_string(__LINE__) + ": " #x); } while (false)
juce::String fixture(const char *path) {
  return juce::File(FIDDLE_TEST_ROOT).getChildFile(path).loadFileAsString();
}
MidiEvent cc(int number, int value, int port = 0) {
  MidiEvent e; e.set_port(port); e.set_channel(2); e.mutable_cc()->set_controller_number(number); e.mutable_cc()->set_controller_value(value); return e;
}
MidiEvent key(int pitch, int velocity, int port = 0) {
  MidiEvent e; e.set_port(port); e.set_channel(2); e.mutable_note_on()->set_note_number(pitch); e.mutable_note_on()->set_velocity(velocity); return e;
}
MidiEvent at(MidiEvent e, uint64_t sample) { e.set_host_sample_position(sample); return e; }
void initialize(NoteStreamTracker &tracker, const CompiledBridgeMap &profile, int port = 0) {
  for (const auto &d : profile.dimensions) {
    int value = d.number == 102 && !d.key ? 0 : d.reset;
    tracker.processEvent(d.key ? key(d.number, value, port) : cc(d.number, value, port));
  }
  if (profile.schema >= 2)
    for (size_t i = 0; i < profile.beacon.size(); ++i)
      tracker.processEvent(key(CompiledBridgeMap::beaconPitches[i], profile.beacon[i], port));
}

// Wire schema 2: typed Off, debounce, beacon, semantic identity, and the
// relaxed add-on gating. Strings r4 shares r3's allocation (CC105 vibrato).
void schemaTwo() {
  juce::String error;
  const auto source = fixture("experiments/orchestral-strings-bridge/r4/Fiddle-Orchestral-Strings-r4.doricolib");
  const auto doc = BridgeMapDocument::compile(source, error);
  if (!doc) throw std::runtime_error(error.toStdString());
  CHECK(doc->schema == 2 && doc->compiled->schema == 2);
  CHECK(doc->compiled->dimensions.size() == 33);
  CHECK(doc->compiled->beacon == BridgeMapDocument::beaconFor(doc->entityId, doc->revision));
  for (const auto *path : {"experiments/orchestral-winds-bridge/woodwinds-r2/Fiddle-Orchestral-Woodwinds-r2.doricolib",
                           "experiments/orchestral-winds-bridge/brass-r2/Fiddle-Orchestral-Brass-r2.doricolib"}) {
    const auto winds = BridgeMapDocument::compile(fixture(path), error);
    CHECK(winds && winds->schema == 2);
  }
  // A schema-2 map must use typed Offs; a plain reset is rejected.
  CHECK(!BridgeMapDocument::compile(source.replace("<param1>105</param1>\n                <param2>66</param2>",
                                                   "<param1>105</param1>\n                <param2>0</param2>"), error));
  CHECK(error.contains("typed Off"));
  // A stale beacon is rejected; stampBeacon repairs it from the identity.
  auto root = juce::parseXML(source);
  auto *map = root->getChildByName("expressionMapDefinitions")->getChildByName("entities")->getFirstChildElement();
  auto *version = map->getChildByName("version");
  version->deleteAllChildElements(); version->addTextElement("99");
  CHECK(!BridgeMapDocument::compile(root->toString(), error) && error.contains("beacon"));
  CHECK(BridgeMapDocument::stampBeacon(*map));
  const auto restamped = BridgeMapDocument::compile(root->toString(), error);
  CHECK(restamped && restamped->revision == 99 && restamped->semanticHash != doc->semanticHash);
  // Semantic identity ignores formatting, display text and row order.
  auto reordered = juce::parseXML(source);
  auto *def = reordered->getChildByName("expressionMapDefinitions")->getChildByName("entities")->getFirstChildElement();
  def->getChildByName("name")->deleteAllChildElements(); def->getChildByName("name")->addTextElement("Renamed by Dorico");
  auto *addons = def->getChildByName("techniqueAddOns");
  auto *first = addons->getFirstChildElement();
  addons->removeChildElement(first, false); addons->addChildElement(first);
  const auto equivalent = BridgeMapDocument::compile(reordered->toString(), error);
  CHECK(equivalent && equivalent->contentHash != doc->contentHash && equivalent->semanticHash == doc->semanticHash);
  // Schema 1 keeps its persisted fingerprint form, and is still decoded.
  const auto r3 = BridgeMapDocument::compile(fixture("experiments/orchestral-strings-bridge/r3/Fiddle-Orchestral-Strings-r3.doricolib"), error);
  CHECK(r3 && r3->schema == 1 && r3->compiled->beacon[0] == -1);

  BridgeMapProject project;
  project.documents[doc->contentHash] = doc;
  project.assignments[{0, 2}] = doc->contentHash;
  BridgeMapProject restored;
  CHECK(BridgeMapProject::parse(project.serialize(), restored, error));
  CHECK(restored.documents.begin()->second->schema == 2);

  NoteStreamTracker tracker;
  tracker.setBridgeMaps(project);
  std::vector<Note> notes;
  NoteStreamTracker::Callbacks callbacks;
  callbacks.onNoteStarted = [&](const Note &note) { notes.push_back(note); };
  int bridgeCommands = 0, statusChanges = 0;
  callbacks.onBridgeCommand = [&](const MidiEvent &, uint64_t) { ++bridgeCommands; };
  callbacks.onBridgeStatusChanged = [&] { ++statusChanges; };
  tracker.setCallbacks(callbacks);
  const auto vibrato = [&] {
    return collectInputTechniqueIds(notes.back());
  };
  // Without Init: not verified, base unknown.
  tracker.processEvent(key(72, 90)); CHECK(notes.empty());
  CHECK(tracker.bridgeDiagnostics(0, 2)->lastWithheld == BridgeDecoderState::Withheld::Unverified);
  // The beacon alone verifies; never-received add-ons count as unspecified.
  const auto &beacon = doc->compiled->beacon;
  tracker.processEvent(key(126, beacon[0])); tracker.processEvent(key(127, beacon[1]));
  CHECK(tracker.bridgeDiagnostics(0, 2)->beacon == BridgeDecoderState::Beacon::Matched);
  tracker.processEvent(key(72, 90)); CHECK(notes.empty());
  CHECK(tracker.bridgeDiagnostics(0, 2)->lastWithheld == BridgeDecoderState::Withheld::BaseUnknown);
  tracker.processEvent(cc(102, 2));
  tracker.processEvent(key(72, 90)); CHECK(notes.size() == 1);
  CHECK(vibrato() == std::set<std::string>{"pt.natural"});
  CHECK(bridgeCommands == 3 && statusChanges >= 2);

  // Replacement then the replaced technique's late Off: successor survives.
  tracker.processEvent(at(cc(105, 1), 1000));          // Non vibrato On
  tracker.processEvent(at(cc(105, 3), 50000));         // Vibrato On replaces it
  tracker.processEvent(at(cc(105, 1 + 64), 50010));    // Late Off(Non vibrato)
  tracker.processEvent(key(74, 90)); CHECK(notes.size() == 2 && vibrato().count("pt.vibrato"));
  CHECK(tracker.bridgeDiagnostics(0, 2)->ignoredOffs == 1);
  // Restated On followed 16 ms later by its own Off (base change): kept.
  tracker.processEvent(at(cc(102, 4), 131594));
  tracker.processEvent(at(cc(105, 3), 131594));
  tracker.processEvent(at(cc(105, 3 + 64), 132300));
  tracker.processEvent(key(76, 90)); CHECK(vibrato().count("pt.vibrato"));
  CHECK(tracker.bridgeDiagnostics(0, 2)->debouncedOffs == 1);
  // A genuine expiry well after its On clears the dimension.
  tracker.processEvent(at(cc(105, 3 + 64), 200000));
  tracker.processEvent(key(77, 90)); CHECK(!vibrato().count("pt.vibrato"));
  // Unknown values still invalidate rather than fall back.
  tracker.processEvent(cc(105, 40)); tracker.processEvent(key(79, 90));
  CHECK(notes.size() == 4);
  CHECK(tracker.bridgeDiagnostics(0, 2)->lastWithheld == BridgeDecoderState::Withheld::InvalidCommand);
  // Stop clears state and the beacon; a mismatching beacon blocks attestation.
  tracker.resetForTransportStop();
  CHECK(tracker.bridgeDiagnostics(0, 2)->beacon == BridgeDecoderState::Beacon::Absent);
  tracker.verifyBridge(0, 2);
  tracker.processEvent(cc(102, 2));
  tracker.processEvent(key(126, beacon[0])); tracker.processEvent(key(127, beacon[1] % 127 + 1));
  tracker.processEvent(key(72, 90)); CHECK(notes.size() == 4);
  CHECK(tracker.bridgeDiagnostics(0, 2)->lastWithheld == BridgeDecoderState::Withheld::BeaconMismatch);
  // Attestation alone still works when no beacon has arrived.
  tracker.resetForTransportStop();
  tracker.processEvent(cc(102, 2)); tracker.processEvent(key(72, 90)); CHECK(notes.size() == 5);
}
// The supported playback-override policy: all six note-duration options at
// 100%, so notes arrive at written length and carry that fact downstream.
void writtenDurations() {
  juce::String error;
  const auto source = fixture("experiments/orchestral-strings-bridge/r5/Fiddle-Orchestral-Strings-r5.doricolib");
  const auto doc = BridgeMapDocument::compile(source, error);
  if (!doc) throw std::runtime_error(error.toStdString());
  CHECK(doc->schema == 2 && doc->compiled->pinnedPlayback);
  const auto r4 = BridgeMapDocument::compile(
      fixture("experiments/orchestral-strings-bridge/r4/Fiddle-Orchestral-Strings-r4.doricolib"), error);
  CHECK(r4 && !r4->compiled->pinnedPlayback);

  const auto edited = [&](const std::function<void(juce::XmlElement &)> &change) {
    auto root = juce::parseXML(source);
    auto *map = root->getChildByName("expressionMapDefinitions")->getChildByName("entities")->getFirstChildElement();
    change(*map->getChildByName("playbackOptionsOverrides"));
    return BridgeMapDocument::compile(root->toString(), error);
  };
  const auto setValue = [](juce::XmlElement &row, const char *tag, const char *value) {
    auto *field = row.getChildByName(tag);
    field->deleteAllChildElements(); field->addTextElement(value);
  };
  CHECK(!edited([&](juce::XmlElement &o) { setValue(*o.getFirstChildElement(), "value", "int: 90"); }));
  CHECK(error.contains("int:100"));
  CHECK(!edited([&](juce::XmlElement &o) { setValue(*o.getChildElement(6), "value", "bool: true"); }));
  CHECK(error.contains("bool:false"));
  CHECK(!edited([](juce::XmlElement &o) { o.removeChildElement(o.getFirstChildElement(), true); }));
  CHECK(error.contains("all six"));
  CHECK(!edited([](juce::XmlElement &o) { o.removeChildElement(o.getChildElement(6), true); }));
  CHECK(error.contains("truncation off"));
  CHECK(!edited([&](juce::XmlElement &o) { setValue(*o.getChildElement(7), "value", "int: 0"); }));
  CHECK(error.contains("numTicksBeforeForSwitches"));
  CHECK(!edited([&](juce::XmlElement &o) {
    setValue(*o.getFirstChildElement(), "option", "timingOptions.timingHumanisePercent"); }));
  CHECK(error.contains("Unsupported bridge playback override"));
  CHECK(!edited([&](juce::XmlElement &o) {
    setValue(*o.getChildElement(1), "option", "timingOptions.noteDurationPercent"); }));
  // Reordering the rows is not a semantic change.
  const auto reordered = edited([](juce::XmlElement &o) {
    auto *first = o.getFirstChildElement(); o.removeChildElement(first, false); o.addChildElement(first); });
  CHECK(reordered && reordered->semanticHash == doc->semanticHash);

  BridgeMapProject project;
  project.documents[doc->contentHash] = doc;
  project.assignments[{0, 2}] = doc->contentHash;
  NoteStreamTracker tracker;
  tracker.setBridgeMaps(project);
  std::vector<Note> notes;
  NoteStreamTracker::Callbacks callbacks;
  callbacks.onNoteStarted = [&](const Note &note) { notes.push_back(note); };
  tracker.setCallbacks(callbacks);
  initialize(tracker, *doc->compiled);
  tracker.processEvent(cc(102, 2));
  tracker.processEvent(key(72, 90));
  CHECK(notes.size() == 1);
  CHECK(notes[0].notation_dimensions().at(kPinnedPlaybackDimension) == 1.0f);
  CHECK(!notes[0].notation_dimensions().count(kPinnedBeatStressDimension));
  CHECK(!notes[0].notation_dimensions().count(kUnpitchedBridgeDimension));
  CHECK(!doc->compiled->pinnedBeatStress);

  // r6 adds the 4 beat-stress options pinned to 0 (19 overrides total).
  const auto r6Source = fixture("experiments/orchestral-strings-bridge/r6/Fiddle-Orchestral-Strings-r6.doricolib");
  const auto r6 = BridgeMapDocument::compile(r6Source, error);
  if (!r6) throw std::runtime_error(error.toStdString());
  CHECK(r6->schema == 2 && r6->compiled->pinnedPlayback && r6->compiled->pinnedBeatStress);
  CHECK(r6->semanticHash != doc->semanticHash);

  const auto editedR6 = [&](const std::function<void(juce::XmlElement &)> &change) {
    auto root = juce::parseXML(r6Source);
    auto *map = root->getChildByName("expressionMapDefinitions")->getChildByName("entities")->getFirstChildElement();
    change(*map->getChildByName("playbackOptionsOverrides"));
    return BridgeMapDocument::compile(root->toString(), error);
  };
  // Reordering r6's 19 rows keeps the semantic hash.
  const auto r6Reordered = editedR6([](juce::XmlElement &o) {
    auto *last = o.getChildElement(o.getNumChildElements() - 1);
    o.removeChildElement(last, false);
    o.insertChildElement(last, 0);
  });
  CHECK(r6Reordered && r6Reordered->semanticHash == r6->semanticHash);
  // Partial beat-stress overrides (e.g. removing 1 of the 4) must be rejected.
  CHECK(!editedR6([](juce::XmlElement &o) {
    o.removeChildElement(o.getChildElement(o.getNumChildElements() - 1), true);
  }));
  CHECK(error.contains("four beat-stress"));
  // Non-zero beat-stress override must be rejected.
  CHECK(!editedR6([&](juce::XmlElement &o) {
    setValue(*o.getChildElement(o.getNumChildElements() - 1), "value", "double: 0.25");
  }));
  CHECK(error.contains("double:0"));

  // r6 emits kPinnedBeatStressDimension (pitched, so no kUnpitchedBridgeDimension).
  BridgeMapProject r6Project;
  r6Project.documents[r6->contentHash] = r6;
  r6Project.assignments[{0, 2}] = r6->contentHash;
  NoteStreamTracker r6Tracker;
  r6Tracker.setBridgeMaps(r6Project);
  std::vector<Note> r6Notes;
  NoteStreamTracker::Callbacks r6Callbacks;
  r6Callbacks.onNoteStarted = [&](const Note &note) { r6Notes.push_back(note); };
  r6Tracker.setCallbacks(r6Callbacks);
  initialize(r6Tracker, *r6->compiled);
  r6Tracker.processEvent(cc(102, 2));
  r6Tracker.processEvent(key(72, 90));
  CHECK(r6Notes.size() == 1);
  CHECK(r6Notes[0].notation_dimensions().at(kPinnedPlaybackDimension) == 1.0f);
  CHECK(r6Notes[0].notation_dimensions().at(kPinnedBeatStressDimension) == 1.0f);
  CHECK(!r6Notes[0].notation_dimensions().count(kUnpitchedBridgeDimension));

  // Unpitched r5 emits both kPinnedBeatStressDimension and kUnpitchedBridgeDimension.
  const auto unpR5 = BridgeMapDocument::compile(
      fixture("experiments/unpitched-percussion-bridge/unpitched-percussion-r5/Fiddle-Orchestral-UnpitchedPercussion-r5.doricolib"), error);
  if (!unpR5) throw std::runtime_error(error.toStdString());
  CHECK(unpR5->compiled->pinnedPlayback && unpR5->compiled->pinnedBeatStress && unpR5->compiled->hasPercussionMap);
  BridgeMapProject unpProject;
  unpProject.documents[unpR5->contentHash] = unpR5;
  unpProject.assignments[{0, 2}] = unpR5->contentHash;
  NoteStreamTracker unpTracker;
  unpTracker.setBridgeMaps(unpProject);
  std::vector<Note> unpNotes;
  NoteStreamTracker::Callbacks unpCallbacks;
  unpCallbacks.onNoteStarted = [&](const Note &note) { unpNotes.push_back(note); };
  unpTracker.setCallbacks(unpCallbacks);
  initialize(unpTracker, *unpR5->compiled);
  unpTracker.processEvent(cc(102, 2));
  unpTracker.processEvent(key(36, 90));
  CHECK(unpNotes.size() == 1);
  CHECK(unpNotes[0].notation_dimensions().at(kPinnedPlaybackDimension) == 1.0f);
  CHECK(unpNotes[0].notation_dimensions().at(kPinnedBeatStressDimension) == 1.0f);
  CHECK(unpNotes[0].notation_dimensions().at(kUnpitchedBridgeDimension) == 1.0f);
}

// An unpitched library carries a percussion map beside the expression map:
// every instrument shares one small table (Natural and the roll kinds, all
// on one pitch) that makes Dorico play and sustain rolls, while strokes,
// rolls and dynamics arrive through the expression map as for any section.
void percussion() {
  juce::String error;
  const auto source = fixture("experiments/unpitched-percussion-bridge/unpitched-percussion-r2/Fiddle-Orchestral-UnpitchedPercussion-r2.doricolib");
  const auto doc = BridgeMapDocument::compile(source, error);
  if (!doc) throw std::runtime_error(error.toStdString());
  CHECK(doc->schema == 2 && doc->compiled->pinnedPlayback && doc->compiled->hasPercussionMap);
  CHECK(doc->percussionMapId == "drumkitmap.user.Fiddle.OrchestralUnpitchedPercussion.r2");
  CHECK(doc->percussionMapName.isNotEmpty());
  // Every entry (Natural and the ten roll kinds) sends pitch 36; strokes and
  // surfaces extend the pitched strike_location dimension on CC106.
  CHECK(doc->compiled->percussionPitches == std::set<int>{36});
  const auto strike = std::find_if(doc->compiled->dimensions.begin(), doc->compiled->dimensions.end(),
                                   [](const auto &d) { return !d.key && d.number == 106; });
  CHECK(strike != doc->compiled->dimensions.end() && strike->values.size() == 33);
  CHECK(strike->values.at(3).techniques == std::set<std::string>{"pt.rim"});
  CHECK(strike->values.at(8).techniques == std::set<std::string>{"pt.sideStick"});
  // Hits take velocity; every roll-family base takes CC1.
  const auto &bases = doc->compiled->dimensions[0].values;
  CHECK(bases.size() == 75);
  CHECK(!bases.at(2).ccDynamics && bases.at(2).techniques == std::set<std::string>{"pt.natural"});
  CHECK(bases.at(32).ccDynamics && bases.at(32).techniques == std::set<std::string>{"pt.tremolo"} && bases.at(32).length == 2);
  // A pitched map keeps its fingerprint and has no percussion map.
  const auto pitched = BridgeMapDocument::compile(
      fixture("experiments/orchestral-percussion-bridge/pitched-percussion-r2/Fiddle-Orchestral-PitchedPercussion-r2.doricolib"), error);
  CHECK(pitched && !pitched->compiled->hasPercussionMap && pitched->percussionMapId.isEmpty());

  // The probe library holds two percussion maps, and map A uses an entry
  // keyswitch; this schema rejects both.
  const auto probe = fixture("experiments/unpitched-percussion-bridge/probe/Fiddle-Orchestral-UnpitchedProbe-r1.doricolib");
  CHECK(!BridgeMapDocument::compile(probe, error) && error.contains("one percussion map"));
  auto probeRoot = juce::parseXML(probe);
  auto *probeMaps = probeRoot->getChildByName("drumKitNoteMapDefinitions")->getChildByName("entities");
  probeMaps->removeChildElement(probeMaps->getChildElement(1), true);
  CHECK(!BridgeMapDocument::compile(probeRoot->toString(), error));
  CHECK(error.contains("Unsupported percussion entry field: keyswitches"));
  const auto edited = [&](const std::function<void(juce::XmlElement &)> &change) {
    auto root = juce::parseXML(source);
    change(*root->getChildByName("drumKitNoteMapDefinitions")->getChildByName("entities")->getFirstChildElement());
    return BridgeMapDocument::compile(root->toString(), error);
  };
  const auto setText = [](juce::XmlElement &node, const char *tag, const char *value) {
    auto *field = node.getChildByName(tag);
    field->deleteAllChildElements(); field->addTextElement(value);
  };
  CHECK(!edited([&](juce::XmlElement &m) { setText(m, "version", "3"); }) && error.contains("version"));
  CHECK(!edited([&](juce::XmlElement &m) { setText(m, "applyStageTemplateSettings", "true"); }) && error.contains("Stage Template"));
  CHECK(!edited([&](juce::XmlElement &m) { setText(m, "entityID", doc->entityId.toRawUTF8()); }) && error.contains("own entity ID"));
  CHECK(!edited([&](juce::XmlElement &m) { m.createNewChildElement("futureBehavior"); }) && error.contains("futureBehavior"));
  // One instrument's table differing from the rest, in pitch or technique.
  CHECK(!edited([&](juce::XmlElement &m) { setText(*m.getChildByName("entries")->getFirstChildElement(), "pitch", "35"); })
        && error.contains("identical for every instrument"));
  CHECK(!edited([&](juce::XmlElement &m) { setText(*m.getChildByName("entries")->getFirstChildElement(), "techniqueIDs", "pt.accent"); })
        && error.contains("identical for every instrument"));
  CHECK(!edited([&](juce::XmlElement &m) { setText(*m.getChildByName("entries")->getFirstChildElement(), "pitch", "20"); })
        && error.contains("outside the musical range"));
  CHECK(!edited([&](juce::XmlElement &m) {
    auto *entries = m.getChildByName("entries");
    auto *copy = new juce::XmlElement(*entries->getFirstChildElement());
    setText(*copy, "pitch", "90"); entries->addChildElement(copy);
  }) && error.contains("Duplicate percussion technique set"));
  CHECK(!edited([&](juce::XmlElement &m) { setText(*m.getChildByName("entries")->getFirstChildElement(), "techniqueIDs", "pt.roll"); })
        && error.contains("Duplicate percussion technique set"));
  // Dropping Natural from every instrument.
  CHECK(!edited([&](juce::XmlElement &m) {
    for (auto *row : m.getChildByName("entries")->getChildIterator())
      if (row->getChildByName("techniqueIDs")->getAllSubText().trim() == "pt.natural") setText(*row, "techniqueIDs", "pt.natural+pt.accent");
  }) && error.contains("Natural entry"));
  // Format and display text are not identity; the table is.
  const auto renamed = edited([&](juce::XmlElement &m) { setText(m, "name", "Renamed by Dorico"); });
  CHECK(renamed && renamed->contentHash != doc->contentHash && renamed->semanticHash == doc->semanticHash);
  const auto recoded = edited([&](juce::XmlElement &m) {
    for (auto *row : m.getChildByName("entries")->getChildIterator())
      if (row->getChildByName("techniqueIDs")->getAllSubText().trim() == "pt.tremolo") setText(*row, "pitch", "37");
  });
  CHECK(recoded && recoded->semanticHash != doc->semanticHash && recoded->compiled->percussionPitches == std::set<int>({36, 37}));

  BridgeMapProject project;
  project.documents[doc->contentHash] = doc;
  project.assignments[{0, 2}] = doc->contentHash;
  BridgeMapProject restored;
  CHECK(BridgeMapProject::parse(project.serialize(), restored, error));
  CHECK(restored.documents.begin()->second->percussionMapId == doc->percussionMapId);
  const auto other = BridgeMapDocument::compile(source.replace("xmap.user.Fiddle.OrchestralUnpitchedPercussion.r2", "xmap.user.Fiddle.Other.r1"), error);
  CHECK(!other && error.contains("beacon")); // identity changed: restamp would be needed
  NoteStreamTracker tracker;
  tracker.setBridgeMaps(project);
  std::vector<Note> notes;
  NoteStreamTracker::Callbacks callbacks;
  callbacks.onNoteStarted = [&](const Note &note) { notes.push_back(note); };
  tracker.setCallbacks(callbacks);
  initialize(tracker, *doc->compiled);
  tracker.processEvent(cc(102, 2));
  tracker.processEvent(key(36, 68)); CHECK(notes.size() == 1);
  CHECK(!notes.back().notation_dimensions().count("percussion_code"));
  CHECK(notes.back().dynamics_mode() == Note::VELOCITY);
  CHECK(collectInputTechniqueIds(notes.back()) == std::set<std::string>{"pt.natural"});
  // A tremolo on the same pitch: its base names the roll and selects CC1 dynamics.
  tracker.processEvent(cc(102, 32));
  tracker.processEvent(key(36, 56)); CHECK(notes.size() == 2);
  CHECK(notes.back().dynamics_mode() == Note::CC);
  CHECK(collectInputTechniqueIds(notes.back()) == std::set<std::string>{"pt.tremolo"});
  // The same tremolo on the rim: the surface is an add-on, so one sustained
  // note carries both (in r1's pitch-code design this was strokes on a rim pitch).
  tracker.processEvent(cc(106, 3));
  tracker.processEvent(key(36, 72)); CHECK(notes.size() == 3);
  const std::set<std::string> rimTremolo{"pt.rim", "pt.tremolo"};
  CHECK(collectInputTechniqueIds(notes.back()) == rimTremolo);
  // Pitches the map never sends are withheld, after the range test.
  tracker.processEvent(key(70, 72)); CHECK(notes.size() == 3);
  CHECK(tracker.bridgeDiagnostics(0, 2)->lastWithheld == BridgeDecoderState::Withheld::UnmappedPitch);
  tracker.processEvent(key(20, 72)); CHECK(notes.size() == 3);
  CHECK(tracker.bridgeDiagnostics(0, 2)->lastWithheld == BridgeDecoderState::Withheld::OutsideRange);
  tracker.processEvent(key(36, 72)); CHECK(notes.size() == 4);
  // The UI words each reason from its stable key; every reason has its own.
  std::set<std::string> reasonKeys;
  for (int i = 1; i < int(BridgeDecoderState::Withheld::Count); ++i)
    reasonKeys.insert(BridgeDecoderState::key(BridgeDecoderState::Withheld(i)));
  CHECK(reasonKeys.size() == size_t(BridgeDecoderState::Withheld::Count) - 1 && !reasonKeys.count(""));
  CHECK(std::string(BridgeDecoderState::key(BridgeDecoderState::Withheld::OutsideRange)) == "outsideRange");
}

// Dorico sends Init at playback start with the beacon among the other
// commands in no fixed order: first, last, or in the middle.
void initializeOrdered(NoteStreamTracker &tracker, const CompiledBridgeMap &profile, int beaconAt) {
  std::vector<MidiEvent> init;
  for (const auto &d : profile.dimensions) {
    int value = d.number == 102 && !d.key ? 0 : d.reset;
    init.push_back(d.key ? key(d.number, value) : cc(d.number, value));
  }
  std::vector<MidiEvent> beacon;
  for (size_t i = 0; i < profile.beacon.size(); ++i)
    beacon.push_back(key(CompiledBridgeMap::beaconPitches[i], profile.beacon[i]));
  const auto at = beaconAt < 0 ? init.size() : std::min(size_t(beaconAt), init.size());
  init.insert(init.begin() + long(at), beacon.begin(), beacon.end());
  for (const auto &event : init) tracker.processEvent(event);
}

// After a map update, an older project still has the older revision: its
// beacon picks that revision from the archive of installed ones, and the
// chair plays instead of being muted (BridgeRevisionArchive.h).
void testOlderRevisionsPlay() {
  juce::String error;
  const auto r5 = BridgeMapDocument::compile(
      fixture("experiments/orchestral-strings-bridge/r5/Fiddle-Orchestral-Strings-r5.doricolib"), error);
  const auto r4 = BridgeMapDocument::compile(
      fixture("experiments/orchestral-strings-bridge/r4/Fiddle-Orchestral-Strings-r4.doricolib"), error);
  CHECK(r5 && r4 && r4->compiled->beacon != r5->compiled->beacon);
  CHECK(r4->compiled->entityId == r4->entityId.toStdString() && r4->compiled->revision == r4->revision);

  // Families and lookups.
  CHECK(BridgeRevisionArchive::familyOf("xmap.user.Fiddle.OrchestralStrings.r5") == "xmap.user.Fiddle.OrchestralStrings");
  CHECK(BridgeRevisionArchive::familyOf("xmap.user.Fiddle.OrchestralStrings") == "xmap.user.Fiddle.OrchestralStrings");
  CHECK(BridgeRevisionArchive::familyOf("a.b.rc") == "a.b.rc");
  auto archive = std::make_shared<BridgeRevisionArchive>();
  archive->add(r4->compiled);
  archive->add(r5->compiled);
  archive->add(r4->compiled); // the same revision twice is one
  const auto family = BridgeRevisionArchive::familyOf(r5->compiled->entityId);
  CHECK(archive->families.at(family).size() == 2);
  CHECK(archive->find(family, r4->compiled->beacon).map == r4->compiled);
  CHECK(!archive->find("xmap.user.Fiddle.OrchestralBrass", r4->compiled->beacon).map);
  CHECK(!archive->find(family, {1, 1}).map && !archive->find(family, {1, 1}).ambiguous);
  // A revision sharing another's beacon is a clash (refused when publishing)
  // and makes the lookup ambiguous (muted rather than guessed).
  auto clash = std::make_shared<CompiledBridgeMap>(*r5->compiled);
  clash->entityId = family + ".r9";
  clash->revision = 9;
  clash->beacon = r4->compiled->beacon;
  CHECK(archive->collision(*clash) == r4->compiled);
  CHECK(!archive->collision(*r4->compiled));
  auto ambiguous = std::make_shared<BridgeRevisionArchive>(*archive);
  ambiguous->add(clash);
  CHECK(ambiguous->find(family, r4->compiled->beacon).ambiguous);

  CHECK(BridgeRevisionArchive::familyOf("a.b.r") == "a.b.r");
  // r5 pins Dorico's playback options and r4 doesn't, so a note shows which
  // revision decoded it.
  CHECK(r5->compiled->pinnedPlayback && !r4->compiled->pinnedPlayback);

  BridgeMapProject project;
  project.documents[r5->contentHash] = r5;
  project.assignments[{0, 2}] = r5->contentHash;
  struct Run {
    NoteStreamTracker tracker;
    std::vector<Note> notes;
    explicit Run(const BridgeMapProject &project, std::shared_ptr<const BridgeRevisionArchive> archive) {
      tracker.setBridgeMaps(project);
      tracker.setBridgeArchive(std::move(archive));
      NoteStreamTracker::Callbacks callbacks;
      callbacks.onNoteStarted = [this](const Note &note) { notes.push_back(note); };
      tracker.setCallbacks(callbacks);
    }
    bool pinned(size_t i) const { return notes.at(i).notation_dimensions().count(kPinnedPlaybackDimension) > 0; }
  };
  for (const int beaconAt : {0, -1, 3}) {
    Run run(project, archive);
    // The project still has r4. Its Init, replayed, gives the note its base:
    // the note plays straight after Init.
    initializeOrdered(run.tracker, *r4->compiled, beaconAt);
    auto live = run.tracker.bridgeDiagnostics(0, 2);
    CHECK(live && live->beacon == BridgeDecoderState::Beacon::Matched);
    CHECK(live->otherRevision && live->playingRevision == r4->revision && live->assignedRevision == r5->revision);
    run.tracker.processEvent(key(72, 90));
    CHECK(run.notes.size() == 1 && !run.pinned(0));
    // Stopping puts the chair back on r5; the next playback checks again.
    run.tracker.resetForTransportStop();
    live = run.tracker.bridgeDiagnostics(0, 2);
    CHECK(live && !live->otherRevision && live->playingRevision == r5->revision);
    CHECK(live->beacon == BridgeDecoderState::Beacon::Absent);
    // After the template is reapplied the project sends r5.
    initializeOrdered(run.tracker, *r5->compiled, beaconAt);
    live = run.tracker.bridgeDiagnostics(0, 2);
    CHECK(live && live->beacon == BridgeDecoderState::Beacon::Matched && !live->otherRevision);
    run.tracker.processEvent(key(72, 90));
    CHECK(run.notes.size() == 2 && run.pinned(1));
  }
  {
    // Note entry before the first playback fills the replay with old commands;
    // the newest ones (Init and the beacon) are kept, so the switch still works.
    Run run(project, archive);
    for (size_t i = 0; i < BridgeDecoderState::kReplayLimit + 100; ++i) run.tracker.processEvent(cc(102, 0));
    initializeOrdered(run.tracker, *r4->compiled, -1);
    const auto live = run.tracker.bridgeDiagnostics(0, 2);
    CHECK(live && live->beacon == BridgeDecoderState::Beacon::Matched && live->otherRevision);
    run.tracker.processEvent(key(72, 90));
    CHECK(run.notes.size() == 1);
  }
  {
    // Counters survive a switch and a stop; a verified export is of the
    // assigned revision and isn't carried over to another one.
    Run run(project, archive);
    run.tracker.verifyBridge(0, 2);
    initializeOrdered(run.tracker, *r5->compiled, -1);
    run.tracker.processEvent(key(120, 90)); // above the musical range: withheld
    auto live = run.tracker.bridgeDiagnostics(0, 2);
    const auto outside = size_t(BridgeDecoderState::Withheld::OutsideRange);
    CHECK(live && live->withheld[outside] == 1 && live->attested);
    run.tracker.resetForTransportStop();
    initializeOrdered(run.tracker, *r4->compiled, 0);
    live = run.tracker.bridgeDiagnostics(0, 2);
    CHECK(live && live->otherRevision && live->withheld[outside] == 1 && !live->attested);
    run.tracker.resetForTransportStop();
    live = run.tracker.bridgeDiagnostics(0, 2);
    CHECK(live && !live->otherRevision && live->withheld[outside] == 1 && live->attested);
  }
  // Without the archive, or with an ambiguous one, the older copy stays muted.
  for (const auto &available : {std::shared_ptr<BridgeRevisionArchive>{}, ambiguous}) {
    Run run(project, available);
    initializeOrdered(run.tracker, *r4->compiled, -1);
    const auto live = run.tracker.bridgeDiagnostics(0, 2);
    CHECK(live && live->beacon == BridgeDecoderState::Beacon::Mismatched && !live->otherRevision);
    CHECK(live->ambiguousRevision == (available != nullptr));
    run.tracker.processEvent(cc(102, 2));
    run.tracker.processEvent(key(72, 90));
    CHECK(run.notes.empty());
  }
}

void testPlaybackTemplateRecord() {
  // Nothing recorded: the template counts as out of date, with no per-chair detail.
  PlaybackTemplateRecord record;
  auto status = record.compare({{"fl", "flute|0"}});
  CHECK(!status.known && status.dirty && status.added.empty());
  record.known = true;
  record.chairs = {{"fl", "flute|0"}, {"ob", "oboe|1"}, {"cl", "clarinet|2"}};
  status = record.compare(record.chairs);
  CHECK(status.known && !status.dirty);
  // A new chair, a moved chair and a deleted chair.
  status = record.compare({{"fl", "flute|0"}, {"ob", "oboe|5"}, {"fls", "flutes a3|9"}});
  CHECK(status.dirty && status.added == std::vector<juce::String>{"fls"});
  CHECK(status.changed == std::vector<juce::String>{"ob"} && status.removed == 1);
  const auto json = status.toJson();
  CHECK(json["newChairIds"].size() == 1 && json["changedChairIds"][0].toString() == "ob");
  CHECK(int(json["removedCount"]) == 1 && bool(json["known"]) && bool(json["dirty"]));
  // It survives a save and load; a missing or foreign file is "not known".
  const auto file = juce::File::createTempFile(".json");
  CHECK(record.save(file));
  const auto loaded = PlaybackTemplateRecord::load(file);
  CHECK(loaded.known && loaded.chairs == record.chairs);
  file.replaceWithText("{\"schema\": 99}");
  CHECK(!PlaybackTemplateRecord::load(file).known);
  file.deleteFile();
  CHECK(!PlaybackTemplateRecord::load(file).known);

  // An old project restored exactly: the chairs differ from the installed
  // template but match the template it was saved with, so it has its own copy.
  const PlaybackTemplateRecord::Lines older{{"fl", "flute|0"}, {"ob", "oboe|1"}};
  // Never installed (a version saved before Install): still out of date.
  status = record.compare(older, &older);
  CHECK(status.dirty && !status.projectCopy);
  // Installed once, then replaced by today's template: the project's own copy.
  {
    PlaybackTemplateRecord history;
    history.recordInstall(older);
    history.recordInstall(record.chairs);
    CHECK(history.wasInstalled(older) && history.wasInstalled(record.chairs));
    CHECK(history.history.size() == 1);
    // Reinstalling the same template doesn't grow the history.
    history.recordInstall(record.chairs);
    CHECK(history.history.size() == 1);
    // The history survives a save and load.
    const auto historyFile = juce::File::createTempFile(".json");
    CHECK(history.save(historyFile));
    CHECK(PlaybackTemplateRecord::load(historyFile).wasInstalled(older));
    historyFile.deleteFile();
    record = history;
  }
  status = record.compare(older, &older);
  CHECK(status.known && !status.dirty && status.projectCopy);
  CHECK(status.added.empty() && status.changed.empty() && status.removed == 0);
  CHECK(bool(status.toJson()["projectCopy"]));
  // Changing a chair after opening it needs the template again.
  const PlaybackTemplateRecord::Lines edited{{"fl", "flute|0"}, {"ob", "oboe|7"}};
  status = record.compare(edited, &older);
  CHECK(status.dirty && !status.projectCopy && status.changed == std::vector<juce::String>{"ob"});
  // Matching the installed template is simply current.
  CHECK(!record.compare(record.chairs, &older).projectCopy);
  // Without a record nothing is known, project copy or not.
  CHECK(PlaybackTemplateRecord{}.compare(older, &older).dirty);

  // Template lines: a chair's identity and destination, plus the bridge map
  // pinned to its port (0-based) and channel (1-based).
  const std::vector<PlaybackTemplateRecord::Chair> chairs{
      {"vn", "instrument.strings.violin", "Violin 1", "strings", false, 1, 0, 17},
      {"fl", "instrument.wind.flutes.flute", "Flute | 1", "woodwinds", true, 1, 1, 3}};
  const auto lines = PlaybackTemplateRecord::linesFor(
      chairs, "{\"assignments\":[{\"port\":1,\"channel\":2,\"map\":\"strings-r5\"},{\"port\":0,\"channel\":4,\"map\":\"ww-r4\"}]}");
  CHECK(lines.at("vn") == "instrument.strings.violin|Violin 1|strings|T|1|0|17|strings-r5");
  CHECK(lines.at("fl") == "instrument.wind.flutes.flute|Flute | 1|woodwinds|S|1|1|3|ww-r4");

  // Section revisions survive save/load, and legacy records without them fall
  // back to resolving chair lines (even when a chair name contains '|').
  PlaybackTemplateRecord revRecord;
  revRecord.recordInstall(lines, {{"strings", 6}, {"brass", 4}});
  const auto revFile = juce::File::createTempFile(".json");
  CHECK(revRecord.save(revFile));
  const auto loadedRev = PlaybackTemplateRecord::load(revFile);
  revFile.deleteFile();
  CHECK(loadedRev.sectionRevisions.at("strings") == 6 && loadedRev.sectionRevisions.at("brass") == 4);
  const auto resolved = loadedRev.installedSectionRevisions(
      [](const juce::String &entityId, const juce::String &mapHash) -> std::pair<juce::String, int> {
        if (entityId == "instrument.wind.flutes.flute" && mapHash == "ww-r4") return {"woodwinds", 4};
        if (entityId == "instrument.strings.violin" && mapHash == "strings-r5") return {"strings", 5};
        return {{}, 0};
      });
  CHECK(resolved.at("strings") == 6); // higher recorded revision wins
  CHECK(resolved.at("brass") == 4);
  CHECK(resolved.at("woodwinds") == 4); // inferred from legacy chair line

  // matchesInstalled requires a known record and exact chair+map equality.
  CHECK(!PlaybackTemplateRecord{}.matchesInstalled(older));
  CHECK(revRecord.matchesInstalled(revRecord.chairs));
  CHECK(!revRecord.matchesInstalled(older));

  // findMatchingBranches excludes the current branch when attached, includes it first
  // (sameBranch=true) when detached, and sorts remaining matches alphabetically.
  const std::vector<PlaybackTemplateRecord::BranchHead> branchHeads{
      {"b-zebra", "Zebra", "v-match"},
      {"b-alpha", "alpha", "v-match"},
      {"b-old", "Old", "v-old"},
      {"b-main", "Main", "v-match"},
      {"b-empty", "Empty", "v-none"},
  };
  const auto linesForHead = [&](const juce::String &ver) -> std::optional<PlaybackTemplateRecord::Lines> {
    if (ver == "v-match") return revRecord.chairs;
    if (ver == "v-old") return older;
    return std::nullopt;
  };
  const auto attachedMatches = PlaybackTemplateRecord::findMatchingBranches(
      revRecord, branchHeads, linesForHead, "b-main", false);
  CHECK(attachedMatches.size() == 2);
  CHECK(attachedMatches[0].id == "b-alpha" && !attachedMatches[0].sameBranch &&
        attachedMatches[0].chairCount == int(revRecord.chairs.size()));
  CHECK(attachedMatches[1].id == "b-zebra" && !attachedMatches[1].sameBranch);
  const auto detachedMatches = PlaybackTemplateRecord::findMatchingBranches(
      revRecord, branchHeads, linesForHead, "b-main", true);
  CHECK(detachedMatches.size() == 3);
  CHECK(detachedMatches[0].id == "b-main" && detachedMatches[0].sameBranch);
  CHECK(detachedMatches[1].id == "b-alpha" && !detachedMatches[1].sameBranch);
  CHECK(detachedMatches[2].id == "b-zebra" && !detachedMatches[2].sameBranch);
  CHECK(PlaybackTemplateRecord::findMatchingBranches(
            PlaybackTemplateRecord{}, branchHeads, linesForHead, "b-main", true)
            .empty());

  // Status::downgradedMaps and matchingBranches serialize for Chair Manager and the main toolbar.
  PlaybackTemplateRecord::Status downgradeStatus;
  downgradeStatus.downgradedMaps.push_back({"woodwinds", "Orchestral woodwinds", 3, 4});
  downgradeStatus.matchingBranches.push_back({"branch-main", "Orchestra 2026", 42, true});
  const auto dgJson = downgradeStatus.toJson();
  CHECK(dgJson["downgradedMaps"].size() == 1);
  CHECK(dgJson["downgradedMaps"][0]["key"].toString() == "woodwinds");
  CHECK(int(dgJson["downgradedMaps"][0]["currentRevision"]) == 3);
  CHECK(int(dgJson["downgradedMaps"][0]["installedRevision"]) == 4);
  CHECK(dgJson["matchingBranches"].size() == 1);
  CHECK(dgJson["matchingBranches"][0]["id"].toString() == "branch-main");
  CHECK(dgJson["matchingBranches"][0]["name"].toString() == "Orchestra 2026");
  CHECK(int(dgJson["matchingBranches"][0]["chairCount"]) == 42);
  CHECK(bool(dgJson["matchingBranches"][0]["sameBranch"]));

  // findDowngradedMaps compares only planned (active) sections and flags strictly older ones.
  const PlaybackTemplateRecord::SectionRevisions installed{
      {"strings", 6}, {"woodwinds", 4}, {"brass", 4}, {"fretted", 2}, {"unknown", 0}};
  const PlaybackTemplateRecord::SectionRevisions planned{
      {"strings", 5},   // strictly older -> reported
      {"woodwinds", 4}, // equal -> ok
      {"brass", 5},     // newer -> ok
      {"pitched-percussion", 3}, // not installed -> ok
      {"unknown", 1},   // installed rev 0 -> ok
      {"zero-planned", 0}, // planned rev 0 -> ok
  };
  // Note: "fretted" is installed at r2, absent from planned (no chairs) -> not reported.
  const auto downgrades = PlaybackTemplateRecord::findDowngradedMaps(
      installed, planned, {{"strings", "Orchestral strings"}});
  CHECK(downgrades.size() == 1);
  CHECK(downgrades[0].key == "strings");
  CHECK(downgrades[0].label == "Orchestral strings");
  CHECK(downgrades[0].currentRevision == 5);
  CHECK(downgrades[0].installedRevision == 6);
  // Missing label falls back to section key.
  const auto unlabeled = PlaybackTemplateRecord::findDowngradedMaps(installed, {{"strings", 4}});
  CHECK(unlabeled.size() == 1 && unlabeled[0].label == "strings");
}

void tests() {
  testPlaybackTemplateRecord();
  testOlderRevisionsPlay();
  juce::String error;
  const auto source = fixture("experiments/orchestral-strings-bridge/r3/Fiddle-Orchestral-Strings-r3.doricolib");
  auto strings = BridgeMapDocument::compile(source, error);
  if (!strings) throw std::runtime_error(error.toStdString());
  CHECK(strings->compiled->dimensions.size() == 33);
  CHECK(strings->contentHash.length() == 64);
  for (const auto &entry : {std::pair{"Woodwinds", 36}, std::pair{"Brass", 37}}) {
    const auto xml = fixture(("experiments/orchestral-winds-bridge/" + std::string(entry.first == std::string("Brass") ? "brass" : "woodwinds") + "-r1/Fiddle-Orchestral-" + entry.first + "-r1.doricolib").c_str());
    const auto doc = BridgeMapDocument::compile(xml, error);
    if (!doc) throw std::runtime_error(error.toStdString());
    CHECK(doc->compiled->dimensions.size() == size_t(entry.second));
  }
  // No code arithmetic: the category comes from the actual condition, even
  // when Medium's CC102 value is reassigned to a number not congruent to 2.
  auto root = juce::parseXML(source);
  auto *map = root->getChildByName("expressionMapDefinitions")->getChildByName("entities")->getFirstChildElement();
  auto *row = map->getChildByName("playingTechniqueCombinations")->getChildElement(2);
  auto *value = row->getChildByName("switchOnActions")->getFirstChildElement()->getChildByName("param2");
  value->deleteAllChildElements(); value->addTextElement("100");
  auto remapped = BridgeMapDocument::compile(root->toString(), error);
  CHECK(remapped);
  CHECK(remapped->compiled->dimensions[0].values.at(100).length == 2);
  CHECK(remapped->contentHash != strings->contentHash);
  BridgeMapProject project;
  project.documents[strings->contentHash] = strings;
  project.assignments[{0, 2}] = strings->contentHash;
  project.assignments[{1, 2}] = strings->contentHash;
  BridgeMapProject restored;
  CHECK(BridgeMapProject::parse(project.serialize(), restored, error));
  CHECK(restored.serialize() == project.serialize());
  ProjectSettings settings; settings.bridgeMapsJson = project.serialize().toStdString();
  CHECK(ProjectSettings::deserialize(settings.serialize()) == settings);
  CHECK(ProjectSettings::deserialize(ProjectSettings{}.serialize()) == ProjectSettings{});
  // Dorico's default durations keep the V2/V3 form; others round-trip as V4.
  CHECK(settings.serialize().rfind("FIDDLE_SETTINGS_V3\n", 0) == 0);
  for (auto durations : {settings, ProjectSettings{}}) {
    durations.doricoDurationPercents = {80, 40, 20, 110, 100, 70};
    CHECK(durations.serialize().rfind("FIDDLE_SETTINGS_V4\n", 0) == 0);
    CHECK(ProjectSettings::deserialize(durations.serialize()) == durations);
    durations.doricoSwitchLeadTicks = 0;
    CHECK(ProjectSettings::deserialize(durations.serialize()) == durations);
  }
  ProjectSettings lead; lead.doricoSwitchLeadTicks = 30;
  CHECK(lead.serialize().rfind("FIDDLE_SETTINGS_V4\n", 0) == 0);
  CHECK(ProjectSettings::deserialize(lead.serialize()) == lead);
  ProjectSettings dynamics;
  dynamics.doricoDynamics.lowerPower = dynamics.doricoDynamics.upperPower = 1.75;
  dynamics.doricoDynamics.minLevel = -5;
  dynamics.doricoDynamics.accent = 0.6;
  CHECK(dynamics.serialize().rfind("FIDDLE_SETTINGS_V4\n", 0) == 0);
  CHECK(ProjectSettings::deserialize(dynamics.serialize()) == dynamics);
  auto truncated = settings.serialize().substr(0, settings.serialize().find('{'));
  CHECK(!BridgeMapProject::parse(juce::String(ProjectSettings::deserialize(truncated).bridgeMapsJson), restored, error));
  auto corrupt = juce::JSON::parse(project.serialize());
  corrupt["documents"][0].getDynamicObject()->setProperty("contentHash", "wrong");
  CHECK(!BridgeMapProject::parse(juce::JSON::toString(corrupt), restored, error));
  CHECK(restored.serialize() == project.serialize()); // Failure is atomic.
  auto duplicateIdentity = project;
  duplicateIdentity.documents[remapped->contentHash] = remapped;
  CHECK(!BridgeMapProject::parse(duplicateIdentity.serialize(), restored, error));
  CHECK(restored.serialize() == project.serialize());
  auto unknown = juce::parseXML(source);
  auto *def = unknown->getChildByName("expressionMapDefinitions")->getChildByName("entities")->getFirstChildElement();
  def->createNewChildElement("futureBehavior")->addTextElement("1");
  CHECK(!BridgeMapDocument::compile(unknown->toString(), error));
  CHECK(error.contains("futureBehavior"));
  CHECK(!BridgeMapDocument::compile(source.replace("<velocityFactor>1.000000</velocityFactor>", "<velocityFactor>1junk</velocityFactor>"), error));
  CHECK(!BridgeMapDocument::compile(source.replace("<baseSwitchID>1</baseSwitchID>", "<baseSwitchID>0</baseSwitchID>"), error));
  CHECK(!BridgeMapDocument::compile(source.replace("<kScoreLibrary>", "<kScoreLibrary futureBehavior=\"true\">"), error));
  auto reserved = juce::JSON::parse(project.serialize());
  reserved["assignments"][0].getDynamicObject()->setProperty("channel", 1);
  CHECK(!BridgeMapProject::parse(juce::JSON::toString(reserved), restored, error));
  CHECK(restored.serialize() == project.serialize());
  CHECK(!BridgeMapDocument::compile(source.replace("<param2>2</param2>", "<param2>1</param2>"), error));
  CHECK(!BridgeMapDocument::compile(source, error, 0, 127));
  auto formatted = juce::parseXML(source)->toString(juce::XmlElement::TextFormat().singleLine());
  auto equivalent = BridgeMapDocument::compile(formatted, error);
  CHECK(equivalent && equivalent->contentHash == strings->contentHash);

  NoteStreamTracker tracker;
  tracker.setBridgeMaps(project);
  std::vector<Note> notes;
  NoteStreamTracker::Callbacks callbacks;
  callbacks.onNoteStarted = [&](const Note &note) { notes.push_back(note); };
  tracker.setCallbacks(callbacks);
  initialize(tracker, *strings->compiled);
  tracker.processEvent(key(72, 90)); CHECK(notes.empty()); // Not verified.
  tracker.verifyBridge(0, 2);
  tracker.processEvent(key(72, 90)); CHECK(notes.empty()); // Verify invalidates old state.
  initialize(tracker, *strings->compiled);
  tracker.processEvent(cc(102, 2)); tracker.processEvent(cc(105, 2));
  tracker.processEvent(key(72, 90)); CHECK(notes.size() == 1);
  CHECK(collectInputTechniqueIds(notes.back()).count("pt.conVibrato"));
  initialize(tracker, *strings->compiled, 1);
  tracker.processEvent(key(74, 90, 1)); CHECK(notes.size() == 1); // Port isolation.
  tracker.processEvent(cc(105, 127)); tracker.processEvent(key(76, 90)); CHECK(notes.size() == 1); // Invalid is not default.
  tracker.resetForTransportStop();
  tracker.processEvent(key(76, 90)); CHECK(notes.size() == 1);
  tracker.setBridgeMaps(project); // Checkout/reopen loses verification.
  initialize(tracker, *strings->compiled);
  tracker.processEvent(key(76, 90)); CHECK(notes.size() == 1);
  schemaTwo();
  writtenDurations();
  percussion();
  const auto section = [](const juce::String &id) { return bridgeSectionForInstrument(id); };
  CHECK(section("instrument.strings.violin") == BridgeSection::Strings);
  CHECK(section("instrument.strings.violoncello") == BridgeSection::Strings);
  CHECK(section("instrument.strings.viol.bass") == BridgeSection::None); // not viola
  CHECK(section("instrument.strings.contrabass.d") == BridgeSection::Strings);
  CHECK(section("instrument.wind.flute.alto") == BridgeSection::Woodwinds);
  CHECK(section("instrument.wind.flute.pan") == BridgeSection::None);
  CHECK(section("instrument.wind.saxophone.tenor") == BridgeSection::Woodwinds);
  CHECK(section("instrument.wind.saxophone.soprillo") == BridgeSection::None);
  CHECK(section("instrument.wind.recorder.alto") == BridgeSection::None);
  CHECK(section("instrument.brass.horn.f") == BridgeSection::Brass);
  CHECK(section("instrument.brass.horn.tenor") == BridgeSection::None);
  CHECK(section("instrument.brass.tuba.wagner") == BridgeSection::Brass);
  CHECK(section("instrument.brass.sousaphone") == BridgeSection::None);
  CHECK(section("instrument.pitchedpercussion.timpani") == BridgeSection::PitchedPercussion);
  CHECK(section("instrument.pitchedpercussion.bells.tubular.alias.chimes") == BridgeSection::PitchedPercussion);
  CHECK(section("instrument.pitchedpercussion.almglocken") == BridgeSection::None);
  CHECK(section("instrument.keyboard.piano") == BridgeSection::Keyboards);
  CHECK(section("instrument.keyboard.piano.alias.pianoforte") == BridgeSection::Keyboards);
  CHECK(section("instrument.keyboard.piano.electric") == BridgeSection::Keyboards);
  CHECK(section("instrument.keyboard.piano.honky-tonk") == BridgeSection::Keyboards);
  CHECK(section("instrument.keyboard.celesta") == BridgeSection::Keyboards);
  CHECK(section("instrument.keyboard.celesta.alias.celeste") == BridgeSection::Keyboards);
  CHECK(section("instrument.keyboard.harpsichord") == BridgeSection::Keyboards);
  CHECK(section("instrument.keyboard.clavichord") == BridgeSection::Keyboards);
  // Sustained wind/electronic keyboards stay outside the velocity-only Keyboards profile.
  CHECK(section("instrument.keyboard") == BridgeSection::None);
  CHECK(section("instrument.keyboard.organ") == BridgeSection::None);
  CHECK(section("instrument.keyboard.organ.grandstaff") == BridgeSection::None);
  CHECK(section("instrument.keyboard.accordion") == BridgeSection::None);
  CHECK(section("instrument.keyboard.synthesizer") == BridgeSection::None);
  CHECK(section("instrument.generic.grandstaff") == BridgeSection::None);
  CHECK(section("instrument.orchestral.unpitched.snare.drum") == BridgeSection::UnpitchedPercussion);
  CHECK(section("instrument.band.unpitched.tomtom.high.alias.tom-high") == BridgeSection::UnpitchedPercussion);
  CHECK(section("instrument.orchestral.unpitched.hihat.pedal") == BridgeSection::UnpitchedPercussion);
  CHECK(section("instrument.orchestral.unpitched.percussion.1line") == BridgeSection::None);
  CHECK(section("instrument.kit.drumset.basic") == BridgeSection::None);
  CHECK(section("instrument.unpitched.kick.drum") == BridgeSection::None); // not a stem
  CHECK(section("instrument.percussion.other.jam.block.medium-high") == BridgeSection::UnpitchedPercussion);
  CHECK(section("instrument.band.unpitched.marching.snare.drum.kevlar") == BridgeSection::UnpitchedPercussion);
  CHECK(section("instrument.latin.unpitched.cajon.low.alias.box-low-tone") == BridgeSection::UnpitchedPercussion);
  CHECK(section("instrument.kit.wood.blocks") == BridgeSection::None);
  // r4: the remaining single unpitched instruments, aliases and sizes too.
  CHECK(section("instrument.latin.unpitched.castanets") == BridgeSection::UnpitchedPercussion);
  CHECK(section("instrument.latin.unpitched.jawbone.alias.vibraslap") == BridgeSection::UnpitchedPercussion);
  CHECK(section("instrument.band.unpitched.marching.bass.drum.26inch") == BridgeSection::UnpitchedPercussion);
  CHECK(section("instrument.body.hand.claps") == BridgeSection::UnpitchedPercussion);
  CHECK(section("instrument.generic.singlelinepercussion") == BridgeSection::None);
  CHECK(section("instrument.percussion.other.slashes-with-stems") == BridgeSection::None);
  // Fretted r1: every instrument.fretted.* entity, tunings and aliases too,
  // and the guitarrón (UTF-8 in Dorico's ID). Other plucked instruments don't.
  CHECK(section("instrument.fretted.classical-guitar") == BridgeSection::Fretted);
  CHECK(section("instrument.fretted.electric-guitar.dropped-d") == BridgeSection::Fretted);
  CHECK(section("instrument.fretted.5-string-bass-guitar.alias.5-string-bass") == BridgeSection::Fretted);
  CHECK(section("instrument.fretted.14-course-baroque-theorbo") == BridgeSection::Fretted);
  CHECK(section(juce::CharPointer_UTF8("instrument.strings.guitarr\xc3\xb3n")) == BridgeSection::Fretted);
  CHECK(section("instrument.strings.guitarron") == BridgeSection::None);
  CHECK(section("instrument.frettedx") == BridgeSection::None); // not a stem
  CHECK(section("instrument.strings.oud") == BridgeSection::None);
  CHECK(section("instrument.pitchedpercussion.harp") == BridgeSection::None);
  for (const auto &info : bridgeSections()) {
    const auto dir = std::string(info.section == BridgeSection::Strings ? "experiments/orchestral-strings-bridge/r6/"
        : info.section == BridgeSection::Woodwinds ? "experiments/orchestral-winds-bridge/woodwinds-r4/"
        : info.section == BridgeSection::Brass ? "experiments/orchestral-winds-bridge/brass-r4/"
        : info.section == BridgeSection::PitchedPercussion ? "experiments/orchestral-percussion-bridge/pitched-percussion-r3/"
        : info.section == BridgeSection::Fretted ? "experiments/fretted-bridge/fretted-r2/"
        : info.section == BridgeSection::Keyboards ? "experiments/keyboards-bridge/keyboards-r1/"
        : "experiments/unpitched-percussion-bridge/unpitched-percussion-r5/");
    const auto built = BridgeMapDocument::compile(fixture((dir + info.templateFile).c_str()), error);
    if (!built) throw std::runtime_error(std::string(info.templateFile) + ": " + error.toStdString());
    CHECK(built->schema == 2 && built->compiled->pinnedPlayback && built->compiled->pinnedBeatStress);
    CHECK((info.section == BridgeSection::UnpitchedPercussion) == built->compiled->hasPercussionMap);
    // The section's stems and the percussion map's instruments stay in lockstep.
    for (const auto &instrument : built->percussionInstruments)
      CHECK(section(instrument) == info.section);
    if (info.section == BridgeSection::Keyboards) {
      // Every Keyboards base switch carries dynamics on note velocity, not CC1.
      const auto base = std::find_if(built->compiled->dimensions.begin(), built->compiled->dimensions.end(),
          [](const auto &d) { return !d.key && d.number == 102; });
      CHECK(base != built->compiled->dimensions.end() && base->values.size() == 25);
      for (const auto &[code, val] : base->values)
        CHECK(!val.ccDynamics);
      BridgeMapProject kbProject;
      kbProject.documents[built->contentHash] = built;
      kbProject.assignments[{0, 2}] = built->contentHash;
      NoteStreamTracker kbTracker;
      kbTracker.setBridgeMaps(kbProject);
      std::vector<Note> kbNotes;
      NoteStreamTracker::Callbacks kbCallbacks;
      kbCallbacks.onNoteStarted = [&](const Note &note) { kbNotes.push_back(note); };
      kbTracker.setCallbacks(kbCallbacks);
      initialize(kbTracker, *built->compiled);
      kbTracker.processEvent(cc(102, 2)); // Natural, kMedium
      kbTracker.processEvent(cc(106, 1)); // Muffled/Damped
      kbTracker.processEvent(key(60, 64));
      CHECK(kbNotes.size() == 1);
      CHECK(kbNotes[0].dynamics_mode() == Note::VELOCITY);
      CHECK(kbNotes[0].start_velocity() == 64);
      CHECK((collectInputTechniqueIds(kbNotes[0]) == std::set<std::string>{"pt.natural", "pt.muffledDamped"}));
    }
    if (info.section == BridgeSection::UnpitchedPercussion) {
      // r5: r4's 164 instruments + pinned beat stress.
      CHECK(built->percussionInstruments.size() == 164);
      CHECK(built->percussionMapId == "drumkitmap.user.Fiddle.OrchestralUnpitchedPercussion.r5");
      const auto sticking = std::find_if(built->compiled->dimensions.begin(), built->compiled->dimensions.end(),
          [](const auto &d) { return d.values.size() == 3 && d.values.at(2).techniques == std::set<std::string>{"pt.left"}; });
      CHECK(sticking != built->compiled->dimensions.end() &&
            sticking->values.at(3).techniques == std::set<std::string>{"pt.right"});
    }
  }
  std::cout << "Bridge compiler, persistence, corruption, runtime isolation and schema 2 passed\n";
}
} // namespace
int main() { try { tests(); return 0; } catch (const std::exception &e) { std::cerr << e.what() << '\n'; return 1; } }
