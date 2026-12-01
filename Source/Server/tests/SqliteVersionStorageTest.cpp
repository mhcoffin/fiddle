#include "../SqliteVersionStorage.h"
#include "../StartupVersionIdentity.h"

#include <iostream>
#include <mutex>
#include <sqlite3.h>

namespace {

int passed = 0;
int failed = 0;

#define CHECK(condition)                                                       \
  do {                                                                         \
    if (condition)                                                             \
      ++passed;                                                                \
    else {                                                                     \
      ++failed;                                                                \
      std::cerr << "FAIL [" << __FILE__ << ':' << __LINE__                     \
                << "]: " << #condition << std::endl;                           \
    }                                                                          \
  } while (false)

bool execute(sqlite3 *database, const char *sql) {
  return sqlite3_exec(database, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
}

void createSchema(sqlite3 *database) {
  // Deliberately use the legacy strip_blobs shape. Constructing the storage
  // adapter must migrate it before preparing its statements.
  CHECK(execute(database,
                "CREATE TABLE strip_blobs (hash TEXT PRIMARY KEY, library_id "
                "TEXT, library TEXT, family TEXT, is_solo INTEGER, input_port "
                "INTEGER, input_channel INTEGER, plugin_uid INTEGER, gain_db "
                "REAL, expression_map TEXT, plugin_state BLOB)"));
  CHECK(execute(database,
                "CREATE TABLE fiddle_states (hash TEXT PRIMARY KEY, "
                "master_gain REAL, strip_hashes TEXT, audio_schema INTEGER, "
                "master_state BLOB)"));
  CHECK(execute(database,
                "CREATE TABLE versions (id TEXT PRIMARY KEY, state_hash TEXT, "
                "branch_id TEXT, parent_id TEXT, merge_parent_id TEXT, "
                "created_at TEXT DEFAULT CURRENT_TIMESTAMP)"));
  CHECK(execute(database,
                "CREATE TABLE branches (id TEXT PRIMARY KEY, name TEXT, "
                "head_id TEXT)"));
  CHECK(execute(database,
                "CREATE TABLE libraries (id TEXT PRIMARY KEY, name TEXT, "
                "vendor TEXT, variant TEXT)"));
}

void testStripStateRoundTripsThroughMigratedSqlite() {
  sqlite3 *database = nullptr;
  CHECK(sqlite3_open(":memory:", &database) == SQLITE_OK);
  createSchema(database);

  // A legacy snapshot should retain the behaviour it had before these fields
  // existed: active, unmuted, unsoloed, with no Lua plug-ins.
  CHECK(execute(database,
                "INSERT INTO strip_blobs "
                "(hash, library_id, library, family, is_solo, input_port, "
                "input_channel, plugin_uid, gain_db, expression_map) VALUES "
                "('legacy', 'library-1', 'Test', 'Strings', 1, 0, 1, 42, "
                "-3.0, 'xmap-1')"));

  std::mutex mutex;
  {
    fiddle::versioning::SqliteVersionStorage storage(database, mutex);

    const auto legacy = storage.getStripBlob("legacy");
    CHECK(legacy.has_value());
    CHECK(legacy && legacy->active);
    CHECK(legacy && !legacy->muted);
    CHECK(legacy && !legacy->soloed);
    CHECK(legacy && legacy->luaPluginFileNames.empty());

    fiddle::versioning::StripBlob strip;
    strip.libraryId = "library-2";
    strip.library = "Orchestral Strings";
    strip.family = "Violins";
    strip.isSolo = false;
    strip.active = false;
    strip.muted = true;
    strip.soloed = true;
    strip.inputPort = 2;
    strip.inputChannel = 7;
    strip.pluginUid = 876;
    strip.gainDb = -6.5f;
    strip.expressionMapEntityId = "xmap-2";
    strip.expressionMapPath = "/removed/imported.doricolib";
    strip.expressionMapSourceXml = "<saved-expression-map/>";
    strip.directOutputBusId = "strings-bus";
    strip.sendsJson = R"([{"id":"send-1","busId":"reverb","gainDb":-12,"enabled":true}])";
    strip.pluginState = {0, 1, 2, 255};
    strip.audioInsertState = {9, 8, 7, 6, 5};
    strip.luaPluginFileNames = {"first.lua", "second.lua"};
    // Layers without saved script copies hash as before.
    const auto hashWithoutSources = strip.computeHash();
    strip.luaPluginSources = {"", ""};
    CHECK(strip.computeHash() == hashWithoutSources);
    strip.luaPluginSources = {"return { name = 'First' }\n", "-- a: b\n12:34"};
    CHECK(strip.computeHash() != hashWithoutSources);
    // Scripts enabled on their defaults hash as before.
    const auto hashWithoutStates = strip.computeHash();
    strip.luaPluginStates = {"", ""};
    CHECK(strip.computeHash() == hashWithoutStates);
    strip.luaPluginStates = {"!", "6:amounti7;"};
    CHECK(strip.computeHash() != hashWithoutStates);
    strip.percussionMapSourceXml = "<saved-percussion-map/>";
    // Play as is part of the strip; a layer without one hashes as before.
    const auto hashWithoutPlayAs = strip.computeHash();
    strip.percussionPlayAs = "instrument.band.unpitched.tomtom.medium";
    CHECK(strip.computeHash() != hashWithoutPlayAs);

    const auto hash = strip.computeHash();
    storage.putStripBlob(hash, strip);
    const auto restored = storage.getStripBlob(hash);
    CHECK(restored.has_value());
    CHECK(restored && !restored->active);
    CHECK(restored && restored->muted);
    CHECK(restored && restored->soloed);
    CHECK(restored &&
          restored->luaPluginFileNames == strip.luaPluginFileNames);
    CHECK(restored && restored->luaPluginSources == strip.luaPluginSources);
    CHECK(restored && restored->luaPluginStates == strip.luaPluginStates);
    CHECK(restored && restored->pluginState == strip.pluginState);
    CHECK(restored && restored->audioInsertState == strip.audioInsertState);
    CHECK(restored && restored->directOutputBusId == "strings-bus");
    CHECK(restored && restored->sendsJson == strip.sendsJson);
    CHECK(restored && restored->expressionMapPath == strip.expressionMapPath);
    CHECK(restored &&
          restored->expressionMapSourceXml == strip.expressionMapSourceXml);
    CHECK(restored && restored->percussionMapSourceXml == strip.percussionMapSourceXml);
    CHECK(restored && restored->percussionPlayAs == strip.percussionPlayAs);
    CHECK(restored && restored->computeHash() == hash);
    fiddle::versioning::StripBlob plain;
    CHECK(plain.serializeForHash().find("percussionPlayAs") == std::string::npos);
  }

  CHECK(sqlite3_close(database) == SQLITE_OK);
}

void testMuteAndSoloParticipateInStripIdentity() {
  fiddle::versioning::StripBlob base;
  base.libraryId = "library-1";
  base.inputPort = 0;
  base.inputChannel = 1;

  auto muted = base;
  muted.muted = true;
  auto soloed = base;
  soloed.soloed = true;

  CHECK(base.computeHash() != muted.computeHash());
  CHECK(base.computeHash() != soloed.computeHash());
  CHECK(muted.computeHash() != soloed.computeHash());

  auto imported = base;
  imported.expressionMapEntityId = "map.imported";
  imported.expressionMapPath = "/first/map.doricolib";
  imported.expressionMapSourceXml = "<first/>";
  auto changedImport = imported;
  changedImport.expressionMapSourceXml = "<second/>";
  CHECK(base.computeHash() != imported.computeHash());
  CHECK(imported.computeHash() != changedImport.computeHash());
}

void testMasterAudioRoundTripsThroughSqlite() {
  sqlite3 *database = nullptr;
  CHECK(sqlite3_open(":memory:", &database) == SQLITE_OK);
  createSchema(database);

  std::mutex mutex;
  {
    fiddle::versioning::SqliteVersionStorage storage(database, mutex);
    fiddle::versioning::FiddleState state;
    state.globalState.audioSchemaVersion = 2;
    state.globalState.masterGainDb = -4.5f;
    state.stripHashes = {"strip-a", "strip-b"};

    fiddle::versioning::PluginSlotBlob effect;
    effect.slotId = "master-fx-1";
    effect.formatName = "VST3";
    effect.uniqueId = 876;
    effect.fileOrIdentifier = "/test/eq.vst3";
    effect.manufacturer = "Test Maker";
    effect.name = "Test EQ";
    effect.category = "EQ";
    effect.pluginVersion = "2.0";
    effect.numInputChannels = 2;
    effect.numOutputChannels = 2;
    effect.bypassed = true;
    effect.pluginState = {0, 1, 2, 255};
    state.globalState.masterInserts.push_back(effect);

    fiddle::versioning::GroupBusBlob bus;
    bus.id = "strings-bus";
    bus.name = "Strings";
    bus.gainDb = -2.0f;
    bus.muted = true;
    bus.audioInsertState = {7, 6, 5, 4};
    state.globalState.groupBuses.push_back(bus);

    fiddle::versioning::ChairBusBlob chairBus;
    chairBus.chairId = "chair-1";
    chairBus.gainDb = -4.0f;
    chairBus.soloed = true;
    chairBus.directOutputBusId = "strings-bus";
    chairBus.sendsJson = R"([{"id":"s","busId":"strings-bus","gainDb":-6,"enabled":true}])";
    chairBus.audioInsertState = {1, 2, 3};
    const auto hashWithoutChairBuses = state.globalState.computeHash();
    state.globalState.chairBuses.push_back(chairBus);
    // Default chair buses aren't saved, so older projects keep their hashes.
    CHECK(state.globalState.computeHash() != hashWithoutChairBuses);

    state.routingState.schemaVersion = 1;
    fiddle::versioning::ChairSnapshot chair;
    chair.id = "chair-1";
    chair.instrumentEntityId = "instrument.strings.violin";
    chair.name = "Violin I";
    chair.family = "Strings";
    chair.isSolo = false;
    chair.ordinal = 1;
    chair.displayOrder = 3;
    chair.flatIndex = 17;
    state.routingState.chairs.push_back(chair);

    fiddle::versioning::LayerSnapshot layer;
    layer.id = "layer-1";
    layer.chairId = chair.id;
    layer.patchId = "removed-patch";
    layer.patchName = "Elite Violins I";
    layer.libraryId = "elite";
    layer.libraryName = "Elite Strings";
    layer.position = 2;
    layer.stripHash = "strip-a";
    state.routingState.layers.push_back(layer);

    const auto hash = state.computeHash();
    storage.putFiddleState(hash, state);
    const auto restored = storage.getFiddleState(hash);
    CHECK(restored.has_value());
    CHECK(restored && restored->stripHashes == state.stripHashes);
    CHECK(restored && restored->globalState.masterGainDb == -4.5f);
    CHECK(restored && restored->globalState.audioSchemaVersion == 2);
    CHECK(restored && restored->globalState.masterInserts.size() == 1);
    CHECK(restored &&
          restored->globalState.masterInserts.front().slotId == "master-fx-1");
    CHECK(restored &&
          restored->globalState.masterInserts.front().name == "Test EQ");
    CHECK(restored && restored->globalState.masterInserts.front().bypassed);
    CHECK(restored && restored->globalState.masterInserts.front().pluginState ==
                          effect.pluginState);
    CHECK(restored && restored->globalState.groupBuses.size() == 1);
    CHECK(restored &&
          restored->globalState.groupBuses.front().id == "strings-bus");
    CHECK(restored &&
          restored->globalState.groupBuses.front().name == "Strings");
    CHECK(restored && restored->globalState.groupBuses.front().muted);
    CHECK(restored &&
          restored->globalState.groupBuses.front().audioInsertState ==
              bus.audioInsertState);
    CHECK(restored && restored->globalState.chairBuses.size() == 1);
    if (restored && restored->globalState.chairBuses.size() == 1) {
      const auto &chairRestored = restored->globalState.chairBuses.front();
      CHECK(chairRestored.chairId == "chair-1" && chairRestored.gainDb == -4.0f);
      CHECK(chairRestored.soloed && !chairRestored.muted);
      CHECK(chairRestored.directOutputBusId == "strings-bus");
      CHECK(chairRestored.sendsJson == chairBus.sendsJson);
      CHECK(chairRestored.audioInsertState == chairBus.audioInsertState);
      CHECK(restored->globalState.computeHash() == state.globalState.computeHash());
    }
    CHECK(restored && restored->routingState.schemaVersion == 1);
    CHECK(restored && restored->routingState.chairs.size() == 1);
    CHECK(restored && !restored->routingState.chairs.front().isSolo);
    CHECK(restored && restored->routingState.chairs.front().flatIndex == 17);
    CHECK(restored && restored->routingState.layers.size() == 1);
    CHECK(restored &&
          restored->routingState.layers.front().patchName ==
              "Elite Violins I");
    CHECK(restored &&
          restored->routingState.layers.front().stripHash == "strip-a");

    state.routingState.schemaVersion = 2;
    state.routingState.layers.front().sourcePatchRevision = 7;
    state.routingState.layers.front().pluginStateEdited = true;
    const auto versionTwoHash = state.computeHash();
    storage.putFiddleState(versionTwoHash, state);
    const auto restoredVersionTwo = storage.getFiddleState(versionTwoHash);
    CHECK(restoredVersionTwo.has_value());
    CHECK(restoredVersionTwo &&
          restoredVersionTwo->routingState.schemaVersion == 2);
    CHECK(restoredVersionTwo &&
          restoredVersionTwo->routingState.layers.front()
                  .sourcePatchRevision == 7);
    CHECK(restoredVersionTwo &&
          restoredVersionTwo->routingState.layers.front().pluginStateEdited);

    // Schema 3 carries percussion kits; a kit-free chair hashes as before.
    const auto chairHashWithoutKit = state.routingState.chairs.front().serializeForHash();
    state.routingState.schemaVersion = 3;
    state.routingState.chairs.front().kitId = "kit-1";
    state.routingState.chairs.front().kitName = "Wood Blocks";
    CHECK(state.routingState.chairs.front().serializeForHash() != chairHashWithoutKit);
    const auto versionThreeHash = state.computeHash();
    storage.putFiddleState(versionThreeHash, state);
    const auto restoredVersionThree = storage.getFiddleState(versionThreeHash);
    CHECK(restoredVersionThree &&
          restoredVersionThree->routingState.schemaVersion == 3);
    CHECK(restoredVersionThree &&
          restoredVersionThree->routingState.chairs.front().kitId == "kit-1");
    CHECK(restoredVersionThree &&
          restoredVersionThree->routingState.chairs.front().kitName == "Wood Blocks");
    CHECK(restoredVersionThree &&
          restoredVersionThree->routingState.layers.front().pluginStateEdited);
    fiddle::versioning::ChairSnapshot plain;
    plain.id = "plain";
    CHECK(plain.serializeForHash().find("kit") == std::string::npos);
  }

  CHECK(sqlite3_close(database) == SQLITE_OK);
}

void testGarbageCollectionRetainsEverythingReferencedByVersions() {
  sqlite3 *database = nullptr;
  CHECK(sqlite3_open(":memory:", &database) == SQLITE_OK);
  createSchema(database);

  std::mutex mutex;
  {
    fiddle::versioning::SqliteVersionStorage storage(database, mutex);

    fiddle::versioning::StripBlob retainedStrip;
    retainedStrip.libraryId = "retained-library";
    retainedStrip.library = "Retained";
    retainedStrip.inputPort = 0;
    retainedStrip.inputChannel = 1;
    retainedStrip.pluginState = {1, 2, 3};
    const auto retainedStripHash = retainedStrip.computeHash();
    storage.putStripBlob(retainedStripHash, retainedStrip);

    fiddle::versioning::StripBlob orphanStrip;
    orphanStrip.libraryId = "orphan-library";
    orphanStrip.library = "Orphan";
    orphanStrip.inputPort = 0;
    orphanStrip.inputChannel = 2;
    orphanStrip.pluginState = {4, 5, 6};
    const auto orphanStripHash = orphanStrip.computeHash();
    storage.putStripBlob(orphanStripHash, orphanStrip);

    fiddle::versioning::FiddleState retainedState;
    retainedState.stripHashes = {retainedStripHash};
    const auto retainedStateHash = retainedState.computeHash();
    storage.putFiddleState(retainedStateHash, retainedState);

    fiddle::versioning::FiddleState orphanState;
    orphanState.stripHashes = {orphanStripHash};
    const auto orphanStateHash = orphanState.computeHash();
    storage.putFiddleState(orphanStateHash, orphanState);

    fiddle::versioning::Version version;
    version.id = "version-1";
    version.stateHash = retainedStateHash;
    version.branchId = "branch-1";
    storage.putVersion(version.id, version);
    storage.putBranch(version.branchId, "Main", version.id);

    const auto result = storage.garbageCollectUnreferencedObjects(true);
    CHECK(result.succeeded());
    CHECK(result.fiddleStatesRemoved == 1);
    CHECK(result.stripBlobsRemoved == 1);
    CHECK(result.compacted);

    CHECK(storage.hasVersion(version.id));
    CHECK(storage.getBranch(version.branchId).has_value());
    CHECK(storage.hasFiddleState(retainedStateHash));
    CHECK(storage.hasStripBlob(retainedStripHash));
    CHECK(!storage.hasFiddleState(orphanStateHash));
    CHECK(!storage.hasStripBlob(orphanStripHash));

    // Verify multi-hash comma-separated strip_hashes and compact=false GC.
    fiddle::versioning::StripBlob secondRetained;
    secondRetained.libraryId = "retained-library-2";
    secondRetained.library = "Retained 2";
    secondRetained.inputPort = 0;
    secondRetained.inputChannel = 3;
    secondRetained.pluginState = {7, 8, 9};
    const auto secondRetainedHash = secondRetained.computeHash();
    storage.putStripBlob(secondRetainedHash, secondRetained);

    fiddle::versioning::StripBlob secondOrphan;
    secondOrphan.libraryId = "orphan-library-2";
    secondOrphan.library = "Orphan 2";
    secondOrphan.inputPort = 0;
    secondOrphan.inputChannel = 4;
    secondOrphan.pluginState = {10, 11, 12};
    const auto secondOrphanHash = secondOrphan.computeHash();
    storage.putStripBlob(secondOrphanHash, secondOrphan);

    fiddle::versioning::FiddleState multiState;
    multiState.stripHashes = {retainedStripHash, secondRetainedHash};
    const auto multiStateHash = multiState.computeHash();
    storage.putFiddleState(multiStateHash, multiState);

    fiddle::versioning::Version version2;
    version2.id = "version-2";
    version2.stateHash = multiStateHash;
    version2.branchId = "branch-1";
    version2.parentId = version.id;
    storage.putVersion(version2.id, version2);
    storage.updateBranchHead(version.branchId, version2.id);

    const auto noCompactResult = storage.garbageCollectUnreferencedObjects(false);
    CHECK(noCompactResult.succeeded());
    CHECK(noCompactResult.fiddleStatesRemoved == 0);
    CHECK(noCompactResult.stripBlobsRemoved == 1);
    CHECK(!noCompactResult.compacted);
    CHECK(storage.hasStripBlob(retainedStripHash));
    CHECK(storage.hasStripBlob(secondRetainedHash));
    CHECK(!storage.hasStripBlob(secondOrphanHash));
  }

  CHECK(sqlite3_close(database) == SQLITE_OK);
}

} // namespace

// Saved script copies keep any text, including colons, digits and newlines,
// and a damaged record reads as no copies rather than wrong ones.
void testLuaSourcesEncoding() {
  using fiddle::versioning::decodeLuaSources;
  using fiddle::versioning::encodeLuaSources;
  CHECK(encodeLuaSources({}).empty());
  CHECK(encodeLuaSources({"", ""}).empty());
  const std::vector<std::string> sources{"12:ab\n", "", "return {}\n-- é"};
  CHECK(decodeLuaSources(encodeLuaSources(sources)) == sources);
  CHECK(decodeLuaSources("").empty());
  CHECK(decodeLuaSources("5:abc").empty());   // too short
  CHECK(decodeLuaSources("x:abc").empty());   // not a length
  CHECK(decodeLuaSources(":abc").empty());
  CHECK(decodeLuaSources("3:abc4").empty());  // trailing length without a colon
}

void testStartupVersionIdentityResolution() {
  using BranchTuple = std::tuple<fiddle::versioning::BranchId, std::string,
                                 fiddle::versioning::VersionId>;
  const std::vector<BranchTuple> branches{
      {"b-main", "Main", "v-main-head"},
      {"b-work", "B1", "v-work-head"},
  };
  const auto hasVersion = [](const fiddle::versioning::VersionId &id) {
    return id == "v-main-head" || id == "v-work-head" || id == "v-work-old";
  };

  // Exact persisted branch + head version -> attached.
  {
    const auto r = fiddle::resolveStartupVersionIdentity(
        branches, "b-work", "v-work-head", hasVersion);
    CHECK(r.branchId == "b-work");
    CHECK(r.versionId == "v-work-head");
    CHECK(!r.detached);
  }
  // Exact persisted branch + historical version -> detached.
  {
    const auto r = fiddle::resolveStartupVersionIdentity(
        branches, "b-work", "v-work-old", hasVersion);
    CHECK(r.branchId == "b-work");
    CHECK(r.versionId == "v-work-old");
    CHECK(r.detached);
  }
  // Persisted branch exists, persisted version missing -> branch head.
  {
    const auto r = fiddle::resolveStartupVersionIdentity(
        branches, "b-work", "v-deleted", hasVersion);
    CHECK(r.branchId == "b-work");
    CHECK(r.versionId == "v-work-head");
    CHECK(!r.detached);
  }
  // Persisted branch deleted or empty -> first branch head.
  {
    const auto r = fiddle::resolveStartupVersionIdentity(
        branches, "b-deleted", "v-work-head", hasVersion);
    CHECK(r.branchId == "b-main");
    CHECK(r.versionId == "v-main-head");
    CHECK(!r.detached);
  }
  {
    const auto r = fiddle::resolveStartupVersionIdentity(branches, "", "",
                                                         hasVersion);
    CHECK(r.branchId == "b-main");
    CHECK(r.versionId == "v-main-head");
    CHECK(!r.detached);
  }
  // Empty branch list -> empty identity.
  {
    const auto r = fiddle::resolveStartupVersionIdentity({}, "b-work",
                                                         "v-work-head",
                                                         hasVersion);
    CHECK(r.branchId.empty());
    CHECK(r.versionId.empty());
    CHECK(!r.detached);
  }
}

int main() {
  std::cout << "===== SQLite Version Storage Tests =====\n";
  testStripStateRoundTripsThroughMigratedSqlite();
  testStartupVersionIdentityResolution();
  testMuteAndSoloParticipateInStripIdentity();
  testMasterAudioRoundTripsThroughSqlite();
  testGarbageCollectionRetainsEverythingReferencedByVersions();
  testLuaSourcesEncoding();
  std::cout << "Passed: " << passed << '\n';
  std::cout << "Failed: " << failed << '\n';
  return failed == 0 ? 0 : 1;
}
