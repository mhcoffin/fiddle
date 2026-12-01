#pragma once
#include "BridgeMapDocument.h"
#include "BridgeSections.h"
#include "NoteStreamTracker.h"
#include "ProjectSettingsAction.h"

namespace fiddle {
// Message-thread authoring/session verification; actual decoder state is owned
// by NoteStreamTracker under its MIDI mutex. No file or compiler work in audio.
class BridgeMapCommands {
public:
  BridgeMapCommands(MixerModel &mixer, NoteStreamTracker &tracker, UndoManager &undo,
                    std::function<void()> changed, std::function<bool()> busy)
      : mixer_(mixer), tracker_(tracker), undo_(undo), changed_(std::move(changed)), busy_(std::move(busy)) {
    mixer_.onBridgeMapsChanged = [this](const std::string &json) { restore(json); };
    restore(mixer_.projectSettings().bridgeMapsJson);
  }
  ~BridgeMapCommands() { mixer_.onBridgeMapsChanged = {}; }

  void restore(const std::string &json) {
    BridgeMapProject parsed;
    juce::String error;
    if (!BridgeMapProject::parse(juce::String(json), parsed, error)) {
      error_ = "Bridge restore rejected: " + error;
      mixer_.allNotesOff(); tracker_.rejectBridgeMaps(); return;
    }
    project_ = std::move(parsed); verified_.clear(); error_.clear();
    mixer_.allNotesOff(); tracker_.setBridgeMaps(project_);
  }
  void invalidateVerification() { restore(mixer_.projectSettings().bridgeMapsJson); }

  struct ChairInput { int flatIndex; juce::String entityId; };
  // Template installation: pin one map per orchestral section (the branch's
  // existing pin, else the built-in template) and route each chair's channel
  // to its section's map. Other chairs keep the universal map. Revisions no
  // longer pinned or routed are dropped. Recorded as one undoable change.
  bool applyChairSections(const std::vector<ChairInput> &chairs,
                          const std::function<juce::String(const BridgeSectionInfo &)> &loadTemplate) {
    if (!canChange()) return false;
    BridgeMapProject after;
    for (const auto &info : bridgeSections()) {
      std::shared_ptr<const BridgeMapDocument> doc;
      if (const auto pin = project_.sections.find(info.key); pin != project_.sections.end())
        doc = project_.documents.at(pin->second);
      else {
        juce::String error;
        const auto xml = loadTemplate(info);
        if (xml.isEmpty()) return fail(juce::String("Built-in bridge map is missing: ") + info.templateFile);
        if (!(doc = BridgeMapDocument::compile(xml, error)))
          return fail(juce::String("Built-in bridge map is invalid (") + info.templateFile + "): " + error);
      }
      after.documents[doc->contentHash] = doc;
      after.sections[info.key] = doc->contentHash;
    }
    for (const auto &chair : chairs) {
      const auto *info = bridgeSectionInfo(bridgeSectionForInstrument(chair.entityId));
      if (!info || chair.flatIndex < 0) continue;
      const BridgeMapProject::Endpoint endpoint{chair.flatIndex / 16, chair.flatIndex % 16 + 1};
      if (endpoint == BridgeMapProject::Endpoint{0, 1}) continue; // metronome
      after.assignments[endpoint] = after.sections.at(info->key);
    }
    if (after.serialize() == project_.serialize()) { error_.clear(); return true; }
    return commit(after, "Assign bridge maps by instrument section");
  }
  // The app's built-in section maps (Resources/BridgeMaps), compiled once.
  // A section pinned to another revision can be moved to them.
  using TemplateLoader = std::function<juce::String(const BridgeSectionInfo &)>;
  using ChairProvider = std::function<std::vector<ChairInput>()>;
  void setChairProvider(ChairProvider provider) { chairProvider_ = std::move(provider); }
  void setBuiltIns(const TemplateLoader &loadTemplate) {
    builtIns_.clear();
    for (const auto &info : bridgeSections()) {
      juce::String error;
      const auto xml = loadTemplate(info);
      if (const auto doc = xml.isEmpty() ? nullptr : BridgeMapDocument::compile(xml, error))
        builtIns_[info.key] = doc;
    }
  }
  void setBuiltIns(
      std::map<juce::String, std::shared_ptr<const BridgeMapDocument>> builtIns) {
    builtIns_ = std::move(builtIns);
  }
  bool hasBuiltIns() const { return !builtIns_.empty(); }
  // Pin each listed section (all sections when empty) to its built-in map,
  // and move every channel that used the old pin. When a newly added built-in
  // section is not yet pinned in this project, pins it and routes any matching
  // chairs from `chairs` (or the chair provider). Recorded as one undoable
  // change; Dorico needs the reinstalled playback template afterwards.
  bool useBuiltInSections(const std::vector<juce::String> &keys = {},
                          const std::vector<ChairInput> &explicitChairs = {}) {
    if (!canChange()) return false;
    const auto chairs = explicitChairs.empty() && chairProvider_ ? chairProvider_() : explicitChairs;
    auto after = project_;
    juce::StringArray updated;
    for (const auto &info : bridgeSections()) {
      if (!keys.empty() && std::find(keys.begin(), keys.end(), juce::String(info.key)) == keys.end()) continue;
      const auto builtIn = builtIns_.find(info.key);
      if (builtIn == builtIns_.end()) continue;
      const auto now = builtIn->second->contentHash;
      const auto pin = after.sections.find(info.key);
      if (pin == after.sections.end()) {
        bool routed = false;
        for (const auto &chair : chairs) {
          if (chair.flatIndex <= 0) continue; // unassigned or metronome (port 0, ch 1)
          if (bridgeSectionForInstrument(chair.entityId) != info.section) continue;
          const BridgeMapProject::Endpoint endpoint{chair.flatIndex / 16, chair.flatIndex % 16 + 1};
          if (endpoint == BridgeMapProject::Endpoint{0, 1}) continue;
          after.assignments[endpoint] = now;
          routed = true;
        }
        if (!routed) continue;
        after.documents[now] = builtIn->second;
        after.sections[info.key] = now;
        updated.add(info.label);
        continue;
      }
      const auto old = pin->second;
      if (old == now) continue;
      if (const auto doc = after.documents.find(old);
          doc != after.documents.end() && builtIn->second->revision < doc->second->revision)
        continue;
      after.documents[now] = builtIn->second;
      pin->second = now;
      for (auto &[endpoint, hash] : after.assignments)
        if (hash == old) hash = now;
      updated.add(info.label);
    }
    if (updated.isEmpty()) { error_.clear(); return true; }
    // Drop revisions nothing uses any more, as template installation does.
    for (auto it = after.documents.begin(); it != after.documents.end();) {
      const auto &hash = it->first;
      const bool used = std::any_of(after.sections.begin(), after.sections.end(), [&](const auto &s) { return s.second == hash; })
                        || std::any_of(after.assignments.begin(), after.assignments.end(), [&](const auto &a) { return a.second == hash; });
      it = used ? std::next(it) : after.documents.erase(it);
    }
    return commit(after, updated.size() == 1 ? "Use built-in " + updated[0] + " bridge map"
                                             : juce::String("Use built-in bridge maps"));
  }
  bool publish(const juce::String &source, const juce::String &parent = {}, int low = 21, int high = 114) {
    if (!canChange()) return false;
    auto xml = source;
    if (parent.isNotEmpty()) {
      const auto found = project_.documents.find(parent);
      if (found == project_.documents.end()) return fail("Select the revision to edit first");
      auto root = juce::parseXML(xml);
      auto *defs = root ? root->getChildByName("expressionMapDefinitions") : nullptr;
      auto *entities = defs ? defs->getChildByName("entities") : nullptr;
      auto *map = entities ? entities->getFirstChildElement() : nullptr;
      if (!map || !map->getChildByName("entityID") || !map->getChildByName("version")) return fail("Invalid expression-map XML");
      auto *identity = map->getChildByName("entityID"), *version = map->getChildByName("version");
      identity->deleteAllChildElements(); identity->addTextElement("xmap.user.Fiddle.Bridge." + juce::Uuid().toString().removeCharacters("-"));
      version->deleteAllChildElements(); version->addTextElement(juce::String(found->second->revision + 1));
      // Give the revision its own Dorico mutex identities as well, so importing
      // edited grouping cannot reuse an older revision's group identity.
      if (auto *groups = map->getChildByName("mutualExclusionGroups"))
        for (auto *group : groups->getChildIterator())
          if (auto *id = group->getChildByName("groupID")) {
            id->deleteAllChildElements();
            id->addTextElement("ptmg.user.Fiddle.Bridge." + juce::Uuid().toString().removeCharacters("-"));
          }
      BridgeMapDocument::stampBeacon(*map);
      // A percussion map published with the expression map gets its own new
      // identity and the same version, as the compiler requires.
      if (auto *drums = root->getChildByName("drumKitNoteMapDefinitions"))
        if (auto *drumEntities = drums->getChildByName("entities"))
          for (auto *drumMap : drumEntities->getChildIterator()) {
            auto *drumId = drumMap->getChildByName("entityID"), *drumVersion = drumMap->getChildByName("version");
            if (!drumId || !drumVersion) return fail("Invalid percussion-map XML");
            drumId->deleteAllChildElements(); drumId->addTextElement("drumkitmap.user.Fiddle.Bridge." + juce::Uuid().toString().removeCharacters("-"));
            drumVersion->deleteAllChildElements(); drumVersion->addTextElement(juce::String(found->second->revision + 1));
          }
      xml = root->toString();
    } else {
      // An edited schema-2 map may carry a stale beacon. Restamp only then, so
      // an already-consistent file is published byte for byte.
      juce::String probe;
      if (!BridgeMapDocument::compile(xml, probe, low, high) && probe.contains("Revision beacon does not match"))
        if (auto root = juce::parseXML(xml)) {
          auto *defs = root->getChildByName("expressionMapDefinitions");
          auto *entities = defs ? defs->getChildByName("entities") : nullptr;
          if (auto *map = entities ? entities->getFirstChildElement() : nullptr; map && BridgeMapDocument::stampBeacon(*map))
            xml = root->toString();
        }
    }
    juce::String error;
    const auto doc = BridgeMapDocument::compile(xml, error, low, high);
    if (!doc) return fail(error);
    // Dorico's beacon must name one revision of a family: refuse a revision
    // that would share it with one already installed or in this project.
    if (doc->compiled->schema >= 2) {
      BridgeRevisionArchive known = archive_ ? *archive_ : BridgeRevisionArchive{};
      for (const auto &[hash, existing] : project_.documents) known.add(existing->compiled);
      if (const auto clash = known.collision(*doc->compiled))
        return fail("This revision's beacon matches " + juce::String(clash->entityId) +
                    ", so Dorico couldn't tell them apart. Publish it as a different revision number.");
    }
    for (const auto &[hash, existing] : project_.documents)
      if (existing->entityId == doc->entityId && hash != doc->contentHash)
        return fail("That Dorico map ID already has different content. Publish as a new revision from the selected map.");
    if (project_.documents.count(doc->contentHash)) { error_.clear(); return true; } // already present
    auto after = project_; after.documents[doc->contentHash] = doc;
    return commit(after, "Publish bridge map revision");
  }
  bool importBundle(const juce::String &json) {
    if (!canChange()) return false;
    if (json.trim().isEmpty()) return fail("The bridge bundle is empty");
    BridgeMapProject imported; juce::String error;
    if (!BridgeMapProject::parse(json, imported, error)) return fail(error);
    // Replace only by explicit project-bundle import, recorded in Undo/history.
    return commit(imported, "Import bridge project bundle");
  }
  bool assign(int port, int channel, const juce::String &hash) {
    if (!canChange()) return false;
    if (port < 0 || port >= 16 || channel < 1 || channel > 16 || (port == 0 && channel == 1))
      return fail("Choose port 1–16 and channel 1–16; port 1/channel 1 is reserved for the metronome");
    auto after = project_;
    if (hash.isEmpty()) after.assignments.erase({port, channel});
    else {
      if (!after.documents.count(hash)) return fail("Unknown bridge revision");
      after.assignments[{port, channel}] = hash;
    }
    return commit(after, "Assign bridge revision");
  }
  bool verify(int port, int channel, const juce::String &exportedXml) {
    if (!canChange()) return false;
    // A failed comparison immediately revokes any prior attestation.
    const auto it = project_.assignments.find({port, channel});
    if (it == project_.assignments.end()) return fail("Assign a bridge revision first");
    verified_.erase({port, channel}); tracker_.unverifyBridge(port, channel);
    const auto expected = project_.documents.at(it->second);
    juce::String error;
    const auto actual = BridgeMapDocument::compile(exportedXml, error, expected->musicalLow, expected->musicalHigh);
    // Compare meaning, not formatting: Dorico may reorder rows or rewrite text.
    if (!actual || actual->semanticHash != expected->semanticHash)
      return fail("Dorico export does not match the assigned bridge revision. " + error);
    verified_.insert({port, channel}); tracker_.verifyBridge(port, channel);
    error_.clear(); return true;
  }
  juce::String exportXml(const juce::String &hash) const {
    const auto it = project_.documents.find(hash);
    return it == project_.documents.end() ? juce::String{} : it->second->sourceXml;
  }
  juce::String exportBundle() const { return project_.serialize(); }
  juce::var status(const std::vector<ChairInput> &explicitChairs = {}) const {
    const auto chairs = explicitChairs.empty() && chairProvider_ ? chairProvider_() : explicitChairs;
    auto *o = new juce::DynamicObject(); juce::Array<juce::var> docs, assignments;
    for (const auto &[hash, doc] : project_.documents) {
      auto *d = new juce::DynamicObject(); d->setProperty("hash", hash); d->setProperty("name", doc->name);
      d->setProperty("entityId", doc->entityId); d->setProperty("revision", doc->revision);
      d->setProperty("percussionMapId", doc->percussionMapId);
      d->setProperty("dimensions", int(doc->compiled->dimensions.size())); d->setProperty("sourceXml", doc->sourceXml);
      d->setProperty("low", doc->musicalLow); d->setProperty("high", doc->musicalHigh);
      d->setProperty("schema", doc->schema); docs.add(juce::var(d));
    }
    for (const auto &[ep, hash] : project_.assignments) {
      auto *a = new juce::DynamicObject(); a->setProperty("port", ep.first); a->setProperty("channel", ep.second);
      a->setProperty("hash", hash); a->setProperty("verified", verified_.count(ep) > 0);
      if (const auto live = tracker_.bridgeDiagnostics(ep.first, ep.second)) {
        static const char *beacons[] = {"unsupported", "absent", "matched", "mismatched"};
        a->setProperty("beacon", beacons[int(live->beacon)]);
        // Decoding another revision Dorico's project has instead of the assigned one.
        a->setProperty("otherRevision", live->otherRevision);
        a->setProperty("playingRevision", live->playingRevision);
        a->setProperty("assignedRevision", live->assignedRevision);
        a->setProperty("ambiguousRevision", live->ambiguousRevision);
        a->setProperty("receivedBeacon", juce::Array<juce::var>{live->receivedBeacon[0], live->receivedBeacon[1]});
        a->setProperty("expectedBeacon", juce::Array<juce::var>{live->expectedBeacon[0], live->expectedBeacon[1]});
        a->setProperty("lastWithheld", juce::String(BridgeDecoderState::describe(live->lastWithheld)));
        a->setProperty("lastWithheldReason", juce::String(BridgeDecoderState::key(live->lastWithheld)));
        juce::int64 withheld = 0;
        auto *byReason = new juce::DynamicObject();
        for (size_t i = 0; i < live->withheld.size(); ++i) {
          withheld += juce::int64(live->withheld[i]);
          if (live->withheld[i])
            byReason->setProperty(BridgeDecoderState::key(BridgeDecoderState::Withheld(i)),
                                  juce::int64(live->withheld[i]));
        }
        a->setProperty("withheldNotes", withheld);
        a->setProperty("withheldByReason", juce::var(byReason));
        a->setProperty("invalidCommands", juce::int64(live->invalidCommands));
        a->setProperty("ignoredOffs", juce::int64(live->ignoredOffs));
        a->setProperty("debouncedOffs", juce::int64(live->debouncedOffs));
      }
      assignments.add(juce::var(a));
    }
    juce::Array<juce::var> sections;
    for (const auto &info : bridgeSections()) {
      auto *s = new juce::DynamicObject(); s->setProperty("key", info.key); s->setProperty("label", info.label);
      const auto pin = project_.sections.find(info.key);
      s->setProperty("hash", pin == project_.sections.end() ? juce::String{} : pin->second);
      int pinnedRevision = 0;
      if (pin != project_.sections.end()) {
        if (const auto doc = project_.documents.find(pin->second); doc != project_.documents.end()) {
          pinnedRevision = doc->second->revision;
          s->setProperty("pinsPlayback", doc->second->compiled->pinnedPlayback);
        }
      }
      if (const auto builtIn = builtIns_.find(info.key); builtIn != builtIns_.end()) {
        s->setProperty("builtInName", builtIn->second->name);
        s->setProperty("builtInRevision", builtIn->second->revision);
        s->setProperty("builtInSchema", builtIn->second->schema);
        s->setProperty("builtInPinsPlayback", builtIn->second->compiled->pinnedPlayback);
        const bool differs = pin != project_.sections.end() && pin->second != builtIn->second->contentHash;
        const bool newForChairs = pin == project_.sections.end() && !project_.sections.empty()
                                  && hasChairInSection(chairs, info.section);
        const bool builtInOlder = differs && pinnedRevision > 0 && builtIn->second->revision < pinnedRevision;
        s->setProperty("updateAvailable", (differs && !builtInOlder) || newForChairs);
        s->setProperty("builtInOlder", builtInOlder);
      }
      sections.add(juce::var(s));
    }
    o->setProperty("documents", docs); o->setProperty("assignments", assignments);
    o->setProperty("sections", sections);
    o->setProperty("error", error_); o->setProperty("busy", busy_() || tracker_.hasActiveNotes());
    return juce::var(o);
  }
  void reportError(const juce::String &error) { error_ = error; }
  /// The revisions installed in Dorico's library, for decoding a project's
  /// older copy (passed on to the tracker) and for refusing a revision whose
  /// beacon would clash. hashRevisions maps contentHash -> revision so
  /// PlaybackTemplateRecord can inspect older records that stored only hashes.
  void setArchive(std::shared_ptr<const BridgeRevisionArchive> archive,
                  std::map<juce::String, int> hashRevisions = {}) {
    archive_ = archive;
    archiveRevisions_ = std::move(hashRevisions);
    tracker_.setBridgeArchive(std::move(archive));
  }
  /// Revision of each pinned section that is actually assigned to at least one
  /// chair channel (sections with no chairs aren't written to Dorico's template).
  std::map<juce::String, int> assignedSectionRevisions() const {
    std::set<juce::String> usedHashes;
    for (const auto &[ep, hash] : project_.assignments) usedHashes.insert(hash);
    std::map<juce::String, int> result;
    for (const auto &[key, hash] : project_.sections) {
      if (!usedHashes.count(hash)) continue;
      if (const auto doc = project_.documents.find(hash); doc != project_.documents.end())
        result[key] = doc->second->revision;
    }
    return result;
  }
  /// Revision applyChairSections() would install for a section (its current
  /// pin, or the app's built-in map when unpinned).
  int plannedSectionRevision(const juce::String &key) const {
    if (const auto pin = project_.sections.find(key); pin != project_.sections.end())
      if (const auto doc = project_.documents.find(pin->second); doc != project_.documents.end())
        return doc->second->revision;
    if (const auto builtIn = builtIns_.find(key); builtIn != builtIns_.end())
      return builtIn->second->revision;
    return 0;
  }
  /// Revision for a known bridge-map content hash (from this project, the
  /// app's built-ins, or Dorico's installed library archive).
  int revisionForHash(const juce::String &hash) const {
    if (const auto doc = project_.documents.find(hash); doc != project_.documents.end())
      return doc->second->revision;
    for (const auto &[key, doc] : builtIns_)
      if (doc->contentHash == hash) return doc->revision;
    if (const auto archived = archiveRevisions_.find(hash); archived != archiveRevisions_.end())
      return archived->second;
    return 0;
  }
private:
  static bool hasChairInSection(const std::vector<ChairInput> &chairs, BridgeSection section) {
    for (const auto &chair : chairs) {
      if (chair.flatIndex <= 0) continue; // unassigned or metronome (port 0, ch 1)
      if (bridgeSectionForInstrument(chair.entityId) == section) return true;
    }
    return false;
  }
  bool canChange() {
    if (busy_() || tracker_.hasActiveNotes()) return fail("Stop playback and release auditioned notes before changing or verifying bridge maps");
    return true;
  }
  bool fail(const juce::String &error) { error_ = error; return false; }
  bool commit(const BridgeMapProject &project, const juce::String &label) {
    const auto json = project.serialize();
    if (project.documents.size() > 128 || json.getNumBytesAsUTF8() > 16 * 1024 * 1024)
      return fail("Bridge project exceeds the supported size (128 revisions / 16 MiB)");
    auto settings = mixer_.projectSettings(); settings.bridgeMapsJson = json.toStdString();
    undo_.perform(std::make_unique<SetProjectSettingsAction>(mixer_, std::move(settings), label));
    error_.clear(); if (changed_) changed_(); return true;
  }
  MixerModel &mixer_; NoteStreamTracker &tracker_; UndoManager &undo_;
  std::function<void()> changed_; std::function<bool()> busy_;
  BridgeMapProject project_;
  std::shared_ptr<const BridgeRevisionArchive> archive_;
  std::map<juce::String, int> archiveRevisions_;
  std::map<juce::String, std::shared_ptr<const BridgeMapDocument>> builtIns_;
  ChairProvider chairProvider_;
  std::set<BridgeMapProject::Endpoint> verified_;
  juce::String error_;
};
} // namespace fiddle
