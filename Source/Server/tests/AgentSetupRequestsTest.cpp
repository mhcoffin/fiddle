// Request logic behind the MCP setup tools (AgentSetupRequests.h): Dorico
// instrument search, kit chair names, and merging a library.save request into
// a stored library.
#include "../AgentSetupRequests.h"

#include <iostream>

namespace {

int passed = 0;
int failed = 0;

#define CHECK(condition)                                                       \
  do {                                                                         \
    if (condition)                                                             \
      ++passed;                                                                \
    else {                                                                     \
      ++failed;                                                                \
      std::cerr << "FAIL [" << __FILE__ << ":" << __LINE__                     \
                << "]: " #condition << std::endl;                              \
    }                                                                          \
  } while (false)

using namespace fiddle;

BrowsableInstrument instrument(const char *name, const char *entity, const char *family,
                               bool isDefault = true) {
  BrowsableInstrument result;
  result.name = name;
  result.entityID = entity;
  result.family = family;
  result.isDefault = isDefault;
  return result;
}

juce::var object(std::initializer_list<std::pair<const char *, juce::var>> properties) {
  auto *result = new juce::DynamicObject();
  for (const auto &[name, value] : properties) result->setProperty(name, value);
  return juce::var(result);
}

juce::var array(std::initializer_list<juce::var> values) {
  juce::Array<juce::var> result;
  for (const auto &value : values) result.add(value);
  return juce::var(result);
}

agent::LibraryEditChecks checks() {
  agent::LibraryEditChecks result;
  result.instrumentExists = [](const std::string &id) { return id == "instrument.strings.violin" || id == "instrument.wind.flutes.flute"; };
  result.instrumentPluginAvailable = [](int uid) { return uid == 11 || uid == 22; };
  result.mapAvailable = [](LibraryMapKind kind, const std::string &id, const juce::String &path) {
    if (kind == LibraryMapKind::percussion) return id == "perc.kit";
    if (path.isNotEmpty()) return path == "/maps/new.doricolib" && id == "map.new";
    return id == "map.known";
  };
  result.percussionMapInstruments = [](const std::string &id, const juce::String &) {
    return id == "perc.kit" ? std::optional<std::vector<std::string>>({"snare", "kick"}) : std::nullopt;
  };
  result.patchUsageCount = [](const std::string &id) { return id == "used" ? 2 : 0; };
  return result;
}

std::function<std::string()> ids() {
  auto next = std::make_shared<int>(0);
  return [next] { return "id-" + std::to_string(++*next); };
}

LibraryCatalogSnapshot stored() {
  LibraryCatalogSnapshot library;
  library.id = "lib";
  library.name = "Strings";
  library.vendor = "Vendor";
  library.exists = true;
  LibraryPatchRow violin;
  violin.id = "violin";
  violin.libraryId = "lib";
  violin.name = "Violin";
  violin.pluginUid = 11;
  violin.pluginState = {1, 2, 3};
  violin.expressionMapId = "map.known";
  violin.expectedPresetName = "Violins";
  violin.setupComplete = true;
  LibraryPatchRow used = violin;
  used.id = "used";
  used.name = "Used";
  library.patches = {violin, used};
  return library;
}

void testSearch() {
  std::vector<BrowsableInstrument> instruments{
      instrument("Violin", "instrument.strings.violin", "strings"),
      instrument("Violin (Baroque)", "instrument.strings.violin.baroque", "strings", false),
      instrument("Viola", "instrument.strings.viola", "strings"),
      instrument("Electric Violin", "instrument.strings.violin.electric", "strings"),
      instrument("Flute", "instrument.wind.flutes.flute", "wind"),
  };
  auto results = agent::searchInstruments(instruments, "violin", "", false, 10);
  CHECK(results.size() == 2);
  CHECK(results[0]->name == "Violin");
  CHECK(results[1]->name == "Electric Violin");
  results = agent::searchInstruments(instruments, "violin", "", true, 10);
  CHECK(results.size() == 3);
  CHECK(results[1]->name == "Violin (Baroque)"); // a prefix match outranks a later word
  results = agent::searchInstruments(instruments, "flutes flute", "", false, 10);
  CHECK(results.size() == 1 && results[0]->name == "Flute");
  results = agent::searchInstruments(instruments, "", "wind", false, 10);
  CHECK(results.size() == 1 && results[0]->name == "Flute");
  CHECK(agent::searchInstruments(instruments, "", "", true, 2).size() == 2);
  CHECK(agent::suggestedRole(instruments[0]) == "section");
  CHECK(agent::suggestedRole(instruments[4]) == "solo");
}

void testMatching() {
  CHECK(agent::matchesSearch("Hi-hat", "hi"));
  CHECK(!agent::matchesSearch("China (Opera) Gongs", "hi"));
  CHECK(agent::matchesSearch("VSL Hi-Hat", "hihat"));
  CHECK(agent::matchesSearch("Violoncello instrument.strings.violoncello", "cello"));
  CHECK(agent::matchesSearch("AC Syn Brass — Horn 1", "horn brass"));
  CHECK(!agent::matchesSearch("AC Syn Brass — Horn 1", "horn flute"));
  CHECK(agent::matchesSearch("anything", ""));
  CHECK(agent::matchesSearch("instrument.wind.flutes.flute", "flutes"));
  CHECK(!agent::matchesSearch("Trumpet", "rum")); // short words must start a word
}

void testCoversInstrument() {
  const std::vector<std::string> listed{"instrument.band.unpitched.tomtom.high.alias.tom-high",
                                        "instrument.drumset.snare"};
  CHECK(agent::coversInstrument(listed, "instrument.band.unpitched.tomtom.high"));
  CHECK(agent::coversInstrument(listed, "instrument.band.unpitched.tomtom.high.alias.other"));
  CHECK(agent::coversInstrument(listed, "instrument.drumset.snare"));
  CHECK(!agent::coversInstrument(listed, "instrument.band.unpitched.tomtom.low"));
  CHECK(!agent::coversInstrument(listed, "instrument.drumset"));
}

void testPlayerCapture() {
  using agent::PlayerCapture;
  LibraryPatchRow patch;
  patch.revision = 3;
  patch.pluginUid = 11;
  patch.expectedPresetName = "Concert D";
  patch.setupComplete = false;
  const auto base = agent::patchBaseline(patch);
  agent::PlayerSessionState open;
  open.open = true;
  open.session = "s7";
  open.status = "loaded";
  open.changed = true;
  open.baseline = base;
  CHECK(agent::decidePlayerCapture(open, "", false, base) == PlayerCapture::capture);
  CHECK(agent::decidePlayerCapture(open, "s7", false, base) == PlayerCapture::capture);
  // An answer for an earlier window never captures the new one.
  CHECK(agent::decidePlayerCapture(open, "s6", false, base) == PlayerCapture::stale);

  // The patch changed while the window was open: saved content, another
  // expected preset, finished elsewhere, or another player.
  auto saved = patch;
  saved.revision = 4;
  CHECK(agent::decidePlayerCapture(open, "s7", false, agent::patchBaseline(saved)) == PlayerCapture::patchChanged);
  auto otherPreset = patch;
  otherPreset.expectedPresetName = "Upright";
  CHECK(agent::decidePlayerCapture(open, "s7", false, agent::patchBaseline(otherPreset)) == PlayerCapture::patchChanged);
  auto finished = patch;
  finished.setupComplete = true;
  CHECK(agent::decidePlayerCapture(open, "s7", false, agent::patchBaseline(finished)) == PlayerCapture::patchChanged);
  auto otherPlayer = patch;
  otherPlayer.pluginUid = 22;
  CHECK(agent::decidePlayerCapture(open, "s7", false, agent::patchBaseline(otherPlayer)) == PlayerCapture::patchChanged);

  auto unchanged = open;
  unchanged.changed = false;
  CHECK(agent::decidePlayerCapture(unchanged, "s7", false, base) == PlayerCapture::unchanged);
  CHECK(agent::decidePlayerCapture(unchanged, "s7", true, base) == PlayerCapture::capture);
  auto loading = open;
  loading.status = "loading";
  CHECK(agent::decidePlayerCapture(loading, "", false, base) == PlayerCapture::loading);
  auto broken = open;
  broken.status = "failed";
  CHECK(agent::decidePlayerCapture(broken, "", false, base) == PlayerCapture::failed);
  // After a capture the window is closed: a repeat of that answer succeeds
  // without capturing again; anything else finds nothing open.
  agent::PlayerSessionState done;
  done.lastCaptured = "s7";
  CHECK(agent::decidePlayerCapture(done, "s7", false, base) == PlayerCapture::alreadyCaptured);
  CHECK(agent::decidePlayerCapture(done, "", false, base) == PlayerCapture::notOpen);
  CHECK(agent::decidePlayerCapture(done, "s6", false, base) == PlayerCapture::stale);
  // Reopened after a capture: the old answer is still recognised as done.
  auto reopened = open;
  reopened.session = "s8";
  reopened.lastCaptured = "s7";
  CHECK(agent::decidePlayerCapture(reopened, "s7", false, base) == PlayerCapture::alreadyCaptured);
  CHECK(agent::decidePlayerCapture(reopened, "s8", false, base) == PlayerCapture::capture);
}

void testKitNames() {
  const auto names = agent::kitChairNames({"Snare", "Wood Block", "Wood Block", "Kick"});
  CHECK(names[0] == "Snare");
  CHECK(names[1] == "Wood Block 1");
  CHECK(names[2] == "Wood Block 2");
  CHECK(names[3] == "Kick");
}

void testCreateLibrary() {
  const auto params = object({
      {"name", "Winds"}, {"vendor", "V"}, {"pluginUid", 22},
      {"patches", array({
          object({{"name", "Flute"}, {"instrumentEntityId", "instrument.wind.flutes.flute"},
                  {"expressionMapId", "map.new"}, {"expressionMapPath", "/maps/new.doricolib"},
                  {"expectedPresetName", "Flute Legato"}}),
          object({{"name", "Flute plain"}, {"pluginUid", 11}}),
      })},
  });
  const auto edit = agent::mergeLibraryEdit(std::nullopt, params, checks(), ids());
  CHECK(edit.ok);
  CHECK(edit.created);
  CHECK(edit.target.id == "id-1");
  CHECK(edit.target.name == "Winds");
  CHECK(edit.target.patches.size() == 2);
  CHECK(edit.target.patches[0].pluginUid == 22);
  CHECK(!edit.target.patches[0].setupComplete); // waits for the user's preset capture
  CHECK(edit.target.patches[1].pluginUid == 11);
  CHECK(edit.target.patches[1].setupComplete); // no expected preset: nothing to capture
  CHECK(edit.target.patches[1].expressionMapId.empty()); // no map is fine
  CHECK(edit.target.patches[1].position == 1);
  CHECK(edit.target.patches[1].libraryId == "id-1");
  CHECK(edit.imports.size() == 1 && edit.imports[0].entityId == "map.new");
  CHECK(edit.addedPatchIds.size() == 2);

  CHECK(!agent::mergeLibraryEdit(std::nullopt, object({{"name", "X"}}), checks(), ids()).ok);
  CHECK(!agent::mergeLibraryEdit(std::nullopt,
      object({{"patches", array({object({{"name", "A"}, {"pluginUid", 11}})})}}), checks(), ids()).ok);
  // Without a player for the patch or the library.
  CHECK(!agent::mergeLibraryEdit(std::nullopt,
      object({{"name", "X"}, {"patches", array({object({{"name", "A"}})})}}), checks(), ids()).ok);
  // Not an installed instrument plug-in.
  CHECK(!agent::mergeLibraryEdit(std::nullopt,
      object({{"name", "X"}, {"patches", array({object({{"name", "A"}, {"pluginUid", 99}})})}}), checks(), ids()).ok);
  // A map neither in Fiddle nor given a file.
  const auto missingMap = agent::mergeLibraryEdit(std::nullopt,
      object({{"name", "X"}, {"pluginUid", 11},
              {"patches", array({object({{"name", "A"}, {"expressionMapId", "map.other"}})})}}),
      checks(), ids());
  CHECK(!missingMap.ok && missingMap.error.contains("not in Fiddle"));
  // An unknown instrument.
  CHECK(!agent::mergeLibraryEdit(std::nullopt,
      object({{"name", "X"}, {"pluginUid", 11},
              {"patches", array({object({{"name", "A"}, {"instrumentEntityId", "instrument.nope"}})})}}),
      checks(), ids()).ok);
  // An ID that doesn't exist yet is not a way to create a library.
  CHECK(!agent::mergeLibraryEdit(std::nullopt, object({{"libraryId", "nope"}, {"name", "X"}}), checks(), ids()).ok);
}

void testUpdateLibrary() {
  // Partial edits keep what they don't mention, including captured state.
  auto edit = agent::mergeLibraryEdit(stored(),
      object({{"libraryId", "lib"}, {"variant", "Pro"},
              {"patches", array({object({{"id", "violin"}, {"family", "strings"}})})}}),
      checks(), ids());
  CHECK(edit.ok);
  CHECK(!edit.created);
  CHECK(edit.target.name == "Strings" && edit.target.vendor == "Vendor" && edit.target.variant == "Pro");
  CHECK(edit.target.patches[0].family == "strings");
  CHECK(edit.target.patches[0].pluginState.size() == 3);
  CHECK(edit.target.patches[0].setupComplete);
  CHECK(edit.target.patches[0].expressionMapId == "map.known");

  // A new expected preset needs the user again; an empty string clears a map.
  edit = agent::mergeLibraryEdit(stored(),
      object({{"libraryId", "lib"},
              {"patches", array({object({{"id", "violin"}, {"expectedPresetName", "Violins Pro"},
                                         {"expressionMapId", ""}})})}}),
      checks(), ids());
  CHECK(edit.ok);
  CHECK(!edit.target.patches[0].setupComplete);
  CHECK(edit.target.patches[0].pluginState.size() == 3); // kept until the user captures again
  CHECK(edit.target.patches[0].expressionMapId.empty());

  // A new player drops the old player's state.
  edit = agent::mergeLibraryEdit(stored(),
      object({{"libraryId", "lib"}, {"patches", array({object({{"id", "violin"}, {"pluginUid", 22}})})}}),
      checks(), ids());
  CHECK(edit.ok);
  CHECK(edit.target.patches[0].pluginUid == 22);
  CHECK(edit.target.patches[0].pluginState.empty());
  CHECK(!edit.target.patches[0].setupComplete);

  // Removing and adding in one step; new patches go last.
  edit = agent::mergeLibraryEdit(stored(),
      object({{"libraryId", "lib"}, {"removePatchIds", array({"violin"})},
              {"patches", array({object({{"name", "Viola"}, {"pluginUid", 11}})})}}),
      checks(), ids());
  CHECK(edit.ok);
  CHECK(edit.target.patches.size() == 2);
  CHECK(edit.target.patches[0].id == "used" && edit.target.patches[0].position == 0);
  CHECK(edit.target.patches[1].name == "Viola" && edit.target.patches[1].position == 1);

  // Patches that layers use can't be removed.
  edit = agent::mergeLibraryEdit(stored(),
      object({{"libraryId", "lib"}, {"removePatchIds", array({"used"})}}), checks(), ids());
  CHECK(!edit.ok && edit.error.contains("layers use"));
  CHECK(!agent::mergeLibraryEdit(stored(),
      object({{"libraryId", "lib"}, {"removePatchIds", array({"nope"})}}), checks(), ids()).ok);
  CHECK(!agent::mergeLibraryEdit(stored(),
      object({{"libraryId", "lib"}, {"patches", array({object({{"id", "nope"}})})}}), checks(), ids()).ok);
  CHECK(!agent::mergeLibraryEdit(stored(),
      object({{"libraryId", "lib"}, {"patches", array({object({{"id", "violin"}}), object({{"id", "violin"}})})}}),
      checks(), ids()).ok);
}

void testPercussion() {
  auto edit = agent::mergeLibraryEdit(stored(),
      object({{"libraryId", "lib"},
              {"patches", array({object({{"id", "violin"}, {"percussionMapId", "perc.kit"},
                                         {"percussionPlayAs", object({{"instrument.drums.snare", "snare"}})}})})}}),
      checks(), ids());
  CHECK(edit.ok);
  CHECK(edit.target.patches[0].percussionMapId == "perc.kit");
  CHECK(edit.target.patches[0].percussionPlayAs.at("instrument.drums.snare") == "snare");
  // Play as must name one of the map's instruments.
  edit = agent::mergeLibraryEdit(stored(),
      object({{"libraryId", "lib"},
              {"patches", array({object({{"id", "violin"}, {"percussionMapId", "perc.kit"},
                                         {"percussionPlayAs", object({{"instrument.drums.snare", "cowbell"}})}})})}}),
      checks(), ids());
  CHECK(!edit.ok && edit.error.contains("cowbell"));
  // Play as without a percussion map.
  CHECK(!agent::mergeLibraryEdit(stored(),
      object({{"libraryId", "lib"},
              {"patches", array({object({{"id", "violin"}, {"percussionPlayAs", object({{"a", "snare"}})}})})}}),
      checks(), ids()).ok);
  // A path without the map's ID.
  CHECK(!agent::mergeLibraryEdit(stored(),
      object({{"libraryId", "lib"},
              {"patches", array({object({{"id", "violin"}, {"expressionMapPath", "/maps/new.doricolib"}})})}}),
      checks(), ids()).ok);
}

void testBridgeCheck() {
  using agent::bridgeCheck;
  // A different version mutes notes, even if an export was verified earlier.
  CHECK(bridgeCheck("mismatched", true, true).state == "differentVersion");
  CHECK(bridgeCheck("matched", false, false).state == "playing");
  CHECK(bridgeCheck("absent", true, true).state == "playing");
  CHECK(bridgeCheck("unsupported", true, false).state == "playing");
  // Nothing arrived: missing from the project's template only once other
  // chairs have reported since playback started.
  CHECK(bridgeCheck("absent", false, true).state == "notInProjectTemplate");
  CHECK(bridgeCheck("absent", false, false).state == "checkOnPlayback");
  CHECK(bridgeCheck("unsupported", false, true).state == "unchecked");
  CHECK(bridgeCheck("", false, false).state == "unchecked");
  CHECK(bridgeCheck("mismatched", false, false).message.contains("playback template"));
  // Dorico's project has another revision Fiddle can decode, older or newer.
  CHECK(bridgeCheck("matched", false, true, 3, 4).state == "playingProjectRevision");
  CHECK(bridgeCheck("matched", false, true, 3, 4).message.contains("an older revision"));
  CHECK(bridgeCheck("matched", false, true, 3, 4).message.contains("(r3)"));
  CHECK(bridgeCheck("matched", false, true, 5, 4).message.contains("a newer revision"));
  CHECK(bridgeCheck("matched", false, true, 0, 4).state == "playing");
  CHECK(!agent::bridgeNeedsAttention("playingProjectRevision", 0));
  CHECK(agent::bridgeNeedsAttention("playingProjectRevision", 2));
  // A beacon matching several installed revisions says so.
  CHECK(bridgeCheck("mismatched", false, true, 0, 4, true).message.contains("more than one revision"));
  CHECK(bridgeCheck("mismatched", false, true).message.contains("edited or unknown copy"));

  // Attention: muted or unsent chairs, and withheld notes in any state.
  CHECK(!agent::bridgeNeedsAttention("playing", 0));
  CHECK(!agent::bridgeNeedsAttention("checkOnPlayback", 0));
  CHECK(agent::bridgeNeedsAttention("playing", 3));
  CHECK(agent::bridgeNeedsAttention("checkOnPlayback", 1));
  CHECK(agent::bridgeNeedsAttention("differentVersion", 0));
  CHECK(agent::bridgeNeedsAttention("notInProjectTemplate", 0));
  CHECK(agent::bridgeNeedsAttention("unchecked", 0));
}

void testProjectSettings() {
  ProjectSettings base;
  base.lockedChairIds.insert("chair-1");
  const auto json = agent::projectSettingsToJson(base);
  CHECK(int(json["playbackDelayMs"]) == 1000);
  CHECK(int(json["doricoDurationPercents"]["staccato"]) == 50);
  CHECK(int(json["doricoSwitchLeadTicks"]) == 10);
  CHECK(double(json["doricoDynamics"]["primaryBeatStress"]) == 0.25);
  CHECK(double(json["doricoDynamics"]["unpitchedPrimaryBeatStress"]) == 0.35);
  CHECK(json["lockedChairIds"].getArray() != nullptr &&
        json["lockedChairIds"].getArray()->size() == 1);

  // Partial update preserves unspecified fields and rounds stress/accent to hundredths.
  auto edit = agent::mergeProjectSettings(base, object({
      {"playbackDelayMs", 750},
      {"doricoDurationPercents", object({{"staccato", 60}})},
      {"doricoSwitchLeadTicks", 25},
      {"doricoDynamics", object({{"lowerPower", 2.0}, {"primaryBeatStress", 0.336},
                                 {"unpitchedBeatStress", 0.2}})}
  }));
  CHECK(edit.ok && edit.changed);
  CHECK(edit.target.playbackDelayMs == 750);
  CHECK(edit.target.doricoDurationPercents[static_cast<size_t>(DurationCategory::Staccato)] == 60);
  CHECK(edit.target.doricoDurationPercents[static_cast<size_t>(DurationCategory::Note)] == 90);
  CHECK(edit.target.doricoSwitchLeadTicks == 25);
  CHECK(edit.target.doricoDynamics.lowerPower == 2.0);
  CHECK(edit.target.doricoDynamics.upperPower == 2.5);
  CHECK(edit.target.doricoDynamics.primaryBeatStress == 0.34);
  CHECK(edit.target.doricoDynamics.unpitchedBeatStress == 0.2);
  CHECK(edit.target.lockedChairIds.count("chair-1") == 1);

  // No-op when values already match.
  auto noop = agent::mergeProjectSettings(base, object({{"playbackDelayMs", 1000}}));
  CHECK(noop.ok && !noop.changed);

  // Rejections: empty update, unknown key, out-of-range, minLevel >= maxLevel.
  CHECK(!agent::mergeProjectSettings(base, object({})).ok);
  CHECK(!agent::mergeProjectSettings(base, object({{"unknownKey", 1}})).ok);
  CHECK(!agent::mergeProjectSettings(base, object({{"playbackDelayMs", 6000}})).ok);
  CHECK(!agent::mergeProjectSettings(base, object({{"doricoDurationPercents", object({{"staccato", 0}})}})).ok);
  CHECK(!agent::mergeProjectSettings(base, object({{"doricoDurationPercents", object({{"bogus", 50}})}})).ok);
  CHECK(!agent::mergeProjectSettings(base, object({{"doricoDynamics", object({{"minLevel", 0}, {"maxLevel", 0}})}})).ok);
  CHECK(!agent::mergeProjectSettings(base, object({{"doricoDynamics", object({{"minLevel", 1}})}})).ok);
  CHECK(!agent::mergeProjectSettings(base, object({{"doricoDynamics", object({{"maxLevel", -1}})}})).ok);
  CHECK(!agent::mergeProjectSettings(base, object({{"doricoDynamics", object({{"midpoint", 1.5}})}})).ok);
  CHECK(!agent::mergeProjectSettings(base, object({{"doricoDynamics", object({{"accent", -0.5}})}})).ok);
  CHECK(!agent::mergeProjectSettings(base, object({{"doricoDynamics", object({{"ghost", 6.5}})}})).ok);
  CHECK(!agent::mergeProjectSettings(base, object({{"doricoDynamics", object({{"primaryBeatStress", 6.5}})}})).ok);
  CHECK(!agent::mergeProjectSettings(base, object({{"doricoDynamics", object({{"beatStress", -6.5}})}})).ok);
  CHECK(!agent::mergeProjectSettings(base, object({{"doricoDynamics", object({{"unpitchedPrimaryBeatStress", 7.0}})}})).ok);
  CHECK(!agent::mergeProjectSettings(base, object({{"doricoDynamics", object({{"unpitchedBeatStress", -7.0}})}})).ok);
  CHECK(!agent::mergeProjectSettings(base, object({{"doricoDynamics", object({{"bogus", 1.0}})}})).ok);

  // Boundary values survive ProjectSettings serialize/deserialize round-trip.
  auto boundary = agent::mergeProjectSettings(base, object({
      {"doricoDynamics", object({
          {"minLevel", -12}, {"maxLevel", 12},
          {"accent", 6.0}, {"marcato", 0.0}, {"tenuto", 6.0}, {"ghost", 6.0},
          {"primaryBeatStress", -6.0}, {"beatStress", 6.0},
          {"unpitchedPrimaryBeatStress", 6.0}, {"unpitchedBeatStress", -6.0},
      })},
  }));
  CHECK(boundary.ok);
  const auto restored = ProjectSettings::deserialize(boundary.target.serialize());
  CHECK(restored == boundary.target);
}

void testInsertTarget() {
  juce::String err;
  auto layer = agent::parseInsertTarget(
      object({{"targetType", "layer"}, {"targetId", "strip-1"}, {"position", "post"}}), true, err);
  CHECK(layer.has_value() && layer->kind == agent::InsertTargetKind::layer &&
        layer->targetId == "strip-1" && layer->position == agent::InsertPosition::post);

  auto bus = agent::parseInsertTarget(
      object({{"targetType", "bus"}, {"targetId", "bus-1"}}), true, err);
  CHECK(bus.has_value() && bus->kind == agent::InsertTargetKind::bus &&
        bus->targetId == "bus-1" && !bus->position.has_value());

  auto master = agent::parseInsertTarget(
      object({{"targetType", "master"}}), true, err);
  CHECK(master.has_value() && master->kind == agent::InsertTargetKind::master &&
        master->targetId.isEmpty() && !master->position.has_value());

  // Error cases
  CHECK(!agent::parseInsertTarget(object({{"targetType", "bogus"}}), true, err).has_value());
  CHECK(!agent::parseInsertTarget(object({{"targetType", "layer"}}), true, err).has_value());
  CHECK(!agent::parseInsertTarget(object({{"targetType", "master"}, {"targetId", "m"}}), true, err).has_value());
  CHECK(!agent::parseInsertTarget(object({{"targetType", "master"}, {"position", "pre"}}), true, err).has_value());
  CHECK(!agent::parseInsertTarget(object({{"targetType", "layer"}, {"targetId", "s"}, {"position", "mid"}}), true, err).has_value());
  CHECK(!agent::parseInsertTarget(object({{"targetType", "layer"}, {"targetId", "s"}, {"position", "pre"}}), false, err).has_value());
}

} // namespace

int main() {
  testSearch();
  testMatching();
  testCoversInstrument();
  testPlayerCapture();
  testBridgeCheck();
  testKitNames();
  testCreateLibrary();
  testUpdateLibrary();
  testPercussion();
  testProjectSettings();
  testInsertTarget();
  std::cout << passed << " passed, " << failed << " failed" << std::endl;
  return failed == 0 ? 0 : 1;
}
