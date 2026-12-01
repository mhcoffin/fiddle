#include "ProjectRestoreService.h"
#include "LuaPlugin.h"
#include "BridgeMapDocument.h"
#include "LegacyStripConversion.h"
#include "ChairBusMigration.h"

#include <deque>
#include <map>
#include <set>
#include <utility>

namespace fiddle {

namespace {

/// Check that a version's audio buses, chair buses and legacy layer routing
/// are well formed and only name saved audio buses. Fills each saved chair
/// bus's sends.
std::optional<std::string> validateBusRouting(
    const versioning::FiddleState &state,
    const std::map<std::string, versioning::StripBlob> &blobs,
    std::map<std::string, std::vector<AudioSend>> &chairSends) {
  std::set<std::string> busIds;
  for (const auto &bus : state.globalState.groupBuses)
    if (bus.id.empty() || !busIds.insert(bus.id).second)
      return "Invalid or duplicate audio bus ID";
  for (const auto &[hash, blob] : blobs) {
    if (!blob.directOutputBusId.empty() && !busIds.count(blob.directOutputBusId))
      return "A saved audio bus destination is missing";
    std::vector<AudioSend> sends;
    if (!blob.sendsJson.empty() && !audioSendsFromJson(juce::JSON::parse(blob.sendsJson), sends))
      return "Invalid saved post-fader sends";
    for (const auto &send : sends)
      if (!busIds.count(send.busId.toStdString()))
        return "A saved send destination is missing";
  }
  for (const auto &chair : state.globalState.chairBuses) {
    if (chair.chairId.empty() || chairSends.count(chair.chairId))
      return "Invalid or duplicate chair bus";
    auto &sends = chairSends[chair.chairId];
    if (!chair.directOutputBusId.empty() && !busIds.count(chair.directOutputBusId))
      return "A saved chair output is missing";
    if (!chair.sendsJson.empty() && !audioSendsFromJson(juce::JSON::parse(chair.sendsJson), sends))
      return "Invalid saved chair sends";
    for (const auto &send : sends)
      if (!busIds.count(send.busId.toStdString()))
        return "A saved chair send destination is missing";
  }
  return std::nullopt;
}

LegacyLayerRouting legacyRoutingOf(const versioning::StripBlob &blob) {
  LegacyLayerRouting routing{blob.directOutputBusId, {}};
  if (!blob.sendsJson.empty())
    audioSendsFromJson(juce::JSON::parse(blob.sendsJson), routing.sends);
  return routing;
}

} // namespace

struct ProjectRestoreService::Session {
  struct QueuedInstrumentLoad {
    MixerStrip *strip = nullptr;
    juce::String stripId;
    int pluginUid = 0;
    juce::PluginDescription description;
    juce::MemoryBlock state;
    uint64_t expectedLoadGeneration = 0;
  };

  bool cancelled = false;
  bool finished = false;
  bool instrumentLoadInFlight = false;
  int pending = 1; // Construction barrier, including synchronous failures.
  uint32_t lastProgressMs = 0;
  bool progressScheduled = false;
  MixerModel *mixer = nullptr;
  Callbacks callbacks;
  std::deque<QueuedInstrumentLoad> instrumentQueue;

  static void complete(const std::shared_ptr<Session> &session) {
    if (session->cancelled || --session->pending != 0)
      return;
    juce::MessageManager::callAsync([session] {
      if (session->cancelled)
        return;
      session->mixer->refreshAudioRouting();
      session->finished = true;
      if (session->callbacks.finished)
        session->callbacks.finished();
    });
  }

  static void notifyProgressThrottled(const std::shared_ptr<Session> &session) {
    if (session->cancelled || !session->callbacks.progress ||
        session->progressScheduled)
      return;
    const auto now = juce::Time::getMillisecondCounter();
    if (session->lastProgressMs != 0 &&
        static_cast<uint32_t>(now - session->lastProgressMs) < 250)
      return;
    session->progressScheduled = true;
    juce::MessageManager::callAsync([session] {
      session->progressScheduled = false;
      if (session->cancelled || session->finished ||
          !session->callbacks.progress)
        return;
      session->lastProgressMs = juce::Time::getMillisecondCounter();
      session->callbacks.progress();
    });
  }

  static void pumpNextInstrument(const std::shared_ptr<Session> &session) {
    if (session->cancelled || session->instrumentLoadInFlight)
      return;

    while (!session->instrumentQueue.empty()) {
      auto req = std::move(session->instrumentQueue.front());
      session->instrumentQueue.pop_front();
      auto *current = session->mixer->getStrip(req.stripId);
      if (current == nullptr || current != req.strip ||
          current->pluginLoadGeneration() != req.expectedLoadGeneration) {
        Session::complete(session);
        continue;
      }

      session->instrumentLoadInFlight = true;

      struct InstrumentTicket {
        std::shared_ptr<Session> session;
        bool settled = false;
        void finishOnMessageThread() {
          if (std::exchange(settled, true))
            return;
          session->instrumentLoadInFlight = false;
          Session::complete(session);
          if (!session->cancelled && !session->instrumentQueue.empty()) {
            Session::notifyProgressThrottled(session);
            juce::Timer::callAfterDelay(16, [s = session]() {
              Session::pumpNextInstrument(s);
            });
          }
        }
        ~InstrumentTicket() {
          if (settled)
            return;
          if (auto *mm = juce::MessageManager::getInstanceWithoutCreating();
              mm && mm->isThisTheMessageThread()) {
            finishOnMessageThread();
          } else if (mm) {
            settled = true;
            juce::MessageManager::callAsync([s = session]() {
              s->instrumentLoadInFlight = false;
              Session::complete(s);
              if (!s->cancelled && !s->instrumentQueue.empty()) {
                Session::notifyProgressThrottled(s);
                juce::Timer::callAfterDelay(16, [s]() {
                  Session::pumpNextInstrument(s);
                });
              }
            });
          }
        }
      };

      auto ticket = std::make_shared<InstrumentTicket>();
      ticket->session = session;
      const auto id = req.stripId;
      const auto uid = req.pluginUid;
      auto bytes = req.state;

      current->loadPlugin(
          req.description, session->mixer->getFormatManager(),
          [session, current, id, uid, bytes = std::move(bytes),
           ticket](bool success) {
            if (!session->cancelled && session->mixer->getStrip(id) == current) {
              if (success) {
                (void)current->consumePluginChangeNotification();
                (void)current->consumePluginExplicitEditNotification();
                (void)current
                    ->consumePluginNonParameterStateChangeNotification();
                if (session->callbacks.instrumentReady)
                  session->callbacks.instrumentReady(*current);
              } else {
                current->markPluginMissing(uid, bytes,
                                           "Plug-in could not be instantiated");
              }
            }
            ticket->finishOnMessageThread();
          },
          req.state);
      return;
    }
  }

  static auto completion(const std::shared_ptr<Session> &session) {
    ++session->pending;
    // insert() may reject without scheduling a load. Also tolerate an API
    // reporting the rejection through its callback before returning false.
    // HostedPluginSlot deliberately discards callbacks for cancelled loads;
    // release the barrier when that last callback copy is destroyed as well.
    struct Ticket {
      std::shared_ptr<Session> session;
      bool delivered = false;
      void finish() {
        if (!std::exchange(delivered, true))
          Session::complete(session);
      }
      ~Ticket() { finish(); }
    };
    auto ticket = std::make_shared<Ticket>();
    ticket->session = session;
    return [ticket](bool, const juce::String &) {
      ticket->finish();
    };
  }
};

ProjectRestoreService::ProjectRestoreService(
    MixerModel &mixer, versioning::VersionStore &versions,
    LibraryRoutingRepository *repository, Callbacks callbacks)
    : mixer_(mixer), versions_(versions), repository_(repository),
      callbacks_(std::move(callbacks)) {}

ProjectRestoreService::~ProjectRestoreService() {
  if (session_)
    session_->cancelled = true;
}

bool ProjectRestoreService::isLoading() const {
  return session_ && !session_->cancelled && !session_->finished;
}

ProjectRestoreService::Result
ProjectRestoreService::restore(const versioning::FiddleState &state) {
  BridgeMapProject bridgeProject;
  juce::String bridgeError;
  if (!BridgeMapProject::parse(juce::String(state.globalState.projectSettings.bridgeMapsJson), bridgeProject, bridgeError))
    return {false, false, "Invalid saved bridge project: " + bridgeError.toStdString()};
  const bool topology = state.routingState.schemaVersion >= 1;
  if (state.routingState.schemaVersion > 3 || (topology && !repository_))
    return {false, false, "Unsupported or unavailable routing schema"};

  // Resolve every blob before touching either the live mixer or session DB.
  std::map<std::string, versioning::StripBlob> blobs;
  auto fetch = [&](const std::string &hash) {
    if (blobs.find(hash) != blobs.end())
      return true;
    auto blob = versions_.getStripBlob(hash);
    if (!blob)
      return false;
    blobs.emplace(hash, std::move(*blob));
    return true;
  };
  for (const auto &hash : state.stripHashes)
    if (!fetch(hash))
      return {false, false, "A saved strip blob is missing"};
  for (const auto &layer : state.routingState.layers)
    if (!fetch(layer.stripHash))
      return {false, false, "A saved layer blob is missing"};

  std::map<std::string, std::vector<AudioSend>> chairSends;
  if (auto error = validateBusRouting(state, blobs, chairSends))
    return {false, false, *error};

  std::vector<ChairRow> chairs;
  std::vector<LayerRow> layers;
  std::map<std::string, std::string> layerHashes;
  // A version saved before chairs existed is converted to chairs, layers and
  // generated libraries (LegacyStripConversion.h). Without a repository (some
  // tests) its strips are restored as they were saved.
  const bool convertLegacy = !topology && repository_;
  std::vector<std::string> generatedLibraries;
  if (convertLegacy) {
    std::vector<std::pair<versioning::Hash, versioning::StripBlob>> strips;
    for (const auto &hash : state.stripHashes)
      strips.emplace_back(hash, blobs.at(hash));
    auto conversion = convertLegacyStrips(strips, repository_->listChairs(),
                                          [] { return juce::Uuid().toString().toStdString(); });
    // Libraries are catalog data, written before the project topology. They
    // stay if the topology is then rejected; they are valid either way.
    for (const auto &generated : conversion.libraries) {
      const auto merged = mergeRestoredLibrary(repository_->captureLibrary(generated.id), generated);
      if (repository_->restoreLibrary(merged) != PatchReplaceResult::replaced)
        return {false, false, "Could not create the library \"" + generated.name + "\" for this version's strips"};
      generatedLibraries.push_back(generated.name);
    }
    for (const auto &map : conversion.maps)
      repository_->insertMapIfAbsent(map);
    chairs = std::move(conversion.chairs);
    layers = std::move(conversion.layers);
    layerHashes = std::move(conversion.layerHashes);
  }
  for (const auto &saved : state.routingState.chairs) {
    chairs.push_back({saved.id, saved.instrumentEntityId, saved.name, saved.family,
                      saved.isSolo ? DoricoRole::solo : DoricoRole::section,
                      saved.ordinal, saved.displayOrder, saved.flatIndex,
                      saved.kitId, saved.kitName});
  }
  for (const auto &saved : state.routingState.layers) {
    const auto &blob = blobs.at(saved.stripHash);
    layers.push_back({saved.id, saved.chairId, saved.patchId, saved.patchName,
                      saved.libraryId, saved.libraryName, saved.position,
                      blob.active, blob.muted, blob.soloed, blob.gainDb,
                      blob.pluginUid, blob.pluginState, blob.expressionMapEntityId,
                      saved.sourcePatchRevision, saved.pluginStateEdited});
    layers.back().pluginMidiChannel = blob.pluginMidiChannel;
    if (const auto map = compilePercussionMap(juce::String::fromUTF8(blob.percussionMapSourceXml.c_str()))) {
      layers.back().percussionMapId = map->entityId;
      layers.back().percussionPlayAs = blob.percussionPlayAs;
    }
  }
  // replaceTopology validates all identities/references before its atomic
  // transaction. Failure must not silently fall back to a different project.
  if ((topology || convertLegacy) && !repository_->replaceTopology(chairs, layers))
    return {false, false, "Could not restore chair/layer topology"};

  auto session = beginSession();
  auto previous = mixer_.detachAllKeepAlive();
  // Also invalidate session verification when restoring an identical registry.
  if (mixer_.onBridgeMapsChanged)
    mixer_.onBridgeMapsChanged(state.globalState.projectSettings.bridgeMapsJson);
  mixer_.setProjectSettings(state.globalState.projectSettings);

  auto restoreRack = [&](StripAudioEngine &engine, const std::vector<uint8_t> &bytes) {
    restoreAudioRack(engine, bytes, session);
  };
  restoreBuses(state, chairSends, session, &previous);

  struct TargetStripSpec {
    juce::String id;
    juce::String chairId;
    juce::String instrumentEntityId;
    juce::String patchId;
    juce::String libraryId;
    juce::String layerName;
    juce::String library;
    juce::String family;
    bool missingPatchReference = false;
    bool isSolo = true;
    int inputPort = -1;
    int inputChannel = -1;
    const versioning::StripBlob *blob = nullptr;
    int matchedPrevIndex = -1;
  };
  std::vector<TargetStripSpec> specs;
  std::map<juce::String, juce::String> chairNames;
  if (topology || convertLegacy) {
    for (const auto &saved : state.routingState.layers)
      layerHashes.emplace(saved.id, saved.stripHash);
    // Repository ordering is the same as ordinary chair/layer materialization.
    for (const auto &chair : repository_->listChairs()) {
      chairNames[juce::String(chair.id)] = juce::String(chair.name);
      for (const auto &layer : repository_->listLayers(chair.id)) {
        const auto patch = repository_->getPatch(layer.patchId);
        TargetStripSpec spec;
        spec.id = layer.id;
        spec.chairId = chair.id;
        spec.instrumentEntityId = chair.instrumentEntityId;
        spec.patchId = layer.patchId;
        spec.libraryId = layer.libraryId;
        spec.layerName = !layer.patchName.empty() ? layer.patchName
                            : patch ? patch->name : "Missing catalog patch";
        spec.library = !layer.libraryName.empty() ? layer.libraryName
            : patch ? versions_.getStorage().getLibraryName(patch->libraryId).value_or("Missing library")
                    : "Missing library";
        spec.missingPatchReference = !patch;
        spec.family = chair.family;
        spec.isSolo = chair.role == DoricoRole::solo;
        spec.inputPort = chair.flatIndex / 16;
        spec.inputChannel = chair.flatIndex % 16;
        spec.blob = &blobs.at(layerHashes.at(layer.id));
        specs.push_back(std::move(spec));
      }
    }
  } else {
    for (const auto &hash : state.stripHashes) {
      const auto &blob = blobs.at(hash);
      TargetStripSpec spec;
      spec.library = blob.library;
      spec.family = blob.family;
      spec.isSolo = blob.isSolo;
      spec.inputPort = blob.inputPort;
      spec.inputChannel = blob.inputChannel;
      spec.blob = &blob;
      specs.push_back(std::move(spec));
    }
  }

  // Match target strips against live detached strips to avoid unloading and
  // re-instantiating unchanged VST3 instruments or insert racks.
  std::vector<bool> claimedPrev(previous.strips.size(), false);
  auto canReuseInstrument = [](const MixerStrip &existing,
                               const versioning::StripBlob &blob) {
    if (blob.pluginUid == 0)
      return false;
    if (existing.pluginStatus() != HostedPluginStatus::loaded ||
        !existing.hasPlugin() || existing.pluginUid != blob.pluginUid)
      return false;
    // Never leak non-empty state into a target strip saved with empty state.
    if (blob.pluginState.empty() && !existing.cachedPluginState().isEmpty())
      return false;
    return true;
  };
  auto stateMatches = [](const MixerStrip &existing,
                         const versioning::StripBlob &blob) {
    const auto cached = existing.cachedPluginState();
    return cached.getSize() == blob.pluginState.size() &&
           (blob.pluginState.empty() ||
            std::memcmp(cached.getData(), blob.pluginState.data(),
                        blob.pluginState.size()) == 0);
  };

  // Pass 1: exact strip ID + reusable instrument (keeps instrument & inserts).
  for (auto &spec : specs) {
    if (spec.id.isEmpty())
      continue;
    for (std::size_t i = 0; i < previous.strips.size(); ++i) {
      if (!claimedPrev[i] && previous.strips[i]->id == spec.id &&
          canReuseInstrument(*previous.strips[i], *spec.blob)) {
        claimedPrev[i] = true;
        spec.matchedPrevIndex = static_cast<int>(i);
        break;
      }
    }
  }
  // Pass 2: unclaimed target needing an instrument matched to an unclaimed live
  // strip with the same pluginUid (preferring byte-identical state).
  for (auto &spec : specs) {
    if (spec.matchedPrevIndex >= 0 || spec.blob->pluginUid == 0)
      continue;
    int fallback = -1;
    for (std::size_t i = 0; i < previous.strips.size(); ++i) {
      if (claimedPrev[i] || !canReuseInstrument(*previous.strips[i], *spec.blob))
        continue;
      if (stateMatches(*previous.strips[i], *spec.blob)) {
        fallback = static_cast<int>(i);
        break;
      }
      if (fallback < 0)
        fallback = static_cast<int>(i);
    }
    if (fallback >= 0) {
      claimedPrev[static_cast<std::size_t>(fallback)] = true;
      spec.matchedPrevIndex = fallback;
    }
  }
  // Pass 3: remaining exact strip ID matches (reuses strip insert FX even if
  // the instrument changed or became empty).
  for (auto &spec : specs) {
    if (spec.matchedPrevIndex >= 0 || spec.id.isEmpty())
      continue;
    for (std::size_t i = 0; i < previous.strips.size(); ++i) {
      if (!claimedPrev[i] && previous.strips[i]->id == spec.id) {
        claimedPrev[i] = true;
        spec.matchedPrevIndex = static_cast<int>(i);
        break;
      }
    }
  }

  // Deduplicate expression-map and percussion-map XML parsing across strips.
  std::map<std::pair<std::string, juce::String>, std::shared_ptr<ExpressionMapData>>
      loadedExpressionMaps;
  std::map<juce::String, std::shared_ptr<const PercussionMap>>
      loadedPercussionMaps;

  int instrumentsReusedUnchanged = 0;
  int instrumentsReusedStateApplied = 0;
  int instrumentsLoadedFresh = 0;

  // Snapshot visited-editor flags before any stripCreated callback mutates
  // MainComponent::instrumentEditors_ during cross-ID strip reuse.
  std::vector<bool> prevEditorVisited(previous.strips.size(), false);
  for (std::size_t i = 0; i < previous.strips.size(); ++i) {
    if (!previous.strips[i])
      continue;
    prevEditorVisited[i] =
        previous.strips[i]->isEditorVisible() ||
        (callbacks_.wasInstrumentEditorVisited &&
         callbacks_.wasInstrumentEditorVisited(previous.strips[i]->id));
  }

  // Versions saved before chair buses kept outputs and sends on each layer.
  // Gather them per chair; they move to the chair bus once all layers exist.
  std::map<juce::String, std::vector<LegacyLayerRouting>> legacyRouting;
  for (const auto &spec : specs) {
    const auto &blob = *spec.blob;
    const bool reused = spec.matchedPrevIndex >= 0;
    std::shared_ptr<MixerStrip> strip =
        reused ? std::move(previous.strips[static_cast<std::size_t>(
                     spec.matchedPrevIndex)])
               : std::make_shared<MixerStrip>();
    auto *current = strip.get();

    const juce::String oldId = reused ? current->id : juce::String{};
    const juce::String targetId =
        spec.id.isNotEmpty()
            ? spec.id
            : (oldId.isNotEmpty() ? oldId : juce::Uuid().toString());
    const bool sameId = reused && oldId == targetId;
    const bool editorVisited =
        reused && prevEditorVisited[static_cast<std::size_t>(
                      spec.matchedPrevIndex)];

    if (reused) {
      current->allNotesOff();
      current->clearAnnotations();
      if (!sameId) {
        current->closeEditor();
        current->audioEngine().closeEditors();
      }
    }

    current->id = targetId;
    current->chairId = spec.chairId;
    current->setInstrumentEntityId(spec.instrumentEntityId);
    current->patchId = spec.patchId;
    current->libraryId = spec.libraryId;
    current->layerName = spec.layerName;
    current->library = spec.library;
    current->missingPatchReference = spec.missingPatchReference;
    current->family = spec.family;
    current->isSolo = spec.isSolo;
    current->setInputAssignment(spec.inputPort, spec.inputChannel);
    current->setActive(blob.active);
    current->setMuted(blob.muted);
    current->setSoloed(blob.soloed);
    current->setGainDb(blob.gainDb);

    const auto key = MixerModel::chairBusKey(*current);
    legacyRouting[key].push_back(legacyRoutingOf(blob));
    if (!chairNames.count(key))
      chairNames[key] = current->layerName.isNotEmpty() ? current->layerName
                                                        : current->library;

    mixer_.insertStripAt(std::move(strip), mixer_.size());
    if (reused)
      current->allNotesOff();
    if (callbacks_.stripCreated)
      callbacks_.stripCreated(*current);

    if (!blob.expressionMapEntityId.empty() && callbacks_.loadMap) {
      const auto sourceXml = juce::String::fromUTF8(
          blob.expressionMapSourceXml.data(),
          static_cast<int>(blob.expressionMapSourceXml.size()));
      const auto sourcePath =
          juce::String::fromUTF8(blob.expressionMapPath.c_str());
      const bool alreadyAssigned =
          reused && current->expressionMap &&
          current->expressionMap->entityID == blob.expressionMapEntityId &&
          current->expressionMapPath == sourcePath &&
          current->expressionMapSourceXml == sourceXml;
      if (!alreadyAssigned) {
        const auto cacheKey =
            std::make_pair(blob.expressionMapEntityId, sourceXml);
        auto it = loadedExpressionMaps.find(cacheKey);
        if (it == loadedExpressionMaps.end()) {
          it = loadedExpressionMaps
                   .emplace(cacheKey, callbacks_.loadMap(
                                          blob.expressionMapEntityId, sourceXml))
                   .first;
        }
        if (it->second)
          current->setExpressionMapAssignment(
              {it->second, sourcePath, sourceXml});
        else if (reused)
          current->setExpressionMapAssignment({nullptr, {}, {}});
      }
    } else if (reused && current->expressionMap) {
      current->setExpressionMapAssignment({nullptr, {}, {}});
    }

    if (!blob.percussionMapSourceXml.empty()) {
      const auto sourceXml =
          juce::String::fromUTF8(blob.percussionMapSourceXml.c_str());
      const bool alreadyAssigned =
          reused && current->percussionMap &&
          current->percussionMapSourceXml == sourceXml &&
          current->percussionPlayAs == blob.percussionPlayAs;
      if (!alreadyAssigned) {
        auto it = loadedPercussionMaps.find(sourceXml);
        if (it == loadedPercussionMaps.end())
          it = loadedPercussionMaps
                   .emplace(sourceXml, compilePercussionMap(sourceXml))
                   .first;
        if (it->second)
          current->setPercussionMapAssignment(
              keepingPlayAs({it->second, sourceXml}, blob.percussionPlayAs));
        else if (reused)
          current->setPercussionMapAssignment({});
      }
    } else if (reused && current->percussionMap) {
      current->setPercussionMapAssignment({});
    }

    current->setPluginMidiChannel(blob.pluginMidiChannel);

    std::vector<std::shared_ptr<LuaPlugin>> luaChain;
    luaChain.reserve(blob.luaPluginFileNames.size());
    for (std::size_t i = 0; i < blob.luaPluginFileNames.size(); ++i) {
      const auto &name = blob.luaPluginFileNames[i];
      const auto path = callbacks_.resolveLua ? callbacks_.resolveLua(name) : "";
      // The version's own copy of the script when it has one, so an edited
      // or missing file doesn't change how it plays (docs/lua-scripts.md).
      // Otherwise an unloaded placeholder keeps the ordered reference, so a
      // later save cannot silently erase project intent.
      luaChain.push_back(restoreLuaPlugin(
          name, savedLuaSource(blob.luaPluginSources, blob.luaPluginFileNames, i),
          path, savedLuaSource(blob.luaPluginStates, blob.luaPluginFileNames, i)));
    }
    current->setLuaPlugins(std::move(luaChain));

    restoreRack(current->audioEngine(), blob.audioInsertState);

    if (blob.pluginUid == 0) {
      if (reused)
        current->unloadPlugin();
      current->pluginUid = 0;
      continue;
    }

    const juce::MemoryBlock bytes(blob.pluginState.data(),
                                  blob.pluginState.size());
    if (reused && canReuseInstrument(*current, blob)) {
      current->setPluginBypassed(false);
      if (!editorVisited && stateMatches(*current, blob)) {
        (void)current->consumePluginChangeNotification();
        (void)current->consumePluginExplicitEditNotification();
        (void)current->consumePluginNonParameterStateChangeNotification();
        if (callbacks_.instrumentReady)
          callbacks_.instrumentReady(*current);
        ++instrumentsReusedUnchanged;
        continue;
      }
      if (!bytes.isEmpty() &&
          current->applyPluginState(bytes.getData(),
                                    static_cast<int>(bytes.getSize()), false)) {
        (void)current->consumePluginChangeNotification();
        (void)current->consumePluginExplicitEditNotification();
        (void)current->consumePluginNonParameterStateChangeNotification();
        if (callbacks_.instrumentReady)
          callbacks_.instrumentReady(*current);
        ++instrumentsReusedStateApplied;
        continue;
      }
    }

    if (reused)
      current->unloadPlugin();
    current->pluginUid = blob.pluginUid;
    const auto description = callbacks_.findInstrument
                                 ? callbacks_.findInstrument(blob.pluginUid)
                                 : std::nullopt;
    if (!description) {
      current->markPluginMissing(
          blob.pluginUid, bytes, "Plug-in is not present in the scanned catalog");
      continue;
    }
    current->markPluginLoading(*description, bytes);
    ++session->pending;
    session->instrumentQueue.push_back(
        {current, targetId, blob.pluginUid, *description, bytes,
         current->pluginLoadGeneration()});
    ++instrumentsLoadedFresh;
  }

  auto inexactChairRouting = migrateLegacyRouting(legacyRouting, chairSends, chairNames);

  MasterAudioSnapshot masterSnapshot;
  masterSnapshot.gainDb = state.globalState.masterGainDb;
  masterSnapshot.inserts.reserve(state.globalState.masterInserts.size());
  for (const auto &saved : state.globalState.masterInserts) {
    MasterInsertSnapshot insert;
    insert.slotId = saved.slotId;
    insert.description.pluginFormatName = saved.formatName;
    insert.description.uniqueId = saved.uniqueId;
    insert.description.fileOrIdentifier = saved.fileOrIdentifier;
    insert.description.manufacturerName = saved.manufacturer;
    insert.description.name = saved.name;
    insert.description.category = saved.category;
    insert.description.version = saved.pluginVersion;
    insert.description.numInputChannels = saved.numInputChannels;
    insert.description.numOutputChannels = saved.numOutputChannels;
    insert.bypassed = saved.bypassed;
    insert.pluginState =
        juce::MemoryBlock(saved.pluginState.data(), saved.pluginState.size());
    masterSnapshot.inserts.push_back(std::move(insert));
  }
  mixer_.masterAudio().reconcile(
      masterSnapshot, mixer_.getFormatManager(),
      [&session] { return Session::completion(session); }, false);

  mixer_.retireDetached(std::move(previous));
  mixer_.refreshAudioRouting();
  if (!session->instrumentQueue.empty()) {
    // Let the caller push the updated mixer state (with loading spinners) and
    // WKWebView paint a frame before the first blocking VST3 instantiation runs.
    juce::Timer::callAfterDelay(30, [session] {
      Session::pumpNextInstrument(session);
    });
  }
  Session::complete(session);
  return {true,
          topology || convertLegacy,
          {},
          std::move(generatedLibraries),
          std::move(inexactChairRouting),
          instrumentsReusedUnchanged,
          instrumentsReusedStateApplied,
          instrumentsLoadedFresh};
}

std::shared_ptr<ProjectRestoreService::Session> ProjectRestoreService::beginSession() {
  if (session_)
    session_->cancelled = true;
  auto session = std::make_shared<Session>();
  session_ = session;
  session->mixer = &mixer_;
  session->callbacks = callbacks_;
  return session;
}

void ProjectRestoreService::restoreAudioRack(StripAudioEngine &engine,
                                             const std::vector<uint8_t> &bytes,
                                             const std::shared_ptr<Session> &session) {
  const auto snapshot =
      bytes.empty() ? StripAudioSnapshot{}
                    : deserializeStripAudioSnapshot(bytes.data(), bytes.size());
  engine.reconcile(
      snapshot, mixer_.getFormatManager(),
      [&session] { return Session::completion(session); }, false);
}

void ProjectRestoreService::restoreBuses(
    const versioning::FiddleState &state,
    const std::map<std::string, std::vector<AudioSend>> &chairSends,
    const std::shared_ptr<Session> &session,
    MixerModel::DetachedState *previous) {
  auto takeGroupBus = [&](const juce::String &id) -> std::shared_ptr<GroupBus> {
    if (!previous)
      return nullptr;
    for (auto &bus : previous->groupBuses) {
      if (bus && bus->id == id)
        return std::move(bus);
    }
    return nullptr;
  };
  auto takeChairBus = [&](const juce::String &chairKey) -> std::shared_ptr<GroupBus> {
    if (!previous)
      return nullptr;
    const auto busId = MixerModel::chairBusId(chairKey);
    for (auto &bus : previous->chairBuses) {
      if (bus && bus->id == busId)
        return std::move(bus);
    }
    return nullptr;
  };

  for (const auto &saved : state.globalState.groupBuses) {
    auto bus = takeGroupBus(saved.id);
    if (!bus) {
      bus = std::make_shared<GroupBus>();
      bus->id = saved.id;
    }
    bus->name = saved.name;
    bus->setGainDb(saved.gainDb);
    bus->setMuted(saved.muted);
    bus->setSoloed(saved.soloed);
    auto *restored = bus.get();
    mixer_.insertGroupBusAt(std::move(bus), static_cast<int>(mixer_.getAllGroupBuses().size()));
    if (callbacks_.busCreated)
      callbacks_.busCreated(*restored);
    restoreAudioRack(restored->audioEngine(), saved.audioInsertState, session);
  }

  for (const auto &saved : state.globalState.chairBuses) {
    GroupBus *chair = nullptr;
    if (auto reused = takeChairBus(juce::String(saved.chairId))) {
      chair = mixer_.insertChairBus(std::move(reused));
      if (chair && callbacks_.busCreated)
        callbacks_.busCreated(*chair);
    } else {
      chair = mixer_.ensureChairBus(juce::String(saved.chairId));
    }
    chair->setGainDb(saved.gainDb);
    chair->setMuted(saved.muted);
    chair->setSoloed(saved.soloed);
    chair->directOutputBusId = saved.directOutputBusId;
    chair->sends = chairSends.at(saved.chairId);
    restoreAudioRack(chair->audioEngine(), saved.audioInsertState, session);
  }
}

std::vector<std::string> ProjectRestoreService::migrateLegacyRouting(
    const std::map<juce::String, std::vector<LegacyLayerRouting>> &legacyRouting,
    const std::map<std::string, std::vector<AudioSend>> &chairSends,
    const std::map<juce::String, juce::String> &chairNames) {
  std::vector<std::string> inexactChairRouting;
  for (const auto &[key, layers] : legacyRouting) {
    if (chairSends.count(key.toStdString()) ||
        std::all_of(layers.begin(), layers.end(), [](const auto &layer) {
          return layer.output.isEmpty() && layer.sends.empty();
        }))
      continue;
    const auto migrated = migrateChairRouting(layers, [] { return juce::Uuid().toString(); });
    auto *chair = mixer_.ensureChairBus(key);
    chair->directOutputBusId = migrated.output;
    chair->sends = migrated.sends;
    if (!migrated.exact) {
      const auto name = chairNames.find(key);
      inexactChairRouting.push_back(
          (name != chairNames.end() ? name->second : key).toStdString());
    }
  }
  return inexactChairRouting;
}

ProjectRestoreService::Result
ProjectRestoreService::restoreBusRouting(const versioning::FiddleState &state) {
  std::map<std::string, versioning::StripBlob> blobs;
  for (const auto &layer : state.routingState.layers) {
    auto blob = versions_.getStripBlob(layer.stripHash);
    if (!blob)
      return {false, false, "A saved layer blob is missing"};
    blobs.emplace(layer.stripHash, std::move(*blob));
  }
  std::map<std::string, std::vector<AudioSend>> chairSends;
  if (auto error = validateBusRouting(state, blobs, chairSends))
    return {false, false, *error};

  auto session = beginSession();
  for (auto *bus : mixer_.getAllGroupBuses()) {
    const auto id = bus->id;
    mixer_.removeGroupBus(id);
  }
  restoreBuses(state, chairSends, session);

  // Layers already in the mixer whose saved record still carries routing
  // (a version saved before chair buses) move it to their chair bus.
  std::map<juce::String, std::vector<LegacyLayerRouting>> legacyRouting;
  for (const auto &layer : state.routingState.layers)
    if (auto *strip = mixer_.getStrip(juce::String(layer.id)))
      legacyRouting[MixerModel::chairBusKey(*strip)].push_back(
          legacyRoutingOf(blobs.at(layer.stripHash)));
  std::map<juce::String, juce::String> chairNames;
  for (const auto &chair : state.routingState.chairs)
    chairNames[juce::String(chair.id)] = juce::String(chair.name);
  auto inexactChairRouting = migrateLegacyRouting(legacyRouting, chairSends, chairNames);

  mixer_.refreshAudioRouting();
  Session::complete(session);
  return {true, false, {}, {}, std::move(inexactChairRouting)};
}

} // namespace fiddle
