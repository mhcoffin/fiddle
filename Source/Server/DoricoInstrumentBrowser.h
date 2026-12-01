#pragma once

#include <juce_core/juce_core.h>
#include <unordered_map>
#include <vector>

namespace fiddle {

/**
 * Represents a single instrument parsed from Dorico's instruments.xml.
 */
struct BrowsableInstrument {
  juce::String name;            // e.g., "Violin"
  juce::String entityID;        // e.g., "instrument.strings.violin"
  juce::String musicXMLSoundID; // e.g., "strings.violin"
  juce::String family;          // Top-level family derived from musicXMLSoundID
  bool isDefault = true;        // true if no parentEntityID (this is the root variant)
  juce::String kitDefinitionID; // a percussion kit's definition, e.g. "kit-definition.kit.wood.blocks"
  std::vector<juce::String> kitInstruments; // a kit's instruments, from kitDefinitions.xml
};

/**
 * Parses Dorico's instruments.xml to provide a browsable list of
 * all available instruments. Used by the Setup tab to let users
 * choose which instruments to support.
 */
class DoricoInstrumentBrowser {
public:
  DoricoInstrumentBrowser();

  /**
   * Find the instruments.xml file from the latest Dorico installation.
   * Scans /Applications/Dorico *.app for the highest version.
   * @return Path to instruments.xml, or empty File if not found.
   */
  juce::File findInstrumentsXml() const;

  /**
   * Parse the given instruments.xml file.
   * @return true if parsing succeeded and at least one instrument was found.
   */
  bool parseInstrumentsXml(const juce::File &file);

  /**
   * Parse from the auto-detected Dorico installation.
   * Convenience method that calls findInstrumentsXml() then
   * loadFromDirectory().
   */
  bool loadFromDorico();

  /// Parse instruments.xml, instrumentScoreOrders.xml, and kitDefinitions.xml
  /// from `dir` and build the cached JSON/var representation.
  bool loadFromDirectory(const juce::File &dir);

  /// Returns a fingerprint string describing the detected Dorico instrument
  /// XML files (path, modification time, and size), or empty if none found.
  std::string computeSourceFingerprint() const;

  /// Serialize parsed instruments + score order + source fingerprint as a
  /// compact JSON cache entry suitable for persistence in SQLite settings.
  std::string exportCacheJson(const std::string &fingerprint) const;

  /// Restore parsed instruments + score order from a previously exported cache
  /// entry if its schema and fingerprint match `expectedFingerprint`.
  bool loadFromCache(const std::string &expectedFingerprint,
                     const std::string &cachedJson);

  bool isLoaded() const { return !instruments_.empty(); }

  /**
   * Parse the score order XML file (instrumentScoreOrders.xml).
   * Extracts the "Orchestral" score order mapping entityID → position.
   * @return true if parsing succeeded.
   */
  bool parseScoreOrders(const juce::File& file);

  /**
   * Parse kitDefinitions.xml and give each kit instrument its instruments.
   * @return true if at least one kit definition was found.
   */
  bool parseKitDefinitions(const juce::File &file);

  /**
   * Get the "Orchestral" score order map: entityID → position.
   * Lower position = higher in the orchestral score.
   */
  const std::unordered_map<juce::String, int>& getScoreOrder() const;

  /**
   * Get all parsed instruments.
   */
  const std::vector<BrowsableInstrument> &getInstruments() const;

  /**
   * Get the full instrument list as a JSON string for sending to the WebView.
   * Returns a JSON array of objects with: name, entityID, musicXMLSoundID,
   * family.
   */
  juce::String getInstrumentsAsJson() const { return cachedJson_; }

  /**
   * Get the full instrument list as a pre-built juce::var array (avoids
   * re-parsing cachedJson_ when broadcasting via broadcastMessage).
   */
  const juce::var &getInstrumentsAsVar() const { return cachedVar_; }

  /**
   * Get the unique set of instrument families found.
   */
  std::vector<juce::String> getFamilies() const;

private:
  void buildJsonCache();
  std::vector<BrowsableInstrument> instruments_;
  std::unordered_map<juce::String, int> scoreOrder_; // entityID → orchestral position
  juce::var cachedVar_;    // Built once after parsing/cache load
  juce::String cachedJson_; // Built once after parsing/cache load
};

} // namespace fiddle
