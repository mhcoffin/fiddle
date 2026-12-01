#include "SqliteVersionStorage.h"
#include <cstring>
#include <iostream>
#include <string_view>
#include <unordered_set>

namespace fiddle::versioning {

namespace {

void appendU32(std::string &destination, uint32_t value) {
  destination.append(reinterpret_cast<const char *>(&value), sizeof(value));
}

void appendI32(std::string &destination, int value) {
  const int32_t stored = static_cast<int32_t>(value);
  destination.append(reinterpret_cast<const char *>(&stored), sizeof(stored));
}

void appendFloat(std::string &destination, float value) {
  destination.append(reinterpret_cast<const char *>(&value), sizeof(value));
}

void appendString(std::string &destination, const std::string &value) {
  appendU32(destination, static_cast<uint32_t>(value.size()));
  destination.append(value);
}

std::string serializeMasterInserts(const std::vector<PluginSlotBlob> &inserts) {
  std::string result;
  appendU32(result, static_cast<uint32_t>(inserts.size()));
  for (const auto &insert : inserts) {
    appendString(result, insert.slotId);
    appendString(result, insert.formatName);
    appendI32(result, insert.uniqueId);
    appendString(result, insert.fileOrIdentifier);
    appendString(result, insert.manufacturer);
    appendString(result, insert.name);
    appendString(result, insert.category);
    appendString(result, insert.pluginVersion);
    appendI32(result, insert.numInputChannels);
    appendI32(result, insert.numOutputChannels);
    result.push_back(insert.bypassed ? '\1' : '\0');
    appendU32(result, static_cast<uint32_t>(insert.pluginState.size()));
    if (!insert.pluginState.empty())
      result.append(reinterpret_cast<const char *>(insert.pluginState.data()),
                    insert.pluginState.size());
  }
  return result;
}

std::string serializeRoutingState(const RoutingState &routing) {
  std::string result;
  appendI32(result, routing.schemaVersion);
  appendU32(result, static_cast<uint32_t>(routing.chairs.size()));
  for (const auto &chair : routing.chairs) {
    appendString(result, chair.id);
    appendString(result, chair.instrumentEntityId);
    appendString(result, chair.name);
    appendString(result, chair.family);
    result.push_back(chair.isSolo ? '\1' : '\0');
    appendI32(result, chair.ordinal);
    appendI32(result, chair.displayOrder);
    appendI32(result, chair.flatIndex);
    if (routing.schemaVersion >= 3) {
      appendString(result, chair.kitId);
      appendString(result, chair.kitName);
    }
  }
  appendU32(result, static_cast<uint32_t>(routing.layers.size()));
  for (const auto &layer : routing.layers) {
    appendString(result, layer.id);
    appendString(result, layer.chairId);
    appendString(result, layer.patchId);
    appendString(result, layer.patchName);
    appendString(result, layer.libraryId);
    appendString(result, layer.libraryName);
    appendI32(result, layer.position);
    if (routing.schemaVersion >= 2) {
      appendI32(result, layer.sourcePatchRevision);
      result.push_back(layer.pluginStateEdited ? '\1' : '\0');
    }
    appendString(result, layer.stripHash);
  }
  return result;
}

std::string serializeGroupBuses(const std::vector<GroupBusBlob> &buses) {
  std::string result;
  appendU32(result, static_cast<uint32_t>(buses.size()));
  for (const auto &bus : buses) {
    appendString(result, bus.id);
    appendString(result, bus.name);
    appendFloat(result, bus.gainDb);
    result.push_back(bus.muted ? '\1' : '\0');
    result.push_back(bus.soloed ? '\1' : '\0');
    appendU32(result, static_cast<uint32_t>(bus.audioInsertState.size()));
    if (!bus.audioInsertState.empty())
      result.append(reinterpret_cast<const char *>(bus.audioInsertState.data()),
                    bus.audioInsertState.size());
  }
  return result;
}

std::string serializeChairBuses(const std::vector<ChairBusBlob> &buses) {
  std::string result;
  appendU32(result, static_cast<uint32_t>(buses.size()));
  for (const auto &bus : buses) {
    appendString(result, bus.chairId);
    appendFloat(result, bus.gainDb);
    result.push_back(bus.muted ? '\1' : '\0');
    result.push_back(bus.soloed ? '\1' : '\0');
    appendString(result, bus.directOutputBusId);
    appendString(result, bus.sendsJson);
    appendU32(result, static_cast<uint32_t>(bus.audioInsertState.size()));
    if (!bus.audioInsertState.empty())
      result.append(reinterpret_cast<const char *>(bus.audioInsertState.data()),
                    bus.audioInsertState.size());
  }
  return result;
}

bool readBytes(const uint8_t *&cursor, const uint8_t *end, void *destination,
               std::size_t size) {
  if (cursor > end || static_cast<std::size_t>(end - cursor) < size)
    return false;
  std::memcpy(destination, cursor, size);
  cursor += size;
  return true;
}

bool readU32(const uint8_t *&cursor, const uint8_t *end, uint32_t &value) {
  return readBytes(cursor, end, &value, sizeof(value));
}

bool readI32(const uint8_t *&cursor, const uint8_t *end, int &value) {
  int32_t stored = 0;
  if (!readBytes(cursor, end, &stored, sizeof(stored)))
    return false;
  value = static_cast<int>(stored);
  return true;
}

bool readFloat(const uint8_t *&cursor, const uint8_t *end, float &value) {
  return readBytes(cursor, end, &value, sizeof(value));
}

bool readString(const uint8_t *&cursor, const uint8_t *end,
                std::string &value) {
  uint32_t size = 0;
  if (!readU32(cursor, end, size) ||
      static_cast<std::size_t>(end - cursor) < size)
    return false;
  value.assign(reinterpret_cast<const char *>(cursor), size);
  cursor += size;
  return true;
}

std::vector<PluginSlotBlob> deserializeMasterInserts(const void *data,
                                                     int size) {
  std::vector<PluginSlotBlob> result;
  if (!data || size <= 0)
    return result;
  const auto *cursor = static_cast<const uint8_t *>(data);
  const auto *end = cursor + size;
  uint32_t count = 0;
  if (!readU32(cursor, end, count) || count > 1024)
    return {};
  result.reserve(count);
  for (uint32_t index = 0; index < count; ++index) {
    PluginSlotBlob insert;
    if (!readString(cursor, end, insert.slotId) ||
        !readString(cursor, end, insert.formatName) ||
        !readI32(cursor, end, insert.uniqueId) ||
        !readString(cursor, end, insert.fileOrIdentifier) ||
        !readString(cursor, end, insert.manufacturer) ||
        !readString(cursor, end, insert.name) ||
        !readString(cursor, end, insert.category) ||
        !readString(cursor, end, insert.pluginVersion) ||
        !readI32(cursor, end, insert.numInputChannels) ||
        !readI32(cursor, end, insert.numOutputChannels) || cursor >= end)
      return {};
    insert.bypassed = *cursor++ != 0;
    uint32_t stateSize = 0;
    if (!readU32(cursor, end, stateSize) ||
        static_cast<std::size_t>(end - cursor) < stateSize)
      return {};
    insert.pluginState.assign(cursor, cursor + stateSize);
    cursor += stateSize;
    result.push_back(std::move(insert));
  }
  return result;
}

RoutingState deserializeRoutingState(const void *data, int size) {
  RoutingState result;
  if (!data || size <= 0)
    return result;
  const auto *cursor = static_cast<const uint8_t *>(data);
  const auto *end = cursor + size;
  if (!readI32(cursor, end, result.schemaVersion) ||
      result.schemaVersion < 1)
    return {};

  uint32_t chairCount = 0;
  if (!readU32(cursor, end, chairCount) || chairCount > 4096)
    return {};
  result.chairs.reserve(chairCount);
  for (uint32_t index = 0; index < chairCount; ++index) {
    ChairSnapshot chair;
    if (!readString(cursor, end, chair.id) ||
        !readString(cursor, end, chair.instrumentEntityId) ||
        !readString(cursor, end, chair.name) ||
        !readString(cursor, end, chair.family) || cursor >= end)
      return {};
    chair.isSolo = *cursor++ != 0;
    if (!readI32(cursor, end, chair.ordinal) ||
        !readI32(cursor, end, chair.displayOrder) ||
        !readI32(cursor, end, chair.flatIndex))
      return {};
    if (result.schemaVersion >= 3 &&
        (!readString(cursor, end, chair.kitId) ||
         !readString(cursor, end, chair.kitName)))
      return {};
    result.chairs.push_back(std::move(chair));
  }

  uint32_t layerCount = 0;
  if (!readU32(cursor, end, layerCount) || layerCount > 16384)
    return {};
  result.layers.reserve(layerCount);
  for (uint32_t index = 0; index < layerCount; ++index) {
    LayerSnapshot layer;
    if (!readString(cursor, end, layer.id) ||
        !readString(cursor, end, layer.chairId) ||
        !readString(cursor, end, layer.patchId) ||
        !readString(cursor, end, layer.patchName) ||
        !readString(cursor, end, layer.libraryId) ||
        !readString(cursor, end, layer.libraryName) ||
        !readI32(cursor, end, layer.position))
      return {};
    if (result.schemaVersion >= 2) {
      if (!readI32(cursor, end, layer.sourcePatchRevision) || cursor >= end)
        return {};
      layer.pluginStateEdited = *cursor++ != 0;
    }
    if (!readString(cursor, end, layer.stripHash))
      return {};
    result.layers.push_back(std::move(layer));
  }
  return cursor == end ? result : RoutingState{};
}

std::vector<GroupBusBlob> deserializeGroupBuses(const void *data, int size) {
  std::vector<GroupBusBlob> result;
  if (!data || size <= 0)
    return result;
  const auto *cursor = static_cast<const uint8_t *>(data);
  const auto *end = cursor + size;
  uint32_t count = 0;
  if (!readU32(cursor, end, count) || count > 1024)
    return {};
  result.reserve(count);
  for (uint32_t index = 0; index < count; ++index) {
    GroupBusBlob bus;
    if (!readString(cursor, end, bus.id) ||
        !readString(cursor, end, bus.name) ||
        !readFloat(cursor, end, bus.gainDb) || end - cursor < 2)
      return {};
    bus.muted = *cursor++ != 0;
    bus.soloed = *cursor++ != 0;
    uint32_t stateSize = 0;
    if (!readU32(cursor, end, stateSize) ||
        static_cast<std::size_t>(end - cursor) < stateSize)
      return {};
    bus.audioInsertState.assign(cursor, cursor + stateSize);
    cursor += stateSize;
    result.push_back(std::move(bus));
  }
  return cursor == end ? result : std::vector<GroupBusBlob>{};
}

std::vector<ChairBusBlob> deserializeChairBuses(const void *data, int size) {
  std::vector<ChairBusBlob> result;
  if (!data || size <= 0)
    return result;
  const auto *cursor = static_cast<const uint8_t *>(data);
  const auto *end = cursor + size;
  uint32_t count = 0;
  if (!readU32(cursor, end, count) || count > 65536)
    return {};
  result.reserve(count);
  for (uint32_t index = 0; index < count; ++index) {
    ChairBusBlob bus;
    if (!readString(cursor, end, bus.chairId) ||
        !readFloat(cursor, end, bus.gainDb) || end - cursor < 2)
      return {};
    bus.muted = *cursor++ != 0;
    bus.soloed = *cursor++ != 0;
    uint32_t stateSize = 0;
    if (!readString(cursor, end, bus.directOutputBusId) ||
        !readString(cursor, end, bus.sendsJson) ||
        !readU32(cursor, end, stateSize) ||
        static_cast<std::size_t>(end - cursor) < stateSize)
      return {};
    bus.audioInsertState.assign(cursor, cursor + stateSize);
    cursor += stateSize;
    result.push_back(std::move(bus));
  }
  return cursor == end ? result : std::vector<ChairBusBlob>{};
}

} // namespace

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static std::string joinStrings(const std::vector<std::string> &v) {
  std::string result;
  for (size_t i = 0; i < v.size(); ++i) {
    result += v[i];
    if (i + 1 < v.size())
      result += ",";
  }
  return result;
}

static std::vector<std::string> splitStrings(const std::string &str) {
  std::vector<std::string> result;
  if (str.empty())
    return result;
  size_t start = 0;
  while (start < str.length()) {
    size_t end = str.find(',', start);
    if (end == std::string::npos) {
      result.push_back(str.substr(start));
      break;
    }
    result.push_back(str.substr(start, end - start));
    start = end + 1;
  }
  return result;
}

// ---------------------------------------------------------------------------
// Constructor / Destructor
// ---------------------------------------------------------------------------

SqliteVersionStorage::SqliteVersionStorage(sqlite3 *db, std::mutex &dbMutex)
    : db_(db), dbMutex_(dbMutex) {
  prepareStatements();
}

SqliteVersionStorage::~SqliteVersionStorage() { finalizeStatements(); }

// ---------------------------------------------------------------------------
// Statements Initialization
// ---------------------------------------------------------------------------

void SqliteVersionStorage::prepareStatements() {
  // Lock is already held by FiddleDatabase during construction

  // Keep the storage adapter usable with databases created before versioned
  // strip activation, mute/solo state, and Lua chains were persisted.
  // FiddleDatabase defines these columns for new databases; these calls
  // upgrade existing databases and are harmless when the columns already
  // exist.
  sqlite3_exec(db_,
               "ALTER TABLE strip_blobs ADD COLUMN active INTEGER NOT NULL "
               "DEFAULT 1",
               nullptr, nullptr, nullptr);
  sqlite3_exec(db_,
               "ALTER TABLE strip_blobs ADD COLUMN lua_plugins TEXT NOT NULL "
               "DEFAULT ''",
               nullptr, nullptr, nullptr);
  sqlite3_exec(db_,
               "ALTER TABLE strip_blobs ADD COLUMN muted INTEGER NOT NULL "
               "DEFAULT 0",
               nullptr, nullptr, nullptr);
  sqlite3_exec(db_,
               "ALTER TABLE strip_blobs ADD COLUMN soloed INTEGER NOT NULL "
               "DEFAULT 0",
               nullptr, nullptr, nullptr);
  sqlite3_exec(db_,
               "ALTER TABLE strip_blobs ADD COLUMN audio_insert_state BLOB",
               nullptr, nullptr, nullptr);
  sqlite3_exec(db_,
               "ALTER TABLE strip_blobs ADD COLUMN direct_output_bus TEXT "
               "NOT NULL DEFAULT ''",
               nullptr, nullptr, nullptr);
  sqlite3_exec(db_,
               "ALTER TABLE strip_blobs ADD COLUMN expression_map_path TEXT "
               "NOT NULL DEFAULT ''",
               nullptr, nullptr, nullptr);
  sqlite3_exec(db_,
               "ALTER TABLE strip_blobs ADD COLUMN expression_map_source TEXT "
               "NOT NULL DEFAULT ''",
               nullptr, nullptr, nullptr);
  sqlite3_exec(db_, "ALTER TABLE fiddle_states ADD COLUMN routing_state BLOB",
               nullptr, nullptr, nullptr);
  sqlite3_exec(db_, "ALTER TABLE fiddle_states ADD COLUMN group_bus_state BLOB",
               nullptr, nullptr, nullptr);
  sqlite3_exec(db_, "ALTER TABLE fiddle_states ADD COLUMN project_settings TEXT",
               nullptr, nullptr, nullptr);
  sqlite3_exec(db_, "ALTER TABLE fiddle_states ADD COLUMN chair_bus_state BLOB",
               nullptr, nullptr, nullptr);
  sqlite3_exec(db_, "ALTER TABLE strip_blobs ADD COLUMN sends_json TEXT NOT NULL DEFAULT ''",
               nullptr, nullptr, nullptr);
  sqlite3_exec(db_, "ALTER TABLE strip_blobs ADD COLUMN percussion_map_source TEXT NOT NULL DEFAULT ''",
               nullptr, nullptr, nullptr);
  sqlite3_exec(db_, "ALTER TABLE strip_blobs ADD COLUMN percussion_play_as TEXT NOT NULL DEFAULT ''",
               nullptr, nullptr, nullptr);
  sqlite3_exec(db_, "ALTER TABLE strip_blobs ADD COLUMN plugin_midi_channel INTEGER NOT NULL DEFAULT 0",
               nullptr, nullptr, nullptr);
  sqlite3_exec(db_, "ALTER TABLE strip_blobs ADD COLUMN lua_sources TEXT NOT NULL DEFAULT ''",
               nullptr, nullptr, nullptr);
  sqlite3_exec(db_, "ALTER TABLE strip_blobs ADD COLUMN lua_states TEXT NOT NULL DEFAULT ''",
               nullptr, nullptr, nullptr);

  auto prep = [&](const char *sql, sqlite3_stmt **stmt) {
    if (sqlite3_prepare_v2(db_, sql, -1, stmt, nullptr) != SQLITE_OK) {
      std::cerr << "[SqliteVersionStorage] Failed to prepare: " << sql
                << "\n  Error: " << sqlite3_errmsg(db_) << std::endl;
    }
  };

  // StripBlobs — library_id replaces uuid
  prep("INSERT OR REPLACE INTO strip_blobs (hash, library_id, library, family, "
       "is_solo, input_port, input_channel, plugin_uid, gain_db, "
       "expression_map, plugin_state, active, lua_plugins, muted, soloed, "
       "audio_insert_state, direct_output_bus, expression_map_path, "
       "expression_map_source, sends_json, percussion_map_source, percussion_play_as, "
       "plugin_midi_channel, lua_sources, lua_states) "
       "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
       &stmtPutStripBlob_);
  prep("SELECT library_id, library, family, is_solo, input_port, "
       "input_channel, plugin_uid, gain_db, expression_map, plugin_state, "
       "active, lua_plugins, muted, soloed, audio_insert_state, "
       "direct_output_bus, expression_map_path, expression_map_source, sends_json, "
       "percussion_map_source, percussion_play_as, plugin_midi_channel, lua_sources, "
       "lua_states FROM strip_blobs WHERE hash = ?",
       &stmtGetStripBlob_);
  prep("SELECT 1 FROM strip_blobs WHERE hash = ?", &stmtHasStripBlob_);

  // FiddleState
  prep("INSERT OR REPLACE INTO fiddle_states "
       "(hash, master_gain, strip_hashes, audio_schema, master_state, "
       "routing_state, group_bus_state, project_settings, chair_bus_state) "
       "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)",
       &stmtPutFiddleState_);
  prep("SELECT master_gain, strip_hashes, audio_schema, master_state, "
       "routing_state, group_bus_state, project_settings, chair_bus_state "
       "FROM fiddle_states WHERE hash = ?",
       &stmtGetFiddleState_);
  prep("SELECT 1 FROM fiddle_states WHERE hash = ?", &stmtHasFiddleState_);

  // Versions — id UUID PK, parent_id / merge_parent_id
  prep("INSERT OR REPLACE INTO versions (id, state_hash, branch_id, "
       "parent_id, merge_parent_id) VALUES (?, ?, ?, ?, ?)",
       &stmtPutVersion_);
  prep("SELECT state_hash, branch_id, parent_id, merge_parent_id, created_at "
       "FROM versions WHERE id = ?",
       &stmtGetVersion_);
  prep("SELECT 1 FROM versions WHERE id = ?", &stmtHasVersion_);
  prep("DELETE FROM versions WHERE id = ?", &stmtRemoveVersion_);
  prep("UPDATE versions SET parent_id = ? WHERE id = ?",
       &stmtUpdateVersionParent_);
  prep("SELECT id FROM versions WHERE parent_id = ? OR merge_parent_id = ?",
       &stmtGetChildVersions_);
  prep("SELECT id, state_hash, branch_id, parent_id, merge_parent_id, "
       "created_at FROM versions ORDER BY created_at DESC",
       &stmtListVersions_);

  // Branches — head_id instead of head_hash
  prep("INSERT OR REPLACE INTO branches (id, name, head_id) VALUES (?, ?, ?)",
       &stmtPutBranch_);
  prep("SELECT name, head_id FROM branches WHERE id = ?", &stmtGetBranch_);
  prep("SELECT id FROM branches WHERE name = ?", &stmtFindBranchByName_);
  prep("SELECT id, name, head_id FROM branches ORDER BY name ASC",
       &stmtListBranches_);
  prep("UPDATE branches SET head_id = ? WHERE id = ?", &stmtUpdateBranchHead_);
  prep("DELETE FROM branches WHERE id = ?", &stmtDeleteBranch_);
  prep("SELECT 1 FROM branches WHERE name = ?", &stmtBranchNameExists_);

  // Libraries
  prep("INSERT OR REPLACE INTO libraries (id, name) VALUES (?, ?)",
       &stmtPutLibrary_);
  prep("SELECT name FROM libraries WHERE id = ?", &stmtGetLibraryName_);
  prep("SELECT id, name FROM libraries ORDER BY name ASC", &stmtListLibraries_);
  prep("SELECT 1 FROM libraries WHERE name = ?", &stmtLibraryNameExists_);
  prep("UPDATE libraries SET name = ? WHERE id = ?", &stmtRenameLibrary_);
}

void SqliteVersionStorage::finalizeStatements() {
  sqlite3_finalize(stmtPutStripBlob_);
  sqlite3_finalize(stmtGetStripBlob_);
  sqlite3_finalize(stmtHasStripBlob_);

  sqlite3_finalize(stmtPutFiddleState_);
  sqlite3_finalize(stmtGetFiddleState_);
  sqlite3_finalize(stmtHasFiddleState_);

  sqlite3_finalize(stmtPutVersion_);
  sqlite3_finalize(stmtGetVersion_);
  sqlite3_finalize(stmtHasVersion_);
  sqlite3_finalize(stmtRemoveVersion_);
  sqlite3_finalize(stmtUpdateVersionParent_);
  sqlite3_finalize(stmtGetChildVersions_);
  sqlite3_finalize(stmtListVersions_);

  sqlite3_finalize(stmtPutBranch_);
  sqlite3_finalize(stmtGetBranch_);
  sqlite3_finalize(stmtFindBranchByName_);
  sqlite3_finalize(stmtListBranches_);
  sqlite3_finalize(stmtUpdateBranchHead_);
  sqlite3_finalize(stmtDeleteBranch_);
  sqlite3_finalize(stmtBranchNameExists_);

  sqlite3_finalize(stmtPutLibrary_);
  sqlite3_finalize(stmtGetLibraryName_);
  sqlite3_finalize(stmtListLibraries_);
  sqlite3_finalize(stmtLibraryNameExists_);
  sqlite3_finalize(stmtRenameLibrary_);
}

// ---------------------------------------------------------------------------
// Strip Blobs
// ---------------------------------------------------------------------------

void SqliteVersionStorage::putStripBlob(const Hash &hash,
                                        const StripBlob &blob) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  sqlite3_reset(stmtPutStripBlob_);
  sqlite3_clear_bindings(stmtPutStripBlob_);

  sqlite3_bind_text(stmtPutStripBlob_, 1, hash.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmtPutStripBlob_, 2, blob.libraryId.c_str(), -1,
                    SQLITE_TRANSIENT);
  sqlite3_bind_text(stmtPutStripBlob_, 3, blob.library.c_str(), -1,
                    SQLITE_TRANSIENT);
  sqlite3_bind_text(stmtPutStripBlob_, 4, blob.family.c_str(), -1,
                    SQLITE_TRANSIENT);
  sqlite3_bind_int(stmtPutStripBlob_, 5, blob.isSolo ? 1 : 0);
  sqlite3_bind_int(stmtPutStripBlob_, 6, blob.inputPort);
  sqlite3_bind_int(stmtPutStripBlob_, 7, blob.inputChannel);
  sqlite3_bind_int(stmtPutStripBlob_, 8, blob.pluginUid);
  sqlite3_bind_double(stmtPutStripBlob_, 9, blob.gainDb);
  sqlite3_bind_text(stmtPutStripBlob_, 10, blob.expressionMapEntityId.c_str(),
                    -1, SQLITE_TRANSIENT);

  if (blob.pluginState.empty()) {
    sqlite3_bind_null(stmtPutStripBlob_, 11);
  } else {
    sqlite3_bind_blob(stmtPutStripBlob_, 11, blob.pluginState.data(),
                      (int)blob.pluginState.size(), SQLITE_TRANSIENT);
  }
  sqlite3_bind_int(stmtPutStripBlob_, 12, blob.active ? 1 : 0);
  const auto luaPlugins = joinStrings(blob.luaPluginFileNames);
  sqlite3_bind_text(stmtPutStripBlob_, 13, luaPlugins.c_str(), -1,
                    SQLITE_TRANSIENT);
  sqlite3_bind_int(stmtPutStripBlob_, 14, blob.muted ? 1 : 0);
  sqlite3_bind_int(stmtPutStripBlob_, 15, blob.soloed ? 1 : 0);
  if (blob.audioInsertState.empty()) {
    sqlite3_bind_null(stmtPutStripBlob_, 16);
  } else {
    sqlite3_bind_blob(stmtPutStripBlob_, 16, blob.audioInsertState.data(),
                      static_cast<int>(blob.audioInsertState.size()),
                      SQLITE_TRANSIENT);
  }
  sqlite3_bind_text(stmtPutStripBlob_, 17, blob.directOutputBusId.c_str(), -1,
                    SQLITE_TRANSIENT);
  sqlite3_bind_text(stmtPutStripBlob_, 18, blob.expressionMapPath.c_str(), -1,
                    SQLITE_TRANSIENT);
  sqlite3_bind_text(stmtPutStripBlob_, 19,
                    blob.expressionMapSourceXml.c_str(), -1,
                    SQLITE_TRANSIENT);
  sqlite3_bind_text(stmtPutStripBlob_, 20, blob.sendsJson.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmtPutStripBlob_, 21, blob.percussionMapSourceXml.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmtPutStripBlob_, 22, blob.percussionPlayAs.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(stmtPutStripBlob_, 23, blob.pluginMidiChannel);
  const auto luaSources = encodeLuaSources(blob.luaPluginSources);
  sqlite3_bind_text(stmtPutStripBlob_, 24, luaSources.data(), static_cast<int>(luaSources.size()),
                    SQLITE_TRANSIENT);
  const auto luaStates = encodeLuaSources(blob.luaPluginStates);
  sqlite3_bind_text(stmtPutStripBlob_, 25, luaStates.data(), static_cast<int>(luaStates.size()),
                    SQLITE_TRANSIENT);

  sqlite3_step(stmtPutStripBlob_);
}

std::optional<StripBlob>
SqliteVersionStorage::getStripBlob(const Hash &hash) const {
  std::lock_guard<std::mutex> lock(dbMutex_);
  sqlite3_reset(stmtGetStripBlob_);
  sqlite3_clear_bindings(stmtGetStripBlob_);

  sqlite3_bind_text(stmtGetStripBlob_, 1, hash.c_str(), -1, SQLITE_TRANSIENT);

  if (sqlite3_step(stmtGetStripBlob_) == SQLITE_ROW) {
    StripBlob blob;
    blob.libraryId = (const char *)sqlite3_column_text(stmtGetStripBlob_, 0);
    blob.library = (const char *)sqlite3_column_text(stmtGetStripBlob_, 1);
    blob.family = (const char *)sqlite3_column_text(stmtGetStripBlob_, 2);
    blob.isSolo = sqlite3_column_int(stmtGetStripBlob_, 3) != 0;
    blob.inputPort = sqlite3_column_int(stmtGetStripBlob_, 4);
    blob.inputChannel = sqlite3_column_int(stmtGetStripBlob_, 5);
    blob.pluginUid = sqlite3_column_int(stmtGetStripBlob_, 6);
    blob.gainDb = (float)sqlite3_column_double(stmtGetStripBlob_, 7);
    blob.expressionMapEntityId =
        (const char *)sqlite3_column_text(stmtGetStripBlob_, 8);

    if (sqlite3_column_type(stmtGetStripBlob_, 9) != SQLITE_NULL) {
      int size = sqlite3_column_bytes(stmtGetStripBlob_, 9);
      const uint8_t *data =
          (const uint8_t *)sqlite3_column_blob(stmtGetStripBlob_, 9);
      if (size > 0 && data) {
        blob.pluginState.assign(data, data + size);
      }
    }
    blob.active = sqlite3_column_int(stmtGetStripBlob_, 10) != 0;
    if (const auto *luaPlugins =
            reinterpret_cast<const char *>(
                sqlite3_column_text(stmtGetStripBlob_, 11)))
      blob.luaPluginFileNames = splitStrings(luaPlugins);
    blob.muted = sqlite3_column_int(stmtGetStripBlob_, 12) != 0;
    blob.soloed = sqlite3_column_int(stmtGetStripBlob_, 13) != 0;
    if (sqlite3_column_type(stmtGetStripBlob_, 14) != SQLITE_NULL) {
      const int size = sqlite3_column_bytes(stmtGetStripBlob_, 14);
      const auto *data = static_cast<const uint8_t *>(
          sqlite3_column_blob(stmtGetStripBlob_, 14));
      if (size > 0 && data)
        blob.audioInsertState.assign(data, data + size);
    }
    if (const auto *output = reinterpret_cast<const char *>(
            sqlite3_column_text(stmtGetStripBlob_, 15)))
      blob.directOutputBusId = output;
    if (const auto *path = reinterpret_cast<const char *>(
            sqlite3_column_text(stmtGetStripBlob_, 16)))
      blob.expressionMapPath = path;
    if (const auto *source = reinterpret_cast<const char *>(
            sqlite3_column_text(stmtGetStripBlob_, 17)))
      blob.expressionMapSourceXml = source;
    if (const auto *sends = reinterpret_cast<const char *>(sqlite3_column_text(stmtGetStripBlob_, 18)))
      blob.sendsJson = sends;
    if (const auto *percussion = reinterpret_cast<const char *>(sqlite3_column_text(stmtGetStripBlob_, 19)))
      blob.percussionMapSourceXml = percussion;
    if (const auto *playAs = reinterpret_cast<const char *>(sqlite3_column_text(stmtGetStripBlob_, 20)))
      blob.percussionPlayAs = playAs;
    blob.pluginMidiChannel = sqlite3_column_int(stmtGetStripBlob_, 21);
    if (const auto *sources = reinterpret_cast<const char *>(sqlite3_column_text(stmtGetStripBlob_, 22)))
      blob.luaPluginSources = decodeLuaSources(
          std::string(sources, static_cast<std::size_t>(sqlite3_column_bytes(stmtGetStripBlob_, 22))));
    if (const auto *states = reinterpret_cast<const char *>(sqlite3_column_text(stmtGetStripBlob_, 23)))
      blob.luaPluginStates = decodeLuaSources(
          std::string(states, static_cast<std::size_t>(sqlite3_column_bytes(stmtGetStripBlob_, 23))));
    return blob;
  }
  return std::nullopt;
}

bool SqliteVersionStorage::hasStripBlob(const Hash &hash) const {
  std::lock_guard<std::mutex> lock(dbMutex_);
  sqlite3_reset(stmtHasStripBlob_);
  sqlite3_clear_bindings(stmtHasStripBlob_);
  sqlite3_bind_text(stmtHasStripBlob_, 1, hash.c_str(), -1, SQLITE_TRANSIENT);
  return sqlite3_step(stmtHasStripBlob_) == SQLITE_ROW;
}

// ---------------------------------------------------------------------------
// Fiddle States
// ---------------------------------------------------------------------------

void SqliteVersionStorage::putFiddleState(const Hash &hash,
                                          const FiddleState &state) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  sqlite3_reset(stmtPutFiddleState_);
  sqlite3_clear_bindings(stmtPutFiddleState_);

  std::string hashesStr = joinStrings(state.stripHashes);
  const auto masterState =
      serializeMasterInserts(state.globalState.masterInserts);
  const auto routingState = serializeRoutingState(state.routingState);
  const auto groupBusState = serializeGroupBuses(state.globalState.groupBuses);

  sqlite3_bind_text(stmtPutFiddleState_, 1, hash.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_double(stmtPutFiddleState_, 2, state.globalState.masterGainDb);
  sqlite3_bind_text(stmtPutFiddleState_, 3, hashesStr.c_str(), -1,
                    SQLITE_TRANSIENT);
  sqlite3_bind_int(stmtPutFiddleState_, 4,
                   state.globalState.audioSchemaVersion);
  sqlite3_bind_blob(stmtPutFiddleState_, 5, masterState.data(),
                    static_cast<int>(masterState.size()), SQLITE_TRANSIENT);
  sqlite3_bind_blob(stmtPutFiddleState_, 6, routingState.data(),
                    static_cast<int>(routingState.size()), SQLITE_TRANSIENT);
  sqlite3_bind_blob(stmtPutFiddleState_, 7, groupBusState.data(),
                    static_cast<int>(groupBusState.size()), SQLITE_TRANSIENT);
  const auto settings = state.globalState.projectSettings.serialize();
  sqlite3_bind_text(stmtPutFiddleState_, 8, settings.c_str(), -1, SQLITE_TRANSIENT);
  const auto chairBusState = serializeChairBuses(state.globalState.chairBuses);
  sqlite3_bind_blob(stmtPutFiddleState_, 9, chairBusState.data(),
                    static_cast<int>(chairBusState.size()), SQLITE_TRANSIENT);

  sqlite3_step(stmtPutFiddleState_);
}

std::optional<FiddleState>
SqliteVersionStorage::getFiddleState(const Hash &hash) const {
  std::lock_guard<std::mutex> lock(dbMutex_);
  sqlite3_reset(stmtGetFiddleState_);
  sqlite3_clear_bindings(stmtGetFiddleState_);

  sqlite3_bind_text(stmtGetFiddleState_, 1, hash.c_str(), -1, SQLITE_TRANSIENT);

  if (sqlite3_step(stmtGetFiddleState_) == SQLITE_ROW) {
    FiddleState state;
    state.globalState.masterGainDb =
        (float)sqlite3_column_double(stmtGetFiddleState_, 0);

    const char *hashesStr =
        (const char *)sqlite3_column_text(stmtGetFiddleState_, 1);
    if (hashesStr) {
      state.stripHashes = splitStrings(std::string(hashesStr));
    }
    state.globalState.audioSchemaVersion =
        sqlite3_column_int(stmtGetFiddleState_, 2);
    state.globalState.masterInserts = deserializeMasterInserts(
        sqlite3_column_blob(stmtGetFiddleState_, 3),
        sqlite3_column_bytes(stmtGetFiddleState_, 3));
    state.routingState = deserializeRoutingState(
        sqlite3_column_blob(stmtGetFiddleState_, 4),
        sqlite3_column_bytes(stmtGetFiddleState_, 4));
    state.globalState.groupBuses = deserializeGroupBuses(
        sqlite3_column_blob(stmtGetFiddleState_, 5),
        sqlite3_column_bytes(stmtGetFiddleState_, 5));
    if (const auto *settings = sqlite3_column_text(stmtGetFiddleState_, 6))
      state.globalState.projectSettings = ProjectSettings::deserialize(
          reinterpret_cast<const char *>(settings));
    state.globalState.chairBuses = deserializeChairBuses(
        sqlite3_column_blob(stmtGetFiddleState_, 7),
        sqlite3_column_bytes(stmtGetFiddleState_, 7));
    return state;
  }
  return std::nullopt;
}

bool SqliteVersionStorage::hasFiddleState(const Hash &hash) const {
  std::lock_guard<std::mutex> lock(dbMutex_);
  sqlite3_reset(stmtHasFiddleState_);
  sqlite3_clear_bindings(stmtHasFiddleState_);
  sqlite3_bind_text(stmtHasFiddleState_, 1, hash.c_str(), -1, SQLITE_TRANSIENT);
  return sqlite3_step(stmtHasFiddleState_) == SQLITE_ROW;
}

GarbageCollectionResult
SqliteVersionStorage::garbageCollectUnreferencedObjects(bool compact) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  GarbageCollectionResult result;

  auto execute = [this, &result](const char *sql) {
    char *message = nullptr;
    const int status = sqlite3_exec(db_, sql, nullptr, nullptr, &message);
    if (status == SQLITE_OK)
      return true;
    result.error = message ? message : sqlite3_errmsg(db_);
    sqlite3_free(message);
    return false;
  };

  if (!execute("BEGIN IMMEDIATE"))
    return result;

  if (!execute("DELETE FROM fiddle_states WHERE hash NOT IN "
               "(SELECT DISTINCT state_hash FROM versions)")) {
    sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
    return result;
  }
  result.fiddleStatesRemoved = sqlite3_changes(db_);

  // strip_hashes is a comma-separated list of fixed-width hexadecimal hashes.
  // Collect referenced hashes in memory rather than scanning every state row
  // per strip blob via SQLite instr().
  std::unordered_set<std::string> referencedStripHashes;
  {
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db_, "SELECT strip_hashes FROM fiddle_states", -1,
                           &stmt, nullptr) != SQLITE_OK) {
      result.error = sqlite3_errmsg(db_);
      sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
      return result;
    }
    int stepStatus = SQLITE_OK;
    while ((stepStatus = sqlite3_step(stmt)) == SQLITE_ROW) {
      const char *raw = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0));
      const int len = sqlite3_column_bytes(stmt, 0);
      if (!raw || len <= 0)
        continue;
      std::string_view view(raw, static_cast<size_t>(len));
      size_t start = 0;
      while (start < view.size()) {
        const size_t comma = view.find(',', start);
        const size_t end = (comma == std::string_view::npos) ? view.size() : comma;
        if (end > start)
          referencedStripHashes.emplace(view.substr(start, end - start));
        if (comma == std::string_view::npos)
          break;
        start = comma + 1;
      }
    }
    sqlite3_finalize(stmt);
    if (stepStatus != SQLITE_DONE) {
      result.error = sqlite3_errmsg(db_);
      sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
      return result;
    }
  }

  std::vector<std::string> unreferencedStripHashes;
  {
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db_, "SELECT hash FROM strip_blobs", -1, &stmt,
                           nullptr) != SQLITE_OK) {
      result.error = sqlite3_errmsg(db_);
      sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
      return result;
    }
    int stepStatus = SQLITE_OK;
    while ((stepStatus = sqlite3_step(stmt)) == SQLITE_ROW) {
      const char *raw = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0));
      const int len = sqlite3_column_bytes(stmt, 0);
      std::string hash = (raw && len > 0) ? std::string(raw, static_cast<size_t>(len))
                                          : std::string{};
      if (referencedStripHashes.find(hash) == referencedStripHashes.end())
        unreferencedStripHashes.push_back(std::move(hash));
    }
    sqlite3_finalize(stmt);
    if (stepStatus != SQLITE_DONE) {
      result.error = sqlite3_errmsg(db_);
      sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
      return result;
    }
  }

  if (!unreferencedStripHashes.empty()) {
    sqlite3_stmt *delStmt = nullptr;
    if (sqlite3_prepare_v2(db_, "DELETE FROM strip_blobs WHERE hash = ?", -1,
                           &delStmt, nullptr) != SQLITE_OK) {
      result.error = sqlite3_errmsg(db_);
      sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
      return result;
    }
    for (const auto &hash : unreferencedStripHashes) {
      sqlite3_reset(delStmt);
      sqlite3_clear_bindings(delStmt);
      sqlite3_bind_text(delStmt, 1, hash.c_str(), static_cast<int>(hash.size()),
                        SQLITE_TRANSIENT);
      if (sqlite3_step(delStmt) != SQLITE_DONE) {
        result.error = sqlite3_errmsg(db_);
        sqlite3_finalize(delStmt);
        sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        return result;
      }
      result.stripBlobsRemoved += sqlite3_changes(db_);
    }
    sqlite3_finalize(delStmt);
  }

  if (!execute("COMMIT")) {
    sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
    return result;
  }

  if (compact &&
      (result.fiddleStatesRemoved > 0 || result.stripBlobsRemoved > 0)) {
    if (!execute("VACUUM"))
      return result;
    result.compacted = true;
  }

  return result;
}

// ---------------------------------------------------------------------------
// Versions
// ---------------------------------------------------------------------------

void SqliteVersionStorage::putVersion(const VersionId &id, const Version &ver) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  sqlite3_reset(stmtPutVersion_);
  sqlite3_clear_bindings(stmtPutVersion_);

  sqlite3_bind_text(stmtPutVersion_, 1, id.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmtPutVersion_, 2, ver.stateHash.c_str(), -1,
                    SQLITE_TRANSIENT);
  sqlite3_bind_text(stmtPutVersion_, 3, ver.branchId.c_str(), -1,
                    SQLITE_TRANSIENT);
  sqlite3_bind_text(stmtPutVersion_, 4, ver.parentId.c_str(), -1,
                    SQLITE_TRANSIENT);
  sqlite3_bind_text(stmtPutVersion_, 5, ver.mergeParentId.c_str(), -1,
                    SQLITE_TRANSIENT);

  sqlite3_step(stmtPutVersion_);
}

std::optional<Version>
SqliteVersionStorage::getVersion(const VersionId &id) const {
  std::lock_guard<std::mutex> lock(dbMutex_);
  sqlite3_reset(stmtGetVersion_);
  sqlite3_clear_bindings(stmtGetVersion_);

  sqlite3_bind_text(stmtGetVersion_, 1, id.c_str(), -1, SQLITE_TRANSIENT);

  if (sqlite3_step(stmtGetVersion_) == SQLITE_ROW) {
    Version ver;
    ver.id = id;
    ver.stateHash = (const char *)sqlite3_column_text(stmtGetVersion_, 0);
    ver.branchId = (const char *)sqlite3_column_text(stmtGetVersion_, 1);

    auto *pId = (const char *)sqlite3_column_text(stmtGetVersion_, 2);
    if (pId)
      ver.parentId = pId;

    auto *mpId = (const char *)sqlite3_column_text(stmtGetVersion_, 3);
    if (mpId)
      ver.mergeParentId = mpId;

    auto *ts = (const char *)sqlite3_column_text(stmtGetVersion_, 4);
    if (ts)
      ver.createdAt = ts;

    return ver;
  }
  return std::nullopt;
}

bool SqliteVersionStorage::hasVersion(const VersionId &id) const {
  std::lock_guard<std::mutex> lock(dbMutex_);
  sqlite3_reset(stmtHasVersion_);
  sqlite3_clear_bindings(stmtHasVersion_);
  sqlite3_bind_text(stmtHasVersion_, 1, id.c_str(), -1, SQLITE_TRANSIENT);
  return sqlite3_step(stmtHasVersion_) == SQLITE_ROW;
}

void SqliteVersionStorage::removeVersion(const VersionId &id) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  sqlite3_reset(stmtRemoveVersion_);
  sqlite3_clear_bindings(stmtRemoveVersion_);
  sqlite3_bind_text(stmtRemoveVersion_, 1, id.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_step(stmtRemoveVersion_);
}

void SqliteVersionStorage::updateVersionParent(const VersionId &id,
                                               const VersionId &newParentId) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  sqlite3_reset(stmtUpdateVersionParent_);
  sqlite3_clear_bindings(stmtUpdateVersionParent_);
  sqlite3_bind_text(stmtUpdateVersionParent_, 1, newParentId.c_str(), -1,
                    SQLITE_TRANSIENT);
  sqlite3_bind_text(stmtUpdateVersionParent_, 2, id.c_str(), -1,
                    SQLITE_TRANSIENT);
  sqlite3_step(stmtUpdateVersionParent_);
}

std::vector<VersionId>
SqliteVersionStorage::getChildVersionIds(const VersionId &parentId) const {
  std::lock_guard<std::mutex> lock(dbMutex_);
  sqlite3_reset(stmtGetChildVersions_);
  sqlite3_clear_bindings(stmtGetChildVersions_);

  sqlite3_bind_text(stmtGetChildVersions_, 1, parentId.c_str(), -1,
                    SQLITE_TRANSIENT);
  sqlite3_bind_text(stmtGetChildVersions_, 2, parentId.c_str(), -1,
                    SQLITE_TRANSIENT);

  std::vector<VersionId> children;
  while (sqlite3_step(stmtGetChildVersions_) == SQLITE_ROW) {
    children.push_back(
        (const char *)sqlite3_column_text(stmtGetChildVersions_, 0));
  }
  return children;
}

std::vector<std::pair<VersionId, Version>>
SqliteVersionStorage::listAllVersions() const {
  std::lock_guard<std::mutex> lock(dbMutex_);
  sqlite3_reset(stmtListVersions_);
  sqlite3_clear_bindings(stmtListVersions_);

  std::vector<std::pair<VersionId, Version>> versions;
  while (sqlite3_step(stmtListVersions_) == SQLITE_ROW) {
    VersionId verId = (const char *)sqlite3_column_text(stmtListVersions_, 0);
    Version ver;
    ver.id = verId;
    ver.stateHash = (const char *)sqlite3_column_text(stmtListVersions_, 1);

    auto *bId = (const char *)sqlite3_column_text(stmtListVersions_, 2);
    if (bId)
      ver.branchId = bId;

    auto *pId = (const char *)sqlite3_column_text(stmtListVersions_, 3);
    if (pId)
      ver.parentId = pId;

    auto *mpId = (const char *)sqlite3_column_text(stmtListVersions_, 4);
    if (mpId)
      ver.mergeParentId = mpId;

    auto *ts = (const char *)sqlite3_column_text(stmtListVersions_, 5);
    if (ts)
      ver.createdAt = ts;

    versions.emplace_back(verId, ver);
  }
  return versions;
}

// ---------------------------------------------------------------------------
// Branches
// ---------------------------------------------------------------------------

void SqliteVersionStorage::putBranch(const BranchId &id,
                                     const std::string &name,
                                     const VersionId &headId) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  sqlite3_reset(stmtPutBranch_);
  sqlite3_clear_bindings(stmtPutBranch_);

  sqlite3_bind_text(stmtPutBranch_, 1, id.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmtPutBranch_, 2, name.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmtPutBranch_, 3, headId.c_str(), -1, SQLITE_TRANSIENT);

  sqlite3_step(stmtPutBranch_);
}

std::optional<std::pair<std::string, VersionId>>
SqliteVersionStorage::getBranch(const BranchId &id) const {
  std::lock_guard<std::mutex> lock(dbMutex_);
  sqlite3_reset(stmtGetBranch_);
  sqlite3_clear_bindings(stmtGetBranch_);

  sqlite3_bind_text(stmtGetBranch_, 1, id.c_str(), -1, SQLITE_TRANSIENT);

  if (sqlite3_step(stmtGetBranch_) == SQLITE_ROW) {
    return std::pair<std::string, VersionId>{
        (const char *)sqlite3_column_text(stmtGetBranch_, 0),
        (const char *)sqlite3_column_text(stmtGetBranch_, 1)};
  }
  return std::nullopt;
}

std::optional<BranchId>
SqliteVersionStorage::findBranchByName(const std::string &name) const {
  std::lock_guard<std::mutex> lock(dbMutex_);
  sqlite3_reset(stmtFindBranchByName_);
  sqlite3_clear_bindings(stmtFindBranchByName_);

  sqlite3_bind_text(stmtFindBranchByName_, 1, name.c_str(), -1,
                    SQLITE_TRANSIENT);

  if (sqlite3_step(stmtFindBranchByName_) == SQLITE_ROW) {
    return std::string(
        (const char *)sqlite3_column_text(stmtFindBranchByName_, 0));
  }
  return std::nullopt;
}

std::vector<std::tuple<BranchId, std::string, VersionId>>
SqliteVersionStorage::listBranches() const {
  std::lock_guard<std::mutex> lock(dbMutex_);
  sqlite3_reset(stmtListBranches_);
  sqlite3_clear_bindings(stmtListBranches_);

  std::vector<std::tuple<BranchId, std::string, VersionId>> result;
  while (sqlite3_step(stmtListBranches_) == SQLITE_ROW) {
    result.emplace_back(
        (const char *)sqlite3_column_text(stmtListBranches_, 0),
        (const char *)sqlite3_column_text(stmtListBranches_, 1),
        (const char *)sqlite3_column_text(stmtListBranches_, 2));
  }
  return result;
}

void SqliteVersionStorage::updateBranchHead(const BranchId &id,
                                            const VersionId &headId) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  sqlite3_reset(stmtUpdateBranchHead_);
  sqlite3_clear_bindings(stmtUpdateBranchHead_);

  sqlite3_bind_text(stmtUpdateBranchHead_, 1, headId.c_str(), -1,
                    SQLITE_TRANSIENT);
  sqlite3_bind_text(stmtUpdateBranchHead_, 2, id.c_str(), -1, SQLITE_TRANSIENT);

  sqlite3_step(stmtUpdateBranchHead_);
}

void SqliteVersionStorage::deleteBranch(const BranchId &id) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  sqlite3_reset(stmtDeleteBranch_);
  sqlite3_clear_bindings(stmtDeleteBranch_);
  sqlite3_bind_text(stmtDeleteBranch_, 1, id.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_step(stmtDeleteBranch_);
}

bool SqliteVersionStorage::branchNameExists(const std::string &name) const {
  std::lock_guard<std::mutex> lock(dbMutex_);
  sqlite3_reset(stmtBranchNameExists_);
  sqlite3_clear_bindings(stmtBranchNameExists_);
  sqlite3_bind_text(stmtBranchNameExists_, 1, name.c_str(), -1,
                    SQLITE_TRANSIENT);
  return sqlite3_step(stmtBranchNameExists_) == SQLITE_ROW;
}

// ---------------------------------------------------------------------------
// Libraries
// ---------------------------------------------------------------------------

void SqliteVersionStorage::putLibrary(const LibraryId &id,
                                      const std::string &name) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  sqlite3_reset(stmtPutLibrary_);
  sqlite3_clear_bindings(stmtPutLibrary_);
  sqlite3_bind_text(stmtPutLibrary_, 1, id.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmtPutLibrary_, 2, name.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_step(stmtPutLibrary_);
}

std::optional<std::string>
SqliteVersionStorage::getLibraryName(const LibraryId &id) const {
  std::lock_guard<std::mutex> lock(dbMutex_);
  sqlite3_reset(stmtGetLibraryName_);
  sqlite3_clear_bindings(stmtGetLibraryName_);
  sqlite3_bind_text(stmtGetLibraryName_, 1, id.c_str(), -1, SQLITE_TRANSIENT);
  if (sqlite3_step(stmtGetLibraryName_) == SQLITE_ROW) {
    return std::string(
        (const char *)sqlite3_column_text(stmtGetLibraryName_, 0));
  }
  return std::nullopt;
}

std::vector<std::pair<LibraryId, std::string>>
SqliteVersionStorage::listLibraries() const {
  std::lock_guard<std::mutex> lock(dbMutex_);
  sqlite3_reset(stmtListLibraries_);
  sqlite3_clear_bindings(stmtListLibraries_);
  std::vector<std::pair<LibraryId, std::string>> result;
  while (sqlite3_step(stmtListLibraries_) == SQLITE_ROW) {
    result.emplace_back(
        (const char *)sqlite3_column_text(stmtListLibraries_, 0),
        (const char *)sqlite3_column_text(stmtListLibraries_, 1));
  }
  return result;
}

bool SqliteVersionStorage::libraryNameExists(const std::string &name) const {
  std::lock_guard<std::mutex> lock(dbMutex_);
  sqlite3_reset(stmtLibraryNameExists_);
  sqlite3_clear_bindings(stmtLibraryNameExists_);
  sqlite3_bind_text(stmtLibraryNameExists_, 1, name.c_str(), -1,
                    SQLITE_TRANSIENT);
  return sqlite3_step(stmtLibraryNameExists_) == SQLITE_ROW;
}

bool SqliteVersionStorage::renameLibrary(const LibraryId &id,
                                         const std::string &name) {
  std::lock_guard<std::mutex> lock(dbMutex_);
  sqlite3_reset(stmtRenameLibrary_);
  sqlite3_clear_bindings(stmtRenameLibrary_);
  sqlite3_bind_text(stmtRenameLibrary_, 1, name.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmtRenameLibrary_, 2, id.c_str(), -1, SQLITE_TRANSIENT);
  int rc = sqlite3_step(stmtRenameLibrary_);
  return rc == SQLITE_DONE && sqlite3_changes(db_) > 0;
}

} // namespace fiddle::versioning
