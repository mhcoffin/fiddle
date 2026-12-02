#include "MainComponent.h"
#include "StartupVersionIdentity.h"
#include "HostTransport.h"
#include "FileChooserLaunch.h"
#include "LaunchWindowPlacement.h"
#include "AudioDeviceSettings.h"
#include "ChairLayerActions.h"
#include "LayerLibrarySetupAction.h"
#include "LibraryCatalogAction.h"
#include "PercussionMap.h"
#include "UndoActions.h"
#include "LuaParamJson.h"
#include "ChairActions.h"
#include "ProjectSettingsAction.h"
#include "MixerControlActions.h"
#include "RenderAheadEngine.h"
#include "ProjectRestoreReport.h"
#include "ProjectRestoreService.h"
#include "DoricoConfigGenerator.h"
#include "ExpressionMapCommandService.h"
#include "ExpressionMapJsHandlers.h"
#include "BridgeMapCommands.h"
#include "FiddleConfig.h"
#include "MasterAudioCommandService.h"
#include "MasterAudioJsHandlers.h"
#include "GroupBusCommandService.h"
#include "GroupBusActions.h"
#include "GroupBusJsHandlers.h"
#include "MixerCommandService.h"
#include "MixerJsHandlers.h"
#include "PluginCommandService.h"
#include "PluginChangeSuppression.h"
#include "PluginJsHandlers.h"
#include "StripAudioCommandService.h"
#include "StripAudioJsHandlers.h"

#include "midi_event.pb.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <google/protobuf/text_format.h>
#include <memory>
#include <set>
#include <string>

namespace fiddle {
namespace {

constexpr uint32_t kPluginStateSettleMs = 5000;
/// Settings > Windows, on this Mac: "1" (default) returns windows to their
/// saved places after a Restart Fiddle relaunch (LaunchWindowPlacement.h).
constexpr const char *kReturnWindowsAfterRestartSetting =
    "return_windows_after_restart";

} // namespace

struct MainComponent::InstrumentBrowserLoadResult {
  DoricoInstrumentBrowser browser;
  bool loaded = false;
  bool fromCache = false;
  std::string cacheToPersist;
  int64_t elapsedMs = 0;
  bool cancelled = false;
};

namespace {
constexpr const char *kDoricoInstrumentsCacheKey =
    "dorico_instruments_cache_v1";
constexpr const char *kLastBranchIdSetting = "last_branch_id";
constexpr const char *kLastVersionIdSetting = "last_version_id";
} // namespace

void MainComponent::logStartupPhase(const juce::String &label) {
  const auto now = std::chrono::steady_clock::now();
  const auto phaseMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                           now - startupPhaseTime_)
                           .count();
  const auto totalMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                           now - startupStartTime_)
                           .count();
  startupPhaseTime_ = now;
  const juce::String line = "[Startup] " + label + " (" +
                            juce::String(phaseMs) + "ms, total " +
                            juce::String(totalMs) + "ms)";
  std::cerr << line << std::endl;
  if (startupLogFile_ != juce::File{})
    startupLogFile_.appendText(line + "\n");
}

void MainComponent::persistActiveVersionIdentity() {
  if (!db_.isOpen())
    return;
  if (!currentBranchId_.empty())
    db_.saveSetting(kLastBranchIdSetting, currentBranchId_);
  if (!currentVersionId_.empty())
    db_.saveSetting(kLastVersionIdSetting, currentVersionId_);
}

void MainComponent::clearActiveVersionIdentity() {
  if (!db_.isOpen())
    return;
  db_.saveSetting(kLastBranchIdSetting, "");
  db_.saveSetting(kLastVersionIdSetting, "");
}

void MainComponent::ensureDebugWindow() {
  if (debugWindow_)
    return;

  juce::String root = juce::WebBrowserComponent::getResourceProviderRoot();

  DebugWindowCallbacks cbs;
  cbs.onSignalReady = [this]() {
    // Push cached state to the debug window so Timeline starts with data.
    double bpm = currentBpm_.load(std::memory_order_relaxed);
    if (bpm > 0.0) {
      juce::DynamicObject::Ptr tempoObj = new juce::DynamicObject();
      tempoObj->setProperty("bpm", bpm);
      tempoObj->setProperty("samplePosition", (juce::int64)0);
      tempoObj->setProperty("timeSigNumerator", 4);
      tempoObj->setProperty("timeSigDenominator", 4);
      broadcastMessage("setTempo", juce::var(tempoObj.get()));
    }
    // Push instrument map
    juce::String mapJson = masterList_.getChannelMapAsJson();
    broadcastMessage("setInstrumentMap", juce::JSON::fromString(mapJson));
  };
  cbs.onScanPlugins = [this]() {
    if (pluginScanner_.isScanning())
      return;
    pushLogMessage("<b>[Plugins]</b> Scanning for VST3 plugins "
                   "(incremental)...");
    pluginScanner_.scanIncrementalAsync(db_, [this]() {
      int count = pluginScanner_.getPluginCount();
      pushLogMessage("<b>[Plugins]</b> Scan complete: " +
                     juce::String(count) + " plugins found");
      juce::String json = pluginScanner_.getPluginListAsJson();
      broadcastMessage("setPluginList", juce::JSON::fromString(json));
    });
  };
  cbs.onRescanPlugins = [this]() {
    if (pluginScanner_.isScanning())
      return;
    pushLogMessage("<b>[Plugins]</b> Full rescan of VST3 plugins...");
    pluginScanner_.rescanAsync(db_, [this]() {
      int count = pluginScanner_.getPluginCount();
      pushLogMessage("<b>[Plugins]</b> Rescan complete: " +
                     juce::String(count) + " plugins found");
      juce::String json = pluginScanner_.getPluginListAsJson();
      broadcastMessage("setPluginList", juce::JSON::fromString(json));
    });
  };
  cbs.onRequestPluginsState = [this]() {
    safeCallAsync([this]() {
      if (pluginScanner_.getPluginCount() > 0) {
        juce::String json = pluginScanner_.getPluginListAsJson();
        juce::String call =
            "setPluginList('" + WebViewBridge::escapeForJS(json) + "')";
        pushToDebugWindow(call);
      }
    });
  };

  cbs.onForwardMessage = [this](const juce::String &type,
                                const juce::var &payload) {
    safeCallAsync(
        [this, type, payload]() { jsRouter_.handleMessage(type, payload); });
  };

  debugWindow_ = std::make_unique<DebugWindow>(
      [this](const juce::String &url) {
        return webViewBridge_.getResource(url);
      },
      std::move(cbs));
  debugWindow_->loadDebugPage(root);
  debugWindow_->setGeometrySaver([this]() { saveDebugWindowGeometry(); });

  if (db_.isOpen()) {
    auto dws = db_.loadWindowSettings("debug");
    if (dws.width > 0 && dws.height > 0) {
      debugWindow_->restoreGeometry(dws.x, dws.y, dws.width, dws.height,
                                    false);
    }
  }
}

MainComponent::MainComponent()
    : webViewBridge_(jsRouter_,
                     [this](std::function<void()> f) { safeCallAsync(f); }),
      libraryPatchPreviewHost_(mixer_.getFormatManager()),
      agentPatchPlayers_(mixer_.getFormatManager()) {
  startupLogFile_ =
      FiddleConfig::getAppDataDir().getChildFile("last-startup.log");
  startupLogFile_.replaceWithText("");
  // Chair buses appear as layers are added; watch their effect racks too,
  // and show the new chair strip. This runs with the mixer locked, so the
  // state is pushed later (once for a burst, such as loading a project).
  mixer_.onChairBusCreated = [this](GroupBus &bus) {
    setupGroupBusAudioCallbacks(bus);
    if (chairBusStatePending_) return;
    chairBusStatePending_ = true;
    safeCallAsync([this] {
      chairBusStatePending_ = false;
      pushGroupBusState();
    });
  };
  setupJsHandlers();
  webViewBridge_.setup();

  // Show the main WebView at full bounds immediately so the mixer UI appears
  // right away (with per-strip loading indicators) instead of a splash screen.
  addAndMakeVisible(webViewBridge_.getMainWebComponent());

  setSize(800, 600);

  // Kick off phased async initialization.
  safeCallAsync([this]() { initializeApp(); });

  // Initialize the bridge for UI testing on the main window using port 9223
  jsTestBridge_ = std::make_unique<JsTestBridge>(
      webViewBridge_.getMainWebComponent(), 9223);
  logStartupPhase("MainComponent ctor");
}

void MainComponent::initializeApp() {
  // Compile built-in and archived Dorico bridge maps in the background so they
  // never block opening the window or accepting Dorico on TCP port 5252.
  startBackgroundBridgeLoad();
  initLuaPlugins();
}

void MainComponent::startBackgroundInstrumentBrowserLoad(
    std::string cachedJson) {
  if (instrumentBrowserFuture_.valid() || instrumentBrowserLoaded_)
    return;
  auto cancel = startupBackgroundCancel_;
  auto promise =
      std::make_shared<std::promise<std::shared_ptr<InstrumentBrowserLoadResult>>>();
  instrumentBrowserFuture_ = promise->get_future().share();

  juce::Component::SafePointer<MainComponent> safeThis(this);
  startupBackgroundPool_.addJob(
      [cachedJson = std::move(cachedJson), cancel, promise, safeThis]() {
        const auto t0 = std::chrono::steady_clock::now();
        auto result = std::make_shared<InstrumentBrowserLoadResult>();
        if (cancel && cancel->load(std::memory_order_relaxed)) {
          result->cancelled = true;
          promise->set_value(std::move(result));
          return;
        }
        const std::string fingerprint =
            result->browser.computeSourceFingerprint();
        if (!fingerprint.empty() &&
            result->browser.loadFromCache(fingerprint, cachedJson)) {
          result->loaded = true;
          result->fromCache = true;
        } else if (!cancel || !cancel->load(std::memory_order_relaxed)) {
          if (result->browser.loadFromDorico()) {
            result->loaded = true;
            if (!fingerprint.empty())
              result->cacheToPersist =
                  result->browser.exportCacheJson(fingerprint);
          }
        }
        result->elapsedMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0)
                .count();
        promise->set_value(std::move(result));
        juce::MessageManager::callAsync([safeThis]() {
          if (safeThis != nullptr)
            safeThis->applyInstrumentBrowserResult();
        });
      });
}

void MainComponent::applyInstrumentBrowserResult() {
  if (instrumentBrowserLoaded_ || !instrumentBrowserFuture_.valid())
    return;
  const auto result = instrumentBrowserFuture_.get();
  if (!result || result->cancelled)
    return;
  instrumentBrowserLoaded_ = true;
  if (result->loaded) {
    instrumentBrowser_ = std::move(result->browser);
    if (!result->fromCache && !result->cacheToPersist.empty() && db_.isOpen())
      db_.saveSetting(kDoricoInstrumentsCacheKey, result->cacheToPersist);

    // Percussion maps play an unlisted instrument as one of the same sound.
    std::map<std::string, std::string> soundIds;
    for (const auto &instrument : instrumentBrowser_.getInstruments())
      soundIds[instrument.entityID.toStdString()] =
          instrument.musicXMLSoundID.toStdString();
    setPercussionSoundIds(std::move(soundIds));
    bool anyPercussionStrip = false;
    for (auto *strip : mixer_.getAllStrips()) {
      if (strip->percussionMap) {
        strip->rebuildAnnotatorChain();
        anyPercussionStrip = true;
      }
    }
    pushLogMessage(
        "<b>[Setup]</b> Loaded " +
        juce::String((int)instrumentBrowser_.getInstruments().size()) +
        " instruments from Dorico" +
        (result->fromCache ? " (cached)" : ""));
    logStartupPhase(juce::String("Background Dorico instruments ready (") +
                    (result->fromCache ? "cache hit, " : "XML parse, ") +
                    "worker " + juce::String(result->elapsedMs) + "ms)");

    if (webViewBridge_.isLoaded()) {
      broadcastMessage("setDoricoInstruments",
                       instrumentBrowser_.getInstrumentsAsVar());
      if (anyPercussionStrip)
        pushMixerState(false);
    }
    if (const auto found = toolWindows_.find("chairs");
        found != toolWindows_.end()) {
      pushChairState();
      found->second->sendMessage("setDoricoInstruments",
                                 instrumentBrowser_.getInstrumentsAsVar());
    }
  } else {
    pushLogMessage("<b>[Setup]</b> Could not load Dorico instruments", true);
    logStartupPhase("Background Dorico instruments unavailable");
  }
}

void MainComponent::ensureInstrumentBrowserLoaded() {
  if (instrumentBrowserLoaded_)
    return;
  if (instrumentBrowserFuture_.valid()) {
    instrumentBrowserFuture_.wait();
    applyInstrumentBrowserResult();
    return;
  }
  const std::string fingerprint = instrumentBrowser_.computeSourceFingerprint();
  bool loaded = false;
  bool fromCache = false;
  if (!fingerprint.empty() && db_.isOpen()) {
    loaded = instrumentBrowser_.loadFromCache(
        fingerprint, db_.loadSetting(kDoricoInstrumentsCacheKey));
    fromCache = loaded;
  }
  if (!loaded && instrumentBrowser_.loadFromDorico()) {
    loaded = true;
    if (!fingerprint.empty() && db_.isOpen()) {
      const auto exported = instrumentBrowser_.exportCacheJson(fingerprint);
      if (!exported.empty())
        db_.saveSetting(kDoricoInstrumentsCacheKey, exported);
    }
  }
  if (loaded) {
    std::map<std::string, std::string> soundIds;
    for (const auto &instrument : instrumentBrowser_.getInstruments())
      soundIds[instrument.entityID.toStdString()] =
          instrument.musicXMLSoundID.toStdString();
    setPercussionSoundIds(std::move(soundIds));
    for (auto *strip : mixer_.getAllStrips()) {
      if (strip->percussionMap)
        strip->rebuildAnnotatorChain();
    }
    logStartupPhase(juce::String("Dorico instruments loaded synchronously (") +
                    (fromCache ? "cache hit)" : "XML parse)"));
  }
  instrumentBrowserLoaded_ = true;
}

void MainComponent::startBackgroundExpressionMapScan() {
  if (expressionMapIndexLoaded_ || expressionMapScanFuture_.valid())
    return;
  juce::Array<juce::File> extraDirs;
  if (db_.isOpen()) {
    const auto saved = juce::JSON::parse(
        juce::String(db_.loadSetting("expression_map_source_dirs", "[]")));
    if (saved.isArray()) {
      for (const auto &item : *saved.getArray()) {
        const juce::File directory(item.toString());
        if (directory.isDirectory())
          extraDirs.add(directory);
      }
    }
  }
  auto cancel = startupBackgroundCancel_;
  auto *library = &xmapLibrary_;
  auto promise = std::make_shared<std::promise<void>>();
  expressionMapScanFuture_ = promise->get_future().share();
  juce::Component::SafePointer<MainComponent> safeThis(this);
  startupBackgroundPool_.addJob(
      [library, extraDirs, cancel, promise, safeThis]() {
        const auto t0 = std::chrono::steady_clock::now();
        library->scanDefaultDirectories(cancel.get());
        for (const auto &dir : extraDirs) {
          if (cancel && cancel->load(std::memory_order_relaxed))
            break;
          library->scanDirectory(dir, cancel.get());
        }
        const bool wasCancelled =
            cancel && cancel->load(std::memory_order_relaxed);
        promise->set_value();
        if (wasCancelled)
          return;
        const auto elapsedMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0)
                .count();
        const int count = library->size();
        juce::MessageManager::callAsync([safeThis, elapsedMs, count]() {
          if (safeThis != nullptr) {
            safeThis->expressionMapIndexLoaded_ = true;
            safeThis->logStartupPhase(
                "Background expression map scan complete (" +
                juce::String(count) + " maps, worker " +
                juce::String(elapsedMs) + "ms)");
          }
        });
      });
}

void MainComponent::ensureExpressionMapIndexLoaded() {
  if (expressionMapIndexLoaded_)
    return;
  if (expressionMapScanFuture_.valid()) {
    expressionMapScanFuture_.wait();
    expressionMapIndexLoaded_ = true;
    return;
  }
  xmapLibrary_.scanDefaultDirectories();
  scanPersistedExpressionMapSources();
  expressionMapIndexLoaded_ = true;
}

void MainComponent::initLuaPlugins() {
  // Scan bundled plugins (in app bundle next to executable)
  auto exeFile =
      juce::File::getSpecialLocation(juce::File::currentExecutableFile);
  auto bundledDir =
      exeFile.getParentDirectory().getChildFile("scripts").getChildFile(
          "plugins");
  if (bundledDir.isDirectory()) {
    luaCatalog_.scanDirectory(bundledDir.getFullPathName().toStdString());
  }
  // Scan user plugins directory
  luaCatalog_.scanDefaultDirectory();
  std::cerr << "[Init] Lua plugin system ready — "
            << luaCatalog_.plugins().size() << " plugins found" << std::endl;
  logStartupPhase("initLuaPlugins");
  safeCallAsync([this]() { initExpressionMapLibrary(); });
}

void MainComponent::initExpressionMapLibrary() {
  // Load Expression Map from .doricolib
  juce::File exeFile =
      juce::File::getSpecialLocation(juce::File::currentExecutableFile);
  juce::File doricolibFile =
      exeFile.getSiblingFile("Fiddle_Universal.doricolib");
  if (!doricolibFile.exists()) {
    doricolibFile = exeFile.getParentDirectory().getSiblingFile(
        "Resources/Fiddle_Universal.doricolib");
  }
  if (!doricolibFile.exists()) {
    juce::File projectRoot = exeFile;
    for (int i = 0; i < 10; ++i) {
      if (projectRoot.getChildFile("Source").isDirectory())
        break;
      projectRoot = projectRoot.getParentDirectory();
    }
    doricolibFile =
        projectRoot.getChildFile("resources/Fiddle_Universal.doricolib");
  }

  if (doricolibFile.exists()) {
    if (expressionMap.loadFromDoricolib(doricolibFile)) {
      pushLogMessage("<b>[ExpressionMap]</b> Loaded from " +
                     doricolibFile.getFileName());
      noteTracker.setExpressionMap(&expressionMap);
    } else {
      pushLogMessage("<b>[ExpressionMap]</b> Failed to parse " +
                         doricolibFile.getFileName(),
                     true);
    }
  } else {
    pushLogMessage("<b>[ExpressionMap]</b> Could not find "
                   "Fiddle_Universal.doricolib",
                   true);
  }
  // Wire metronome tracker unconditionally — prominence annotations
  // work even without an expression map.
  noteTracker.setMetronomeTracker(&metronomeTracker_);
  logStartupPhase("initExpressionMapLibrary");
  safeCallAsync([this]() { initMidiServer(); });
}

void MainComponent::initMidiServer() {
  // Set up note/MIDI callbacks, server, and start listening
  {
    mixer_.setTempoBpm(currentBpm_.load(std::memory_order_relaxed));

    // Wire metronome tempo tracker callback.
    // When the tracker detects a tempo change from the click track,
    // update the global BPM and broadcast to the UI.
    metronomeTracker_.onTempoChanged = [this](double bpm, int tsNum, int tsDen,
                                              uint64_t samplePos) {
      currentBpm_.store(bpm, std::memory_order_relaxed);
      mixer_.setTempoBpm(bpm);

      juce::DynamicObject::Ptr tempoObj = new juce::DynamicObject();
      tempoObj->setProperty("bpm", bpm);
      tempoObj->setProperty("timeSigNumerator", tsNum);
      tempoObj->setProperty("timeSigDenominator", tsDen);
      tempoObj->setProperty("samplePosition", (juce::int64)samplePos);
      tempoObj->setProperty("source", juce::String("metronome"));
      juce::var tempoVar(tempoObj.get());
      debugUiFeed_.push("setTempo", tempoVar);
    };

    auto noteToJson = [](const fiddle::Note &n) {
      juce::DynamicObject::Ptr obj = new juce::DynamicObject();
      obj->setProperty("id", (juce::int64)n.id());
      obj->setProperty("noteNumber", (int)n.note_number());
      obj->setProperty("channel", (int)n.channel());
      obj->setProperty("port", (int)n.port());
      obj->setProperty("startVelocity", (int)n.start_velocity());
      obj->setProperty("startSample", (juce::int64)n.start_sample());
      obj->setProperty("durationSamples", (juce::int64)n.duration_samples());

      // Compute end velocity for UI display:
      // VELOCITY mode (short notes) → same as start velocity
      // CC mode (sustained notes) → last CC1 value from automation
      int endVel = (int)n.start_velocity();
      if (n.dynamics_mode() == fiddle::Note::CC) {
        auto it = n.cc_automation().find(1); // CC1
        if (it != n.cc_automation().end() && it->second.points_size() > 0) {
          endVel = (int)it->second.points(it->second.points_size() - 1).value();
        }
      }
      obj->setProperty("endVelocity", endVel);

      juce::DynamicObject::Ptr dims = new juce::DynamicObject();
      for (auto const &it : n.notation_dimensions()) {
        dims->setProperty(juce::String(it.first), it.second);
      }
      obj->setProperty("dimensions", dims.get());

      juce::DynamicObject::Ptr techs = new juce::DynamicObject();
      for (auto const &it : n.notation_techniques()) {
        techs->setProperty(juce::String(it.first), juce::String(it.second));
      }
      obj->setProperty("techniques", techs.get());

      juce::DynamicObject::Ptr defaults = new juce::DynamicObject();
      for (auto const &it : n.notation_is_default()) {
        defaults->setProperty(juce::String(it.first), it.second);
      }
      obj->setProperty("notation_is_default", defaults.get());

      obj->setProperty("beatProminence", (int)n.beat_prominence());

      return juce::JSON::toString(juce::var(obj.get()), true);
    };

    auto midiEventToJson = [](const fiddle::MidiEvent &event,
                              uint64_t absoluteSamples, int oldCCVal) {
      juce::DynamicObject::Ptr obj = new juce::DynamicObject();
      obj->setProperty("type", (int)event.event_case());
      obj->setProperty("channel", (int)event.channel());
      obj->setProperty("port", (int)event.port());
      obj->setProperty("timestamp", (juce::int64)absoluteSamples);

      if (event.has_note_on()) {
        obj->setProperty("note", (int)event.note_on().note_number());
        obj->setProperty("velocity", (int)event.note_on().velocity());
      } else if (event.has_note_off()) {
        obj->setProperty("note", (int)event.note_off().note_number());
        obj->setProperty("velocity", (int)event.note_off().velocity());
      } else if (event.has_cc()) {
        obj->setProperty("cc", (int)event.cc().controller_number());
        obj->setProperty("value", (int)event.cc().controller_value());
        if (oldCCVal >= 0)
          obj->setProperty("oldValue", oldCCVal);
      } else if (event.has_program_change()) {
        obj->setProperty("program",
                         (int)event.program_change().program_number());
      } else if (event.has_other()) {
        obj->setProperty("description",
                         juce::String(event.other().description()));
      } else if (event.has_transport()) {
        obj->setProperty("transportType", (int)event.transport().type());
      }

      return juce::JSON::toString(juce::var(obj.get()));
    };

    noteTracker.uiLogger = [this](const juce::String &msg) {
      pushLogMessage(msg);
    };

    fiddle::NoteStreamTracker::Callbacks trackerCallbacks{
        [this, noteToJson](const fiddle::Note &n) {
           pushLogMessage("<b>[Tracker]</b> Note ON: " +
                          juce::String((juce::int64)n.id()) + " (Ch " +
                          juce::String((int)n.channel()) + ")");
           subnoteGenerator.onNoteStarted(n);
           scoreTestRecorder_.noteStarted(n);
           metronomeHealth_.onMusicalNote();

           double triggerTimeMs = getDelayedTriggerTimeMs();
           // Route through annotator-aware path.
           // n.port() from Dorico is 0-based (matches strip inputPort).
           // n.channel() from Dorico is 1-based; strip inputChannel is
           // 0-based, so subtract 1.

           // Routed now, or after the dynamic Dorico sends just after it
           // (pinned bridges); either way at this trigger time.
           noteStartSettler_.noteStarted(n, triggerTimeMs,
                                         juce::Time::getMillisecondCounterHiRes());

           juce::var noteVar = juce::JSON::fromString(noteToJson(n));
           juce::DynamicObject::Ptr obj = new juce::DynamicObject();
           obj->setProperty("noteData", noteVar);
           obj->setProperty("status", juce::String("started"));
           debugUiFeed_.push("updateNoteState", juce::var(obj.get()));
         },
         [this, noteToJson](const fiddle::Note &n) {
           pushLogMessage("<b>[Tracker]</b> Note OFF: " +
                          juce::String((juce::int64)n.id()));
           subnoteGenerator.onNoteEnded(n);
           scoreTestRecorder_.noteEnded(n);

           double triggerTimeMs = getDelayedTriggerTimeMs();
           // Route through annotator-aware path.

           int noteOffPort = (int)n.port();
           // Always route the note-off to the VST.
           // When transport is stopped (e.g. Dorico note audition),
           // getDelayedTriggerTimeMs() returns 0 so the note-off fires
           // immediately. The transport-stop panic (allNotesOff) handles
           // the started→stopped transition separately.
           {
             noteStartSettler_.noteEnding(n.id());
             fiddle::Note mutableNote(n);
             mixer_.routeAnnotatedNoteOff(noteOffPort, (int)n.channel() - 1,
                                          mutableNote, triggerTimeMs);
           }

           juce::var noteVar = juce::JSON::fromString(noteToJson(n));
           juce::DynamicObject::Ptr obj = new juce::DynamicObject();
           obj->setProperty("noteData", noteVar);
           obj->setProperty("status", juce::String("ended"));
           debugUiFeed_.push("updateNoteState", juce::var(obj.get()));
         },
         [this, noteToJson](const fiddle::Note &n) {
           juce::var noteVar = juce::JSON::fromString(noteToJson(n));
           juce::DynamicObject::Ptr obj = new juce::DynamicObject();
           obj->setProperty("noteData", noteVar);
           obj->setProperty("status", juce::String("updated"));
           debugUiFeed_.push("updateNoteState", juce::var(obj.get()));
         },
         [this, midiEventToJson](const fiddle::MidiEvent &event,
                                 uint64_t absoluteSamples, int oldCCVal) {
           noteStartSettler_.observe(event, absoluteSamples);
           scoreTestRecorder_.midiEvent(event, absoluteSamples, false);
           if (event.has_transport()) {
             if (event.transport().type() ==
                 fiddle::MidiEvent_TransportEvent_Type_STOP) {
               // Treat transport stop as a hard synchronization point. Reset
               // every hosted instrument independently of the tracker's note
               // set; missing Dorico NoteOffs must never leave voices sounding.
               noteStartSettler_.releaseAll();
               mixer_.allNotesOff();
             }
           }

           // Live tempo from FiddleNative's ProcessContext.
           if (event.has_tempo() && event.tempo().bpm() > 0.0) {
             double bpm = event.tempo().bpm();
             currentBpm_.store(bpm, std::memory_order_relaxed);
             fiddle::hostTransport().setTempo(
                 bpm, event.tempo().time_sig_numerator(),
                 event.tempo().time_sig_denominator());
             mixer_.setTempoBpm(bpm);
             std::cerr << "[Tempo] BPM=" << bpm
                       << " timeSig=" << event.tempo().time_sig_numerator()
                       << "/" << event.tempo().time_sig_denominator()
                       << std::endl;

             // Broadcast to the UI so the Timeline can align its beat grid.
             juce::DynamicObject::Ptr tempoObj = new juce::DynamicObject();
             tempoObj->setProperty("bpm", bpm);
             tempoObj->setProperty("timeSigNumerator",
                                   event.tempo().time_sig_numerator());
             tempoObj->setProperty("timeSigDenominator",
                                   event.tempo().time_sig_denominator());
             // absoluteSamples gives the exact sample position so the UI can
             // draw the marker at the correct x on the timeline.
             tempoObj->setProperty("samplePosition",
                                   (juce::int64)absoluteSamples);
             juce::var tempoVar(tempoObj.get());
             debugUiFeed_.push("setTempo", tempoVar);
           }

           juce::var eventVar = juce::JSON::fromString(
               midiEventToJson(event, absoluteSamples, oldCCVal));
           debugUiFeed_.push("pushMidiEvent", eventVar);
         }};
    // Bridge commands never reach instruments, but stay visible to debugging.
    trackerCallbacks.onBridgeCommand = [this, midiEventToJson](const fiddle::MidiEvent &event,
                                                               uint64_t absoluteSamples) {
      scoreTestRecorder_.midiEvent(event, absoluteSamples, true);
      juce::var eventVar = juce::JSON::fromString(midiEventToJson(event, absoluteSamples, -1));
      if (auto *object = eventVar.getDynamicObject()) object->setProperty("bridgeCommand", true);
      debugUiFeed_.push("pushMidiEvent", eventVar);
    };
    trackerCallbacks.onBridgeStatusChanged = [this] {
      safeCallAsync([this] { pushBridgeMapState(); });
    };
    noteTracker.setCallbacks(std::move(trackerCallbacks));

    subnoteGenerator.setCallbacks(
        {[this](const fiddle::Subnote &s) {
           pushSubnoteToWebView(s);
           {
             juce::DynamicObject::Ptr nd = new juce::DynamicObject();
             nd->setProperty("id", (juce::int64)s.id());
             juce::DynamicObject::Ptr obj = new juce::DynamicObject();
             obj->setProperty("noteData", juce::var(nd.get()));
             obj->setProperty("status", juce::String("subnote"));
             debugUiFeed_.push("updateNoteState", juce::var(obj.get()));
           }
         },
         [this, noteToJson](const fiddle::Note &n) {
           pushLogMessage("<b>[Watchdog]</b> Note Timed Out: " +
                          juce::String((juce::int64)n.id()));
           juce::var noteVar = juce::JSON::fromString(noteToJson(n));
           juce::DynamicObject::Ptr obj = new juce::DynamicObject();
           obj->setProperty("noteData", noteVar);
           obj->setProperty("status", juce::String("ended"));
           debugUiFeed_.push("updateNoteState", juce::var(obj.get()));
         }});

    server = std::make_unique<fiddle::MidiTcpServer>();
    server->onMessageReceived([this](const fiddle::MidiEvent &event) {
      if (event.has_audio_diagnostics()) {
        const auto receivedMs = juce::Time::getMillisecondCounterHiRes();
        noteTracker.setHostSampleRate(event.audio_diagnostics().sample_rate());
        if (event.audio_diagnostics().sample_rate() > 0)
          hostSampleRate_.store(event.audio_diagnostics().sample_rate(),
                                std::memory_order_relaxed);
        noteStartSettler_.setHostSampleRate(event.audio_diagnostics().sample_rate());
        scoreTestRecorder_.setSampleRate(event.audio_diagnostics().sample_rate());
        metronomeTracker_.setSampleRate(event.audio_diagnostics().sample_rate());
        safeCallAsync([this, data = event.audio_diagnostics(), receivedMs] {
          returnDiagnostics_ = data;
          returnDiagnosticsReceivedMs_ = receivedMs;
        });
        return; // Telemetry is not MIDI, performance activity, or project state.
      }
      if (isPluginPerformanceActivity(event)) {
        lastPluginPerformanceActivityMs_.store(
            juce::Time::getMillisecondCounter(), std::memory_order_release);
        if (auto *renderAhead =
                renderAheadForMidi_.load(std::memory_order_acquire))
          renderAhead->notePerformanceActivity();
      }

      // ── Transport State Machine ───────────────────────────────────
      if (event.has_transport()) {
        if (event.transport().type() ==
            fiddle::MidiEvent_TransportEvent_Type_START) {
          bool expected = false;
          if (!isTransportStarted_.compare_exchange_strong(expected, true)) {
            return; // Already started, ignore redundant event
          }
          metronomeHealth_.onTransportStart(
              juce::Time::getMillisecondCounterHiRes());
          if (auto *renderAhead =
                  renderAheadForMidi_.load(std::memory_order_acquire))
            renderAhead->setTransportActive(true);
          const auto startMs = getDelayedTriggerTimeMs();
          {
            // Hosted plug-ins follow Dorico's position (docs/host-transport.md).
            // START carries Dorico's rate; an older FiddleNative leaves it
            // out, and diagnostics may not have reported it yet.
            auto rate = event.transport().has_sample_rate()
                            ? event.transport().sample_rate()
                            : hostSampleRate_.load(std::memory_order_relaxed);
            if (rate > 0.0)
              metronomeTracker_.setSampleRate(rate);
            if (rate <= 0.0) rate = mixer_.sampleRate();
            const auto startSeconds =
                rate > 0.0 ? double(event.host_sample_position()) / rate : 0.0;
            auto *renderAhead = renderAheadForMidi_.load(std::memory_order_acquire);
            fiddle::hostTransport().start(startMs, startSeconds,
                                          renderAhead ? renderAhead->frameAt(startMs)
                                                      : fiddle::StreamFrame{});
            pushLogMessage("<b>[Transport]</b> Dorico started at " +
                           juce::String(startSeconds, 3) + " s");
          }
          mixer_.transportStarted(startMs);
          const auto printStartMs = delayedOutputPresentationTimeMs();
          safeCallAsync([this, printStartMs] {
            if (renderAhead_ && renderAhead_->beginMixPrintAt(printStartMs))
              pushMixPrintState();
          });
        } else if (event.transport().type() ==
                   fiddle::MidiEvent_TransportEvent_Type_STOP) {
          bool expected = true;
          if (!isTransportStarted_.compare_exchange_strong(expected, false)) {
            return; // Already stopped, ignore redundant event
          }
          if (metronomeHealth_.onTransportStop(
                  juce::Time::getMillisecondCounterHiRes(),
                  currentBpm_.load(std::memory_order_relaxed))) {
            safeCallAsync([this] { pushMetronomeStatus(); });
          }
          if (auto *renderAhead =
                  renderAheadForMidi_.load(std::memory_order_acquire))
            renderAhead->setTransportActive(false);
          {
            const auto stopMs = delayedTriggerTimeNowMs();
            auto *renderAhead = renderAheadForMidi_.load(std::memory_order_acquire);
            fiddle::hostTransport().stop(stopMs, renderAhead ? renderAhead->frameAt(stopMs)
                                                             : fiddle::StreamFrame{});
          }
          const auto printStopMs = delayedOutputPresentationTimeMs();
          safeCallAsync([this, printStopMs] {
            if (renderAhead_ && renderAhead_->endMixPrintAt(printStopMs))
              pushMixPrintState();
          });
        }
      }

      // Force a log to the UI so we can see the flow
      pushLogMessage("<b>[Server]</b> Received Event Case: " +
                     juce::String((int)event.event_case()) +
                     " Ch: " + juce::String(event.channel()));

      // ── Metronome interception ────────────────────────────────────
      // The reserved metronome channel is port 0, channel 0 (0-based).
      // In the protobuf, channel is 1-based, so channel()==1 is ch 0.
      bool isMetronomeChannel = ((int)event.port() == kMetronomePort &&
                                 (int)event.channel() == kMetronomeChannel + 1);

      // ── Reset metronome tracker on transport stop ──────────────────
      // Transport events arrive on channel 0 (default), not on the
      // metronome channel, so this must be checked before the
      // channel-specific block.
      if (event.has_transport() &&
          event.transport().type() ==
              fiddle::MidiEvent_TransportEvent_Type_STOP) {
        metronomeTracker_.reset();
      }

      if (isMetronomeChannel) {
        // Feed note-on events to the tempo tracker
        if (event.has_note_on() && event.note_on().velocity() > 0) {
          uint64_t samplePos = event.has_host_sample_position()
                                   ? event.host_sample_position()
                                   : event.timestamp_samples();
          int noteNum = (int)event.note_on().note_number();
          metronomeTracker_.onBeat(noteNum, samplePos);
          if (metronomeHealth_.onBeat()) {
            safeCallAsync([this] { pushMetronomeStatus(); });
          }

          // Broadcast each beat position to the UI so the Timeline
          // can use actual beat positions for its grid.
          bool isDownbeat = (noteNum == metronomeTracker_.downbeatNote);
          juce::DynamicObject::Ptr beatObj = new juce::DynamicObject();
          beatObj->setProperty("samplePosition", (juce::int64)samplePos);
          beatObj->setProperty("isDownbeat", isDownbeat);
          beatObj->setProperty("noteNumber", noteNum);
          beatObj->setProperty("velocity", (int)event.note_on().velocity());
          juce::var beatVar(beatObj.get());
          debugUiFeed_.push("metronomeBeat", beatVar);
        }

        // Still push to WebView so click notes are visible in Timeline,
        // but do NOT route through noteTracker or mixer.
        pushEventToWebView(event);
        return; // Skip normal processing
      }

      noteTracker.processEvent(event);
      pushEventToWebView(event);

      // Record raw incoming MIDI for capture/comparison
      {
        double nowMs = juce::Time::getMillisecondCounterHiRes();
        int port = (int)event.port();
        int ch0 = (int)event.channel() - 1; // 0-based for strip matching
        if (event.has_note_on()) {
          mixer_.recordIncomingMidi(port, ch0, CapturedMidiEvent::NoteOn,
                                    (int)event.note_on().note_number(),
                                    (int)event.note_on().velocity(), nowMs);
        } else if (event.has_note_off()) {
          mixer_.recordIncomingMidi(port, ch0, CapturedMidiEvent::NoteOff,
                                    (int)event.note_off().note_number(),
                                    (int)event.note_off().velocity(), nowMs);
        } else if (event.has_cc()) {
          mixer_.recordIncomingMidi(port, ch0, CapturedMidiEvent::CC,
                                    (int)event.cc().controller_number(),
                                    (int)event.cc().controller_value(), nowMs);
        } else if (event.has_program_change()) {
          mixer_.recordIncomingMidi(
              port, ch0, CapturedMidiEvent::ProgramChange,
              (int)event.program_change().program_number(), 0, nowMs);
        }
      }

      // Forward CC events to VST plugins
      if (event.has_cc()) {
        int ch = event.channel();
        // event.port() from Dorico is 0-based (matches strip inputPort
        // directly). event.channel() from Dorico is 1-based; subtract 1 for
        // strip inputChannel.
        int port = (int)event.port();
        int ccNum = event.cc().controller_number();
        int ccVal = event.cc().controller_value();

        // CC 120 (All Sound Off) or CC 123 (All Notes Off) → panic matching
        // strips
        if (ccNum == 120 || ccNum == 123) {
          mixer_.panicStrips(port, ch - 1);
          // Do NOT update transport state here! Dorico sends CC 123
          // continually during playback as an emergency off, not just on
          // transport stop. If we stop transport here, it causes the delay
          // buffer to bypass and cuts off notes randomly, resulting in tremolo.
          std::cerr << "[MainComponent] Panic: CC " << ccNum
                    << " → panicStrips on port " << port << " ch " << ch - 1
                    << std::endl;
        } else if (!noteTracker.consumesBridgeCC(port, ch, ccNum)) {
          // Route CC through annotator-aware path.
          // ch from Dorico is 1-based; JUCE controllerEvent also uses 1-16.
          juce::MidiMessage ccMsg =
              juce::MidiMessage::controllerEvent(ch, ccNum, ccVal);
          double triggerTimeMs = getDelayedTriggerTimeMs();
          mixer_.routeAnnotatedCC(port, ch - 1, event, ccMsg, triggerTimeMs);
        }

        // ch is 1-based from protobuf — log it directly (no +1 needed)
        juce::String logMsg = "<b>[CC]</b> Ch " + juce::String(ch) + " CC" +
                              juce::String(ccNum) + " = " + juce::String(ccVal);
        auto *dim = expressionMap.getDimensionForCC(ccNum);
        if (dim) {
          logMsg += " (" + dim->name;
          auto techIt = dim->techniques.find(ccVal);
          if (techIt != dim->techniques.end())
            logMsg += ": " + techIt->second;
          else
            logMsg += ": unknown value";
          logMsg += ")";
        }
        pushLogMessage(logMsg);
      }

      // Pitch bend (microtonal playback, bend/gliss lines) and pressure reach
      // instruments through the annotator path, which may rescale bend.
      if ((event.has_pitch_bend() || event.has_channel_pressure() || event.has_aftertouch())
          && event.channel() >= 1 && event.channel() <= 16) {
        const int ch = (int)event.channel();
        juce::MidiMessage msg;
        if (event.has_pitch_bend())
          msg = juce::MidiMessage::pitchWheel(ch, juce::jlimit(0, 16383, (int)event.pitch_bend().value()));
        else if (event.has_channel_pressure())
          msg = juce::MidiMessage::channelPressureChange(ch, juce::jlimit(0, 127, (int)event.channel_pressure().value()));
        else
          msg = juce::MidiMessage::aftertouchChange(ch, juce::jlimit(0, 127, (int)event.aftertouch().note_number()),
                                                    juce::jlimit(0, 127, (int)event.aftertouch().value()));
        mixer_.routeAnnotatedCC((int)event.port(), ch - 1, event, msg, getDelayedTriggerTimeMs());
      }

      // Track program changes → instrument names for the UI
      if (event.has_program_change()) {
        int channel = event.channel();
        int program = event.program_change().program_number();
        std::string name =
            instrumentMapper_.handleProgramChange(channel, program);
        if (!name.empty()) {
          juce::DynamicObject::Ptr ci = new juce::DynamicObject();
          ci->setProperty("channel", channel);
          ci->setProperty("name", juce::String(name));
          safeCallAsync([this, ci]() {
            broadcastMessage("setChannelInstrument", juce::var(ci.get()));
          });
        }
      }

      // Dynamic Server Load Command (from VST Host)
      if (event.has_load_config()) {
        const auto legacyBranchName = event.load_config().config_path();
        const auto branchId = event.load_config().branch_id();
        const auto versionId = event.load_config().version_id();
        const auto projectId = event.load_config().project_id();
        safeCallAsync([this, legacyBranchName, branchId, versionId, projectId]() {
          if (bridgeMapCommands_) bridgeMapCommands_->invalidateVerification();
          pushLogMessage("<b>[Host]</b> Dorico project connected");
          restoreDoricoProject(legacyBranchName, branchId, versionId, projectId);
        });
      }

      if (event.has_save_config_request()) {
        const auto requestId = event.save_config_request().request_id();
        safeCallAsync(
            [this, requestId]() { handleDoricoSaveRequest(requestId); });
      }

      // Restore full state from Dorico (setStateInformation)
      if (event.has_restore_state()) {
        auto configName = juce::String(event.restore_state().config_name());
        auto &blobData = event.restore_state().state_blob();

        safeCallAsync([this, configName, blobData]() {
          auto restored =
              StateManager::deserializeBlob(blobData.data(), blobData.size());
          if (!restored) {
            pushLogMessage("<span style=\"color: red;\"><b>[Restore]</b> "
                           "Failed to deserialize state blob</span>");
            return;
          }
          BridgeMapProject checkedBridges;
          juce::String bridgeError;
          if (!BridgeMapProject::parse(juce::String(restored->projectSettings.bridgeMapsJson), checkedBridges, bridgeError)) {
            pushLogMessage("Bridge restore rejected: " + bridgeError, true);
            return;
          }

          pushLogMessage("<b>[Restore]</b> Restoring state from Dorico: '" +
                         configName + "' (" +
                         juce::String(restored->strips.size()) + " strips)");

          // Commit imported state to current branch
          // (strip-level data is committed below via saveAllStripsToDB)

          // Clear and rebuild mixer from blob
          mixer_.clear();
          if (mixer_.onBridgeMapsChanged)
            mixer_.onBridgeMapsChanged(restored->projectSettings.bridgeMapsJson);
          mixer_.setProjectSettings(restored->projectSettings);
          undoManager_.clear();

          for (auto &rs : restored->strips) {
            juce::String newId = mixer_.addStrip();
            if (auto *strip = mixer_.getStrip(newId)) {
              strip->id = rs.id;
              strip->library = rs.library;
              strip->family = rs.family;
              strip->isSolo = rs.isSolo;
              strip->setActive(rs.active);
              strip->setMuted(rs.muted);
              strip->setSoloed(rs.soloed);
              strip->setInputAssignment(rs.inputPort, rs.inputChannel);
              strip->setPluginMidiChannel(rs.pluginMidiChannel);
              strip->pluginUid = rs.pluginUid;
              strip->setGainDb(rs.gainDb);
              setupStripPluginSlot(*strip);

              // Restore expression map
              if (!rs.expressionMapEntityID.empty()) {
                if (rs.expressionMapSourceXml.isEmpty())
                  ensureExpressionMapIndexLoaded();
                auto xmapData = xmapLibrary_.loadPersisted(
                    rs.expressionMapEntityID, rs.expressionMapSourceXml);
                if (xmapData)
                  strip->setExpressionMapAssignment(
                      {std::move(xmapData), rs.expressionMapPath,
                       rs.expressionMapSourceXml});
              }

              restoreStripPlugin(*strip, rs.pluginUid, rs.pluginState);
              restoreStripAudio(*strip, rs.audioInsertState, false);

              // Restore Lua plugins, from their saved copies when the blob has them
              for (std::size_t i = 0; i < rs.luaPluginFileNames.size(); ++i) {
                const auto &fileName = rs.luaPluginFileNames[i];
                auto plugin = restoreLuaPlugin(
                    fileName, savedLuaSource(rs.luaPluginSources, rs.luaPluginFileNames, i),
                    luaCatalog_.resolvePluginPath(fileName),
                    savedLuaSource(rs.luaPluginStates, rs.luaPluginFileNames, i));
                if (!plugin->isLoaded())
                  pushLogMessage("<b>[Restore]</b> Lua processor '" +
                                     juce::String(fileName) +
                                     "' is unavailable and remains unloaded.",
                                 true);
                strip->addLuaPlugin(std::move(plugin));
              }
            }
          }

          restoreMasterAudio(*restored);

          saveAllStripsToDB();
          pushMixerState(false);
          mixer_.syncStripsToInstruments(masterList_);
          pushMixerState(false);
          scheduleStateRebuild();

          pushLogMessage("<b>[Restore]</b> State restored successfully");
        });
      }

      lastSampleTime = event.timestamp_samples();
      lastSystemTime = juce::Time::getMillisecondCounter();
    });

    server->onConnectionChanged([this](bool connected, juce::String host) {
      safeCallAsync([this, connected, host]() {
        returnDiagnosticsReceivedMs_ = 0;
        returnDiagnostics_.Clear();
        doricoConnected_ = connected;
        if (!connected) {
          pendingDoricoProject_.reset();
          unresolvedProject_.reset();
          preReassignmentRequest_.reset();
          activeDoricoProjectId_.clear();
          activeDoricoSessionId_.reset();
          activeProjectProvisional_ = false;
          provisionalLogActivationSeq_ = 0;
          lastHandledRealSaveSeq_ = 0;
          setRestoreReport({});
          projectTemplate_.reset();
          broadcastTemplateDirty();
          pushDoricoProjects();
        }
        broadcastMessage("setConnectionState", connected);
        if (connected) {
          pushConfigStatus();
          pushLogMessage("<span style=\"color: #03dac6\">[Connected: " + host +
                         "]</span>");
        } else {
          // A lost endpoint cannot send its final transport or NoteOff events.
          // Fail safe to silence and clear all transient performance state.
          isTransportStarted_.store(false, std::memory_order_release);
          {
            const auto stopMs = delayedTriggerTimeNowMs();
            fiddle::hostTransport().stop(stopMs, renderAhead_ ? renderAhead_->frameAt(stopMs)
                                                              : fiddle::StreamFrame{});
          }
          hostSampleRate_.store(0.0, std::memory_order_relaxed); // may reconnect at another rate
          if (renderAhead_) {
            renderAhead_->setTransportActive(false);
            renderAhead_->setAuditionNotesActive(false);
          }
          noteStartSettler_.releaseAll();
          noteTracker.resetForTransportStop();
          mixer_.allNotesOff();
          metronomeTracker_.reset();
          if (metronomeHealth_.reset())
            pushMetronomeStatus();
          if (renderAhead_ && renderAhead_->mixPrintIsArmed()) {
            renderAhead_->stopMixPrint();
            pushMixPrintState("Dorico disconnected while the print was armed");
          }
          pushLogMessage(
              "<span style=\"color: #cf6679\">[Disconnected]</span>");
        }
      });
    });

    server->onAdditionalConnectionAttempt([this](juce::String host) {
      safeCallAsync([this, host]() {
        const juce::String message =
            "More than one Fiddle plug-in tried to connect. Fiddle supports "
            "one connection at a time. Either a second Dorico project is "
            "open (close it; when the first one closes, the second takes "
            "over Fiddle), or the playback template doesn't provide enough "
            "matching chairs, so Dorico loaded another Fiddle instance: check "
            "Chair Manager, then reinstall and reapply the playback template.";
        connectionWarning_ = message;
        broadcastMessage("setConnectionWarning", message);
        pushLogMessage("<span style=\"color: #fbbf24\"><b>[Additional "
                       "connection rejected: " +
                           host + "]</b> " + message + "</span>",
                       true);
      });
    });

    server->onRawActivity([this](juce::String msg) {
      safeCallAsync(
          [this, msg]() { pushLogMessage("<small>" + msg + "</small>"); });
    });

    server->startThread();

    startTimer(20); // 20ms tick for subnotes
  }
  logStartupPhase("initMidiServer (TCP port 5252 listening)");
  safeCallAsync([this]() { initAudioDevice(); });
}

void MainComponent::initAudioDevice() {
  // Initialize audio device for driving VST3 plugins
  {
    renderAhead_ = std::make_unique<RenderAheadEngine>(mixer_, audioDiagnostics_,
        juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory)
            .getChildFile("Caches/Fiddle/fiddle_audio_v2.mmap"));
    renderAheadForMidi_.store(renderAhead_.get(), std::memory_order_release);
    AudioDeviceSettings::Controls settingsControls;
    settingsControls.getPlaybackDelayMs =
        [this] { return mixer_.getPlaybackDelayMs(); };
    settingsControls.setPlaybackDelayMs =
        [this](int milliseconds) { changePlaybackDelay(milliseconds); };
    settingsControls.beginPlaybackDelayGesture =
        [this] { undoManager_.beginGesture(); };
    settingsControls.endPlaybackDelayGesture =
        [this] { undoManager_.endGesture(); };
    settingsControls.getRequestedRenderWorkers =
        [this] { return mixer_.requestedRenderWorkerCount(); };
    settingsControls.getActiveRenderWorkers =
        [this] { return mixer_.renderWorkerCount(); };
    settingsControls.getMaximumRenderWorkers =
        [] { return MixerModel::maximumRenderWorkerCount(); };
    settingsControls.canChangeRenderWorkers =
        [this] { return canChangeRenderWorkerCount(); };
    settingsControls.setRenderWorkers =
        [this](int count) { changeRenderWorkerCount(count); };
    settingsControls.getDoricoPlayback = [this] {
      const auto settings = mixer_.projectSettings();
      return DoricoPlaybackSettings{settings.doricoDurationPercents, settings.doricoSwitchLeadTicks,
                                    settings.doricoDynamics};
    };
    settingsControls.setDoricoPlayback =
        [this](const DoricoPlaybackSettings &dorico) { changeDoricoPlayback(dorico); };
    settingsControls.getReturnWindowsAfterRestart = [this] {
      return db_.loadSetting(kReturnWindowsAfterRestartSetting, "1") == "1";
    };
    settingsControls.setReturnWindowsAfterRestart = [this](bool on) {
      db_.saveSetting(kReturnWindowsAfterRestartSetting, on ? "1" : "0");
    };
    audioSettings_ = std::make_unique<AudioDeviceSettings>(
        deviceManager,
        FiddleConfig::getAppDataDir().getChildFile("audio-device.xml"),
        std::move(settingsControls));
    juce::String err = audioSettings_->initialise();
    if (err.isNotEmpty()) {
      std::cerr << "[Audio] Failed to initialize device manager: " << err
                << std::endl;
    }
    // Also register after an initial device failure so Settings can recover.
    deviceManager.addAudioCallback(this);
  }
  logStartupPhase("initAudioDevice");
  safeCallAsync([this]() { initDatabase(); });
}

void MainComponent::initDatabase() {
  // Open SQLite database
  auto dbFile = FiddleConfig::getAppDataDir().getChildFile("fiddle.db");
  db_.open(dbFile);
  // Load Dorico instruments in the background right away (fast SQLite cache
  // hit when Dorico XML files are unchanged, XML parse off-thread otherwise).
  startBackgroundInstrumentBrowserLoad(
      db_.loadSetting(kDoricoInstrumentsCacheKey));
  mixer_.setRenderWorkerCount(juce::String(db_.loadSetting("audio_render_workers", "1")).getIntValue());
  // Settings > Windows: without it, save and keep window positions as usual
  // even after a Restart Fiddle relaunch.
  if (db_.loadSetting(kReturnWindowsAfterRestartSetting, "1") != "1")
    LaunchWindowPlacement::instance().settle();
  migrateLegacyLibraryPatches();
  migrateLibraryMaps();
  // Index Dorico's on-disk .doricolib expression maps off the message thread
  // (modern maps already live in SQLite; disk index is only needed for manual
  // disk browsing and legacy fallback).
  if (!expressionMapIndexLoaded_)
    startBackgroundExpressionMapScan();
  if (auto *repository = db_.getLibraryRoutingRepository())
    catalogMapSnapshot_ = mapDefinitions(repository->listMaps());

  // Create the VersionStore backed by the database's SqliteVersionStorage.
  // This must happen immediately after db_.open() so that all downstream
  // code (pushDagHistory, pushBranches, stateManager) can use it.
  if (auto *storage = db_.getVersionStorage()) {
    // Reclaim unreferenced version objects without running a synchronous
    // full-file VACUUM on the message thread during startup.
    const auto garbageCollection =
        storage->garbageCollectUnreferencedObjects(false);
    if (!garbageCollection.succeeded()) {
      std::cerr << "[MainComponent] Version-object garbage collection failed: "
                << garbageCollection.error << std::endl;
    } else if (garbageCollection.fiddleStatesRemoved > 0 ||
               garbageCollection.stripBlobsRemoved > 0) {
      std::cerr << "[MainComponent] Version-object garbage collection removed "
                << garbageCollection.fiddleStatesRemoved << " states and "
                << garbageCollection.stripBlobsRemoved << " strip blobs"
                << std::endl;
    }

    versionStore_ = std::make_unique<versioning::VersionStore>(*storage);

    auto allBranches = versionStore_->getStorage().listBranches();
    // On first run, the branches table is empty — seed with an empty root.
    if (allBranches.empty()) {
      versionStore_->initializeEmpty();
      allBranches = versionStore_->getStorage().listBranches();
      std::cerr << "[MainComponent] VersionStore seeded with empty root"
                << std::endl;
    } else {
      std::cerr << "[MainComponent] VersionStore loaded ("
                << allBranches.size() << " branches)" << std::endl;
    }

    // Cache each branch's head Version once so dedup + orphan checks avoid
    // repeated SQLite queries on every startup.
    std::map<versioning::VersionId, std::optional<versioning::Version>>
        headVersions;
    auto headVersionOf = [&](const versioning::VersionId &headId)
        -> const std::optional<versioning::Version> & {
      auto [it, inserted] = headVersions.emplace(headId, std::nullopt);
      if (inserted)
        it->second = versionStore_->getStorage().getVersion(headId);
      return it->second;
    };

    // ── Dedup guard: remove stale duplicate-named branches ───────────────
    std::set<versioning::BranchId> removedBranches;
    {
      std::map<std::string, std::tuple<versioning::BranchId,
                                       versioning::VersionId, std::string>>
          bestByName;

      for (const auto &[bid, name, headId] : allBranches) {
        std::string headCreatedAt;
        if (const auto &ver = headVersionOf(headId))
          headCreatedAt = ver->createdAt;

        auto it = bestByName.find(name);
        if (it == bestByName.end()) {
          bestByName[name] = {bid, headId, headCreatedAt};
        } else {
          const std::string &existingTs = std::get<2>(it->second);
          if (headCreatedAt > existingTs) {
            const auto staleId = std::get<0>(it->second);
            std::cerr << "[MainComponent] Dedup: removing stale branch '"
                      << name << "' id=" << staleId << std::endl;
            versionStore_->deleteBranch(staleId);
            removedBranches.insert(staleId);
            it->second = {bid, headId, headCreatedAt};
          } else {
            std::cerr << "[MainComponent] Dedup: removing stale branch '"
                      << name << "' id=" << bid << std::endl;
            versionStore_->deleteBranch(bid);
            removedBranches.insert(bid);
          }
        }
      }
    }

    // ── Orphan guard: remove branches whose head version is claimed by a
    // different branch.
    for (const auto &[bid, name, headId] : allBranches) {
      if (removedBranches.count(bid) > 0)
        continue;
      const auto &ver = headVersionOf(headId);
      if (ver && !ver->branchId.empty() && ver->branchId != bid) {
        std::cerr << "[MainComponent] Orphan branch '" << name
                  << "' (id=" << bid << "): head version belongs to branch "
                  << ver->branchId << " — removing record only." << std::endl;
        versionStore_->getStorage().deleteBranch(bid);
        removedBranches.insert(bid);
      }
    }

    // Wire the version store into the state manager so it embeds ancestor
    // hashes in the Dorico blob.
    stateManager_.setVersionStore(versionStore_.get());
    stateManager_.setRoutingRepository(db_.getLibraryRoutingRepository());

    // Restore the last active branch/version persisted in SQLite so the
    // version identity matches the session DB's strips & layers across
    // restarts (avoiding a full 48-plugin reload when Dorico reconnects to the
    // same project). Fall back to the first remaining branch ("Main").
    std::vector<
        std::tuple<versioning::BranchId, std::string, versioning::VersionId>>
        remainingBranches;
    remainingBranches.reserve(allBranches.size());
    for (const auto &entry : allBranches) {
      if (removedBranches.count(std::get<0>(entry)) == 0)
        remainingBranches.push_back(entry);
    }
    const auto startupIdentity = resolveStartupVersionIdentity(
        remainingBranches, db_.loadSetting(kLastBranchIdSetting),
        db_.loadSetting(kLastVersionIdSetting),
        [this](const versioning::VersionId &id) {
          return versionStore_->getVersion(id).has_value();
        });
    if (!startupIdentity.branchId.empty()) {
      currentBranchId_ = startupIdentity.branchId;
      stateManager_.setCurrentBranchId(currentBranchId_);
      currentVersionId_ = startupIdentity.versionId;
      isDetached_ = startupIdentity.detached;
    }
  } else {
    std::cerr << "[MainComponent] WARNING: VersionStore not available — "
                 "DAG history will be disabled"
              << std::endl;
  }

  // Only instantiate the Debug window WKWebView at startup if it was left open.
  {
    auto dws = db_.loadWindowSettings("debug");
    std::cerr << "[DebugWindow] Loaded settings: visible="
              << (dws.visible ? "true" : "false") << std::endl;
    if (dws.visible) {
      ensureDebugWindow();
      if (dws.width > 0 && dws.height > 0) {
        debugWindow_->restoreGeometry(dws.x, dws.y, dws.width, dws.height,
                                      true);
        LaunchWindowPlacement::instance().remember(*debugWindow_,
                                                   debugWindow_->getBounds());
      } else {
        debugWindow_->setVisible(true);
      }
    }
  }

  // Restore history window if it was previously visible.
  // Deferred to the message loop so the main WebView is fully initialised.
  {
    auto hws = db_.loadWindowSettings("history");
    if (hws.visible) {
      safeCallAsync([this]() {
        showHistoryWindow();
        std::cerr << "[HistoryWindow] Restored from saved settings"
                  << std::endl;
      });
    }
  }

  // Restore library manager window if it was previously visible.
  {
    auto lws = db_.loadWindowSettings("library");
    if (lws.visible) {
      safeCallAsync([this, lws]() {
        if (!libraryManagerWindow_) {
          libraryManagerWindow_ = std::make_unique<LibraryManagerWindow>(
              webViewBridge_.createWebOptions());
          libraryManagerWindowLoaded_ = false;
          juce::String root =
              juce::WebBrowserComponent::getResourceProviderRoot();
          libraryManagerWindow_->getWebView().goToURL(
              root + "index.html?view=library");
          libraryManagerWindow_->setGeometrySaver(
              [this]() { saveLibraryManagerWindowGeometry(); });
          if (lws.width > 0 && lws.height > 0) {
            libraryManagerWindow_->restoreGeometry(lws.x, lws.y, lws.width,
                                                   lws.height, true);
            LaunchWindowPlacement::instance().remember(
                *libraryManagerWindow_, libraryManagerWindow_->getBounds());
          } else {
            libraryManagerWindow_->setVisible(true);
          }
          std::cerr << "[LibraryManager] Restored from saved settings"
                    << std::endl;
        }
      });
    }
  }

  // Now that the DB is open, restore main window geometry.
  {
    auto bounds = restoreMainWindowGeometry();
    if (auto *topLevel = getTopLevelComponent()) {
      topLevel->setBounds(bounds);
      // Remember the saved place, not the placeholder the window opened at
      // before the database was ready.
      LaunchWindowPlacement::instance().remember(*topLevel, bounds);
    }
  }

  // Load ensemble from DB (with one-time migration from legacy JSON).
  if (masterList_.loadFromDB(db_)) {
    // Load stable channel assignments (first run: assigns sequentially)
    masterList_.reconcileAssignments(db_);
    pushLogMessage("<b>[Setup]</b> Loaded " + juce::String(masterList_.size()) +
                   " saved instruments");
  }

  // Initialize shadow state manager (creates shared memory file)
  stateManager_.initialize();
  // Set config name to the current branch name for Dorico blob compat.
  if (versionStore_ && !currentBranchId_.empty()) {
    auto branchOpt = versionStore_->getStorage().getBranch(currentBranchId_);
    if (branchOpt)
      stateManager_.setConfigName(juce::String(branchOpt->first));
    else
      stateManager_.setConfigName("default");
  } else {
    stateManager_.setConfigName("default");
  }

  // Pre-cache config_status for immediate push to clients.
  if (server) {
    fiddle::MidiEvent msg;
    msg.set_timestamp_samples(0);
    auto *cs = msg.mutable_config_status();
    cs->set_config_name(stateManager_.getConfigName().toStdString());
    cs->set_config_version("");
    cs->set_dirty(false);
    cs->set_delay_ms(1000); // default, updated later
    cs->set_branch_id(currentBranchId_);
    cs->set_version_id(currentVersionId_);
    server->setCachedConfigStatus(msg);
  }
  logStartupPhase("initDatabase");
  safeCallAsync([this]() { initPluginsAndStrips(); });
}

void MainComponent::migrateLegacyLibraryPatches() {
  auto *repository = db_.getLibraryRoutingRepository();
  if (!repository)
    return;

  const auto toRoman = [](int value) {
    static const std::pair<int, const char *> numerals[] = {
        {10, "X"}, {9, "IX"}, {5, "V"}, {4, "IV"}, {1, "I"}};
    juce::String result;
    for (const auto &[number, numeral] : numerals) {
      while (value >= number) {
        result += numeral;
        value -= number;
      }
    }
    return result;
  };

  int migratedLibraries = 0;
  int migratedPatches = 0;
  for (const auto &library : db_.listLibraries()) {
    const auto libraryId = library.id.toStdString();
    if (!repository->listPatches(libraryId).empty())
      continue;

    const auto legacyRows = db_.loadLibraryInstruments(library.id);
    if (legacyRows.empty())
      continue;

    std::map<std::pair<juce::String, bool>, int> duplicateCounts;
    for (const auto &row : legacyRows)
      ++duplicateCounts[{row.entityId, row.isSolo}];

    int position = 0;
    int importedForLibrary = 0;
    for (const auto &row : legacyRows) {
      LibraryPatchRow patch;
      patch.id = juce::Uuid().toString().toStdString();
      patch.libraryId = libraryId;
      patch.position = position++;
      patch.name = row.name.toStdString();
      if (duplicateCounts[{row.entityId, row.isSolo}] > 1) {
        const int instance =
            row.instanceNums.empty() ? 1 : row.instanceNums.front();
        const auto suffix =
            row.isSolo ? juce::String(instance) : toRoman(instance);
        patch.name += (" " + suffix).toStdString();
      }
      patch.instrumentEntityId = row.entityId.toStdString();
      patch.family = row.family.toStdString();
      patch.character = row.isSolo ? "solo" : "section";
      patch.pluginUid = row.pluginUid;
      if (patch.pluginUid == 0 && row.vstPlugin.isNotEmpty())
        patch.pluginUid = row.vstPlugin.getIntValue();
      if (!row.pluginState.isEmpty()) {
        const auto *bytes = static_cast<const std::uint8_t *>(
            row.pluginState.getData());
        patch.pluginState.assign(bytes,
                                 bytes + row.pluginState.getSize());
      }
      patch.expressionMapId = row.exprMap.toStdString();
      if (repository->upsertPatch(patch)) {
        ++importedForLibrary;
        ++migratedPatches;
      }
    }
    if (importedForLibrary > 0)
      ++migratedLibraries;
  }

  if (migratedPatches > 0) {
    std::cerr << "[LibraryMigration] Imported " << migratedPatches
              << " legacy rows as patches across " << migratedLibraries
              << " libraries" << std::endl;
  }
}

int MainComponent::restoreSessionFromDB() {
  // Coalesce startup plug-in completion notifications and pace VST3 loads
  // one-by-one through startupPluginQueue_ so the UI, AgentControl, and
  // Dorico remain responsive and cancellations drop remaining loads in 0ms.
  startupPluginBatch_ = std::make_shared<StartupPluginBatch>();
  startupPluginBatch_->active = true;
  startupPluginBatch_->accepting = true;
  startupPluginBatch_->pending = 1; // Construction barrier until queueing finishes.

  // Normal load from SQLite
  loadStripsFromDB();

  // Chairs/layers are the sole live routing model. An empty chair roster
  // intentionally produces an empty mixer rather than reviving legacy strips.
  syncMixerToLayers();

  // Existing branch heads predate routing snapshots. Make the one-time
  // upgrade visible as an unsaved change so the next Fiddle or Dorico save
  // records even an intentionally empty chair roster. Never dirty a detached
  // historical version (matches loadStoredVersion).
  std::optional<versioning::FiddleState> startupVersionState;
  if (versionStore_ && !currentVersionId_.empty()) {
    const auto version = versionStore_->getVersion(currentVersionId_);
    startupVersionState =
        version ? versionStore_->getState(version->stateHash) : std::nullopt;
    if (!isDetached_ && startupVersionState &&
        startupVersionState->routingState.schemaVersion == 0) {
      stateManager_.markDirty();
      broadcastMessage("setDirtyState", true);
      pushLogMessage("<b>[Upgrade]</b> Save once to add chair/layer data to "
                     "this branch's version history.");
    }
  }

  restoreStartupBusRouting(startupVersionState ? &*startupVersionState
                                               : nullptr);

  const int queuedPlugins = startupPluginBatch_ ? startupPluginBatch_->total : 0;
  startupPluginBatch_->accepting = false;
  releaseStartupPluginBatchBarrier();

  pushMixerState(false);

  startupPluginPumpStarted_ = false;
  if (!startupPluginQueue_.empty()) {
    const uint64_t queueGen = startupPluginQueueGeneration_;
    juce::Component::SafePointer<MainComponent> safeThis(this);
    if (webViewBridge_.isLoaded()) {
      // Give WKWebView one display frame to paint the full dimmed mixer before
      // the first blocking VST3 instantiation runs on the main thread.
      juce::Timer::callAfterDelay(30, [safeThis, queueGen]() {
        if (safeThis != nullptr &&
            safeThis->startupPluginQueueGeneration_ == queueGen &&
            !safeThis->startupPluginPumpStarted_)
          safeThis->pumpNextStartupPlugin();
      });
    } else {
      // Wait for signalReady (which starts pumping 30ms after first paint) so
      // WKWebView's initial bundle load is never starved by VST3 creation;
      // fall back after 1500ms if WebView takes unusually long.
      juce::Timer::callAfterDelay(1500, [safeThis, queueGen]() {
        if (safeThis != nullptr &&
            safeThis->startupPluginQueueGeneration_ == queueGen &&
            !safeThis->startupPluginPumpStarted_ &&
            !safeThis->startupPluginQueue_.empty())
          safeThis->pumpNextStartupPlugin();
      });
    }
  }
  return queuedPlugins;
}

void MainComponent::initPluginsAndStrips() {
  // Load persisted plugin listener capabilities & cached VST3 descriptions.
  listenerCapableUids_ = db_.loadListenerCapableUids();
  if (!listenerCapableUids_.empty()) {
    std::cerr << "[MainComponent] Loaded " << listenerCapableUids_.size()
              << " listener-capable plugin UIDs from DB" << std::endl;
  }
  restorePluginCacheFromDB();

  // If Dorico already connected early and announced a different valid project
  // version, jump straight to restoring that project instead of queueing and
  // immediately discarding the previous session's plug-ins. If that direct
  // restore fails, fall back cleanly to restoring the previous session DB so
  // we never leave the mixer empty and overwrite session rows on quit.
  std::optional<versioning::VersionId> directDoricoTargetVersion;
  if (pendingDoricoProject_ && versionStore_) {
    const auto &req = *pendingDoricoProject_;
    std::optional<versioning::ProjectRestoreTarget> target;
    if (auto *repo = db_.getDoricoProjectRepository()) {
      doricoLogTracker_.poll();
      std::optional<DoricoProjectRecord> existing;
      if (!req.projectId.empty()) {
        existing = repo->findById(req.projectId);
      } else if (const auto doc = doricoLogTracker_.latestDocumentForConnect();
                 doc && !doc->filePath.empty() && !doc->isNewFromTemplate &&
                 (doricoLogTracker_.isFreshlyCreatedDocument() ||
                  doricoLogTracker_.openSessionCount() == 1) &&
                 doricoLogTracker_.activationSequence() !=
                     lastConsumedLogActivationSeq_) {
        existing = repo->findByFilePath(doc->filePath);
      }
      if (existing && existing->hasPendingMove()) {
        const auto eval = evaluatePendingMove(
            *existing, req.branchId, req.versionId,
            [this](const std::string &b, const std::string &v)
                -> std::optional<std::pair<std::string, std::string>> {
              auto t = versionStore_->resolveProjectRestoreTarget(b, v, "");
              if (!t) return std::nullopt;
              return std::make_pair(t->branchId, t->versionId);
            },
            [this](const std::string &anc, const std::string &desc) {
              return versionStore_->isAncestor(anc, desc);
            });
        if (eval.action == PendingMoveEvaluation::Action::Apply ||
            eval.action == PendingMoveEvaluation::Action::AlreadyOnTarget) {
          target = versioning::ProjectRestoreTarget{
              eval.targetVersionId, eval.targetBranchId,
              versioning::ProjectRestoreTarget::Match::ExactVersion};
        }
      }
    }
    if (!target && (!req.legacyBranchName.empty() || !req.branchId.empty() ||
                    !req.versionId.empty())) {
      target = versionStore_->resolveProjectRestoreTarget(
          req.branchId, req.versionId, req.legacyBranchName);
    }
    if (target && (target->branchId != currentBranchId_ ||
                   target->versionId != currentVersionId_)) {
      directDoricoTargetVersion = target->versionId;
    }
  }

  int queuedPlugins = 0;
  if (directDoricoTargetVersion) {
    logStartupPhase(
        "Attempting direct Dorico restore (skipping previous session strips)");
    projectRestoreReady_ = true;
    const auto request = std::move(*pendingDoricoProject_);
    pendingDoricoProject_.reset();
    restoreDoricoProject(request.legacyBranchName, request.branchId,
                         request.versionId, request.projectId);
    if (unresolvedProject_.has_value() ||
        currentVersionId_ != *directDoricoTargetVersion) {
      logStartupPhase(
          "Direct Dorico restore did not switch; falling back to session DB");
      queuedPlugins = restoreSessionFromDB();
    }
  } else {
    queuedPlugins = restoreSessionFromDB();
    projectRestoreReady_ = true;
    if (pendingDoricoProject_) {
      const auto request = std::move(*pendingDoricoProject_);
      pendingDoricoProject_.reset();
      restoreDoricoProject(request.legacyBranchName, request.branchId,
                           request.versionId, request.projectId);
    }
  }

  // Refresh the catalog only after the cached catalog has been restored and
  // used to queue strip restoration. Running these concurrently made both
  // paths mutate KnownPluginList at once during startup.
  std::cerr << "[Startup] Auto-scanning for VST3 plugins..." << std::endl;
  pluginScanner_.scanIncrementalAsync(db_, [this]() {
    int count = pluginScanner_.getPluginCount();
    std::cerr << "[Startup] Plugin scan complete: " << count << " plugins found"
              << std::endl;
    juce::String json = pluginScanner_.getPluginListAsJson();
    broadcastMessage("setPluginList", juce::JSON::fromString(json));
  });

  // Build initial shadow state blob
  scheduleStateRebuild();

  // Cache config_status so new client connections get it immediately
  pushConfigStatus();

  initAgentControl();

  // If the main WebView finished mounting before initDatabase()/initPluginsAndStrips(),
  // push the freshly loaded catalog/branch/chair/plugin-cache metadata now.
  if (webViewBridge_.isLoaded()) {
    if (pluginScanner_.getPluginCount() > 0) {
      broadcastMessage(
          "setPluginList",
          juce::JSON::fromString(pluginScanner_.getPluginListAsJson()));
    }
    pushBranches();
    pushCurrentVersion();
    pushChairState();
    broadcastTemplateDirty();
  }

  logStartupPhase("initPluginsAndStrips (startup complete, " +
                  juce::String(queuedPlugins) + " plugins queued)");
}

bool MainComponent::saveConfig(const std::optional<std::string> &newBranchName) {
  if (projectRestoreService_ && projectRestoreService_->isLoading()) {
    pushLogMessage("<b>[Save]</b> Please wait for project plug-ins to finish loading.", true);
    return false;
  }
  versioning::ProjectSaveResult result;
  try {
    // Freeze every vendor state blob once, then reuse those exact bytes for
    // both session persistence and the version snapshot. A dirty hint alone
    // must not manufacture a branch after undo.
    mixer_.capturePluginStateCachesForSave();
    saveAllStripsToDB(false);
    result = stateManager_.saveCurrentState(
        mixer_, currentBranchId_, currentVersionId_, newBranchName, false);
  } catch (const std::exception &error) {
    result.error = error.what();
  }
  if (!result.succeeded()) {
    stateManager_.markDirty();
    broadcastMessage("setDirtyState", true);
    pushConfigStatus();
    pushLogMessage("<b>[Save]</b> Failed: " + juce::String(result.error), true);
    return false;
  }

  currentBranchId_ = result.branchId;
  currentVersionId_ = result.versionId;
  persistActiveVersionIdentity();
  stateManager_.setCurrentBranchId(result.branchId);
  stateManager_.setConfigName(juce::String(result.branchName));
  isDetached_ = versionStore_->getBranchHead(result.branchId) !=
                std::optional<versioning::VersionId>(result.versionId);
  stateManager_.clearDirty();
  undoManager_.markSavePoint();
  broadcastMessage("setDirtyState", false);
  pushConfigStatus(); // Advertise the fork's identity before acknowledging save.
  captureStripPluginFingerprints();

  if (result.kind == versioning::ProjectSaveResult::Kind::Branched)
    pushLogMessage("<b>[Save]</b> Created branch: " + juce::String(result.branchName));
  else if (result.kind == versioning::ProjectSaveResult::Kind::Committed)
    pushLogMessage("<b>[Save]</b> Committed to branch");
  else
    pushLogMessage("<b>[Save]</b> Unchanged; retained saved version");

  // WebKit updates are deferred until after the save callback unwinds.
  safeCallAsync([this]() {
    pushBranches();
    broadcastMessage("setCurrentBranch", juce::String(currentBranchId_));
    pushDagHistory();
    pushCurrentVersion();
    broadcastTemplateDirty();
  });
  scheduleStateRebuild(); // Unchanged historical saves keep their exact identity.
  // A new version gets a record of what it depends on. An unchanged save
  // keeps the existing version's record (Dorico saves refresh it).
  if (result.kind != versioning::ProjectSaveResult::Kind::Unchanged)
    recordEnvironment(currentVersionId_);
  return true;
}

void MainComponent::handleDoricoSaveRequest(uint64_t requestId) {
  // Consume any plug-in editor notification that arrived immediately before
  // Dorico invoked getState. Ordinary playback callbacks remain suppressed.
  const auto now = juce::Time::getMillisecondCounter();
  const bool suppressPlaybackChanges = shouldSuppressPluginChanges(now);
  processPluginChangeNotifications(suppressPlaybackChanges);
  mixer_.masterAudio().consumePluginChanges(suppressPlaybackChanges);
  for (auto *strip : mixer_.getAllStrips())
    strip->audioEngine().consumePluginChanges(suppressPlaybackChanges);

  // Poll Dorico's log BEFORE replying (including for unresolved projects) so
  // Saving document (Save As / first save), File.AutoSave, and
  // File.SaveAsTemplate are reflected before SaveConfigResponse is built.
  (void)doricoLogTracker_.poll();
  const bool savingAsTemplate = doricoLogTracker_.isSavingAsTemplate();
  if (!savingAsTemplate)
    pollActiveDoricoDocument();

  // Distinguish a real user save (`Saving document: <N> to <path>`) from
  // Dorico's 5-minute File.AutoSave or Closing document session (Don't Save).
  // AutoSave and close-without-save still receive the current identity so
  // crash recovery works, but NEVER clear pending moves or overwrite last_*.
  uint64_t currentRealSaveSeq = 0;
  bool isRealUserSave = false;
  if (!savingAsTemplate && !doricoLogTracker_.isAutoSaving()) {
    if (!doricoLogTracker_.hasLogFile()) {
      isRealUserSave = true; // Fallback when no Dorico log exists (tests/other hosts)
    } else if (activeDoricoSessionId_.has_value()) {
      currentRealSaveSeq =
          doricoLogTracker_.realSaveSequenceForSession(*activeDoricoSessionId_);
      isRealUserSave = currentRealSaveSeq > lastHandledRealSaveSeq_;
    } else {
      currentRealSaveSeq = doricoLogTracker_.totalRealSaveSequence();
      isRealUserSave = currentRealSaveSeq > lastHandledRealSaveSeq_;
    }
  }

  if (isRealUserSave && currentRealSaveSeq > lastHandledRealSaveSeq_)
    lastHandledRealSaveSeq_ = currentRealSaveSeq;

  if (unresolvedProject_) {
    // The project's own setup isn't loaded: keep its identity and don't
    // commit Fiddle's current state under it.
    fiddle::MidiEvent response;
    response.set_timestamp_samples(0);
    auto *saved = response.mutable_save_config_response();
    saved->set_request_id(requestId);
    saved->set_success(true);
    saved->set_config_name(unresolvedProject_->legacyBranchName);
    saved->set_config_version("");
    saved->set_branch_id(unresolvedProject_->branchId);
    saved->set_version_id(unresolvedProject_->versionId);
    saved->set_project_id(savingAsTemplate ? std::string() : activeDoricoProjectId_);
    saved->set_omit_project_id(savingAsTemplate);
    if (server)
      server->sendToClient(response);
    return;
  }

  // If this save arrives while startup restore is still pending, do not mint
  // an orphan projectId — echo whatever ID the waiting request carries.
  std::string responseProjectId = activeDoricoProjectId_;
  if (!savingAsTemplate && responseProjectId.empty()) {
    if (pendingDoricoProject_) {
      responseProjectId = pendingDoricoProject_->projectId;
    } else if (projectRestoreReady_) {
      (void)resolveConnectedDoricoProject({});
      responseProjectId = activeDoricoProjectId_;
    }
  }

  const bool saveSucceeded = !stateManager_.isDirty() || saveConfig();

  fiddle::MidiEvent response;
  response.set_timestamp_samples(0);
  auto *saved = response.mutable_save_config_response();
  saved->set_request_id(requestId);

  const bool success = saveSucceeded && versionStore_ &&
                       !currentBranchId_.empty() && !currentVersionId_.empty() &&
                       !stateManager_.isDirty();
  saved->set_success(success);
  saved->set_branch_id(currentBranchId_);
  saved->set_version_id(currentVersionId_);
  saved->set_config_version("");
  saved->set_project_id(savingAsTemplate ? std::string() : responseProjectId);
  saved->set_omit_project_id(savingAsTemplate);

  if (versionStore_ && !currentBranchId_.empty()) {
    if (const auto branch =
            versionStore_->getStorage().getBranch(currentBranchId_))
      saved->set_config_name(branch->first);
  }
  if (!success)
    saved->set_error("FiddleServer could not commit the current state");

  if (server)
    server->sendToClient(response);

  if (success && isRealUserSave) {
    activeProjectProvisional_ = false;
    provisionalLogActivationSeq_ = 0;
    // After answering Dorico on a real user save: the project was saved with
    // what is installed now, so the banner's list of changes no longer applies,
    // and any pending branch/version move has now been persisted into .dorico.
    recordEnvironment(currentVersionId_);
    if (!activeDoricoProjectId_.empty()) {
      if (auto *repo = db_.getDoricoProjectRepository()) {
        repo->recordProjectState(activeDoricoProjectId_, currentBranchId_,
                                 currentVersionId_, saved->config_name(),
                                 /*clearPending=*/true);
      }
    }
    preReassignmentRequest_.reset();
    if (restoreReport_["kind"].toString() == "reassigned" ||
        restoreReport_["kind"].toString() == "boundToCurrent") {
      setRestoreReport({});
    } else if (const auto *changes = restoreReport_["changes"].getArray();
               changes && !changes->isEmpty()) {
      setRestoreReport(withoutChanges(restoreReport_));
    }
    pushDoricoProjects();
  }
}

void MainComponent::pushConfigStatus() {
  if (!server)
    return;

  // Use the current branch name as the config_name for Dorico compatibility.
  std::string branchName = "default";
  if (versionStore_ && !currentBranchId_.empty()) {
    auto branchOpt = versionStore_->getStorage().getBranch(currentBranchId_);
    if (branchOpt)
      branchName = branchOpt->first;
  }

  fiddle::MidiEvent msg;
  msg.set_timestamp_samples(0);
  auto *cs = msg.mutable_config_status();
  cs->set_config_name(branchName);
  cs->set_config_version("");
  cs->set_dirty(stateManager_.isDirty());
  cs->set_delay_ms(effectivePlaybackDelayMs());
  reportedPlaybackDelayMs_.store(cs->delay_ms(), std::memory_order_relaxed);
  if (renderAhead_) cs->set_audio_stream_id(renderAhead_->streamId());
  cs->set_branch_id(currentBranchId_);
  cs->set_version_id(currentVersionId_);

  // Cache for immediate push on future client connections. The cache holds
  // Fiddle's own identity ONLY (never a specific project's project_id): the
  // fields below are for the currently connected project only.
  server->setCachedConfigStatus(msg);
  if (!activeDoricoProjectId_.empty())
    cs->set_project_id(activeDoricoProjectId_);
  if (unresolvedProject_) {
    // The project keeps its own identity until the user picks a setup.
    cs->set_config_name(unresolvedProject_->legacyBranchName);
    cs->set_branch_id(unresolvedProject_->branchId);
    cs->set_version_id(unresolvedProject_->versionId);
    cs->set_dirty(false);
  }
  server->sendToClient(msg);
}

void MainComponent::saveAllStripsToDB(bool captureLiveState) {
  if (projectRestoreService_ && projectRestoreService_->isLoading())
    return;
  FiddleDatabase::ScopedSavepoint savepoint(db_, "save_all_strips");
  db_.saveSetting("project_settings", mixer_.projectSettings().serialize());
  auto strips = mixer_.getAllStrips();
  auto *routingRepository = db_.getLibraryRoutingRepository();
  // First, clear and re-save all strips with correct positions
  db_.clearStrips();
  for (int i = 0; i < (int)strips.size(); ++i) {
    db_.saveStrip(*strips[i], i);
    // Capture once, then use the same exact bytes for both the session row
    // and the version commit that follows.
    if (captureLiveState) strips[i]->refreshPluginStateCache();
    const auto block = strips[i]->cachedPluginState();
    if (!block.isEmpty())
      db_.savePluginBlob(strips[i]->id, block);
    db_.saveStripAudio(strips[i]->id,
                       strips[i]->audioEngine().snapshotAll(captureLiveState));

    // A layer row owns the durable mixer defaults for an explicitly assigned
    // patch. Transitional free-standing strips have no matching layer row.
    if (routingRepository) {
      auto layer = routingRepository->getLayer(strips[i]->id.toStdString());
      if (layer) {
        const auto state = strips[i]->realtimeState();
        layer->active = state.active;
        layer->muted = state.muted;
        layer->soloed = state.soloed;
        layer->gainDb = state.gainDb;
        layer->pluginUid = strips[i]->pluginUid;
        layer->pluginState.clear();
        if (!block.isEmpty()) {
          const auto *bytes =
              static_cast<const std::uint8_t *>(block.getData());
          layer->pluginState.assign(bytes, bytes + block.getSize());
        }
        layer->expressionMapId =
            strips[i]->expressionMap ? strips[i]->expressionMap->entityID
                                     : std::string{};
        layer->percussionMapId =
            strips[i]->percussionMap ? strips[i]->percussionMap->entityId
                                     : std::string{};
        layer->percussionPlayAs = strips[i]->percussionPlayAs;
        layer->pluginMidiChannel = strips[i]->pluginMidiChannel();
        routingRepository->upsertLayer(*layer);
      }
    }
  }

  // Save plugin scanner cache
  if (auto xml = pluginScanner_.getKnownPluginList().createXml()) {
    db_.saveSetting("plugin_cache", xml->toString().toStdString());
  }
  saveMasterAudioToDB(captureLiveState);
  savepoint.commit();
}

void MainComponent::saveMasterAudioToDB(bool captureLiveState) {
  if (db_.isOpen())
    db_.saveMasterAudio(mixer_.masterAudio().snapshotAll(captureLiveState));
}

void MainComponent::saveStripToDB(const juce::String &stripId) {
  int idx = mixer_.stripIndex(stripId);
  if (auto *s = mixer_.getStrip(stripId)) {
    db_.saveStrip(*s, idx >= 0 ? idx : 0);
  }
}

void MainComponent::scheduleStateRebuild(bool captureLiveState) {
  if (projectRestoreService_ && projectRestoreService_->isLoading())
    return;
  // Historical edits are unpublished until saved onto their own branch. The
  // shadow blob uses branch-head ancestry, which would be wrong while detached.
  if (isDetached_)
    return;

  stateRebuildNeedsLiveCapture_ |= captureLiveState;
  auto now = juce::Time::getMillisecondCounter();
  if (now - lastStateRebuildMs_ < 1000) {
    // Too soon — mark pending; the timer will pick it up
    stateRebuildPending_ = true;
    return;
  }
  lastStateRebuildMs_ = now;
  stateRebuildPending_ = false;
  stateManager_.scheduleRebuild([this]() -> juce::MemoryBlock {
    // A restore may start after this rebuild was queued.
    if (isDetached_ || (projectRestoreService_ && projectRestoreService_->isLoading()))
      return {};
    const bool capture = std::exchange(stateRebuildNeedsLiveCapture_, false);
    return stateManager_.buildStateBlob(mixer_, capture);
  });
}

void MainComponent::setupStripPluginSlot(MixerStrip &strip) {
  strip.updatePluginSlotId();
  const auto stripId = strip.id;
  juce::Component::SafePointer<MainComponent> safeThis(this);
  strip.onEditorVisibilityChanged = [safeThis, stripId] {
    if (safeThis == nullptr)
      return;
    if (auto *current = safeThis->mixer_.getStrip(stripId)) {
      auto *state = new juce::DynamicObject();
      state->setProperty("stripId", stripId);
      state->setProperty("editorOpen", current->isEditorVisible());
      safeThis->broadcastMessage("setInstrumentEditorState", juce::var(state));
    }
  };
  strip.audioEngine().setOnChanged([safeThis, stripId] {
    if (safeThis != nullptr)
      safeThis->stripAudioChanged(stripId);
  });
  strip.audioEngine().setOnEditorVisibilityChanged([safeThis, stripId] {
    if (safeThis == nullptr)
      return;
    if (auto *current = safeThis->mixer_.getStrip(stripId)) {
      auto state = current->audioEngine().toJson();
      if (auto *object = state.getDynamicObject())
        object->setProperty("stripId", stripId);
      safeThis->broadcastMessage("setStripAudioState", state);
    }
  });
}

void MainComponent::setupGroupBusAudioCallbacks(GroupBus &bus) {
  const auto busId = bus.id;
  juce::Component::SafePointer<MainComponent> safeThis(this);
  bus.audioEngine().setOnChanged([safeThis, busId] {
    if (safeThis != nullptr)
      safeThis->groupBusAudioChanged(busId);
  });
  bus.audioEngine().setOnEditorVisibilityChanged([safeThis] {
    if (safeThis != nullptr)
      safeThis->pushGroupBusState();
  });
}

void MainComponent::noteStartupPluginSettled(
    const std::shared_ptr<StartupPluginBatch> &batch, bool countedResult,
    bool success) {
  if (!batch || !batch->active)
    return;
  if (countedResult) {
    if (success)
      ++batch->succeeded;
    else
      ++batch->failed;
  }
  if (--batch->pending > 0) {
    // Throttle intermediate progress pushes during bulk startup plugin loads
    // to at most once every 250ms, and defer scheduleStateRebuild() until all
    // slots settle.
    const uint32_t nowMs = juce::Time::getMillisecondCounter();
    if (!batch->uiPushScheduled &&
        (batch->lastUiPushMs == 0 || nowMs - batch->lastUiPushMs >= 250)) {
      batch->uiPushScheduled = true;
      batch->lastUiPushMs = nowMs;
      safeCallAsync([this, batch]() {
        batch->uiPushScheduled = false;
        if (batch->active)
          pushMixerState(false);
      });
    }
    return;
  }

  batch->active = false;
  if (startupPluginBatch_ == batch)
    startupPluginBatch_.reset();
  if (batch->total > 0) {
    logStartupPhase("All startup plugins settled (" +
                    juce::String(batch->succeeded) + " loaded, " +
                    juce::String(batch->failed) + " failed / " +
                    juce::String(batch->total) + " total)");
    pushMixerState(false);
    scheduleStateRebuild();
  }
}

void MainComponent::releaseStartupPluginBatchBarrier() {
  if (!startupPluginBatch_ || !startupPluginBatch_->active)
    return;
  noteStartupPluginSettled(startupPluginBatch_, false, false);
}

void MainComponent::cancelStartupPluginQueue() {
  ++startupPluginQueueGeneration_;
  startupPluginPumpStarted_ = false;
  startupPluginQueue_.clear();
  if (startupPluginBatch_) {
    startupPluginBatch_->active = false;
    startupPluginBatch_->accepting = false;
    startupPluginBatch_.reset();
  }
}

void MainComponent::pumpNextStartupPlugin() {
  if (startupPluginLoadInFlight_)
    return;
  startupPluginPumpStarted_ = true;

  while (!startupPluginQueue_.empty()) {
    auto req = std::move(startupPluginQueue_.front());
    startupPluginQueue_.pop_front();
    if (req.queueGeneration != startupPluginQueueGeneration_ || !req.batch ||
        !req.batch->active)
      continue;

    auto *strip = mixer_.getStrip(req.stripId);
    if (!strip || strip->pluginLoadGeneration() != req.expectedSlotGeneration) {
      noteStartupPluginSettled(req.batch, false, false);
      continue;
    }

    startupPluginLoadInFlight_ = true;
    const auto stripId = req.stripId;
    const auto queueGen = req.queueGeneration;
    juce::Component::SafePointer<MainComponent> safeThis(this);

    struct QueueTicket {
      juce::Component::SafePointer<MainComponent> owner;
      std::shared_ptr<StartupPluginBatch> batch;
      uint64_t queueGen = 0;
      bool settled = false;
      void completeOnMessageThread(bool countedResult, bool success) {
        if (settled)
          return;
        settled = true;
        if (owner == nullptr)
          return;
        owner->startupPluginLoadInFlight_ = false;
        owner->noteStartupPluginSettled(batch, countedResult, success);
        if (queueGen == owner->startupPluginQueueGeneration_ &&
            !owner->startupPluginQueue_.empty()) {
          // Yield one display frame (~16ms) between VST3 instantiations so
          // AppKit/CoreAnimation and WKWebView paint smoothly instead of
          // being starved by back-to-back CFRunLoopSource callAsync hops.
          juce::Timer::callAfterDelay(16, [o = owner, g = queueGen]() {
            if (o != nullptr && o->startupPluginQueueGeneration_ == g)
              o->pumpNextStartupPlugin();
          });
        }
      }
      ~QueueTicket() {
        if (settled)
          return;
        if (auto *mm = juce::MessageManager::getInstanceWithoutCreating();
            mm && mm->isThisTheMessageThread()) {
          completeOnMessageThread(false, false);
        } else if (mm) {
          settled = true;
          juce::MessageManager::callAsync(
              [o = owner, b = batch, g = queueGen]() {
                if (o == nullptr)
                  return;
                o->startupPluginLoadInFlight_ = false;
                o->noteStartupPluginSettled(b, false, false);
                if (g == o->startupPluginQueueGeneration_ &&
                    !o->startupPluginQueue_.empty()) {
                  juce::Timer::callAfterDelay(16, [o, g]() {
                    if (o != nullptr && o->startupPluginQueueGeneration_ == g)
                      o->pumpNextStartupPlugin();
                  });
                }
              });
        }
      }
    };

    auto ticket = std::make_shared<QueueTicket>();
    ticket->owner = safeThis;
    ticket->batch = req.batch;
    ticket->queueGen = queueGen;

    strip->loadPlugin(
        req.description, mixer_.getFormatManager(),
        [safeThis, stripId, ticket](bool success) {
          if (safeThis == nullptr)
            return;
          auto *currentStrip = safeThis->mixer_.getStrip(stripId);
          if (currentStrip != nullptr && success) {
            (void)currentStrip->consumePluginChangeNotification();
            (void)currentStrip->consumePluginExplicitEditNotification();
            (void)currentStrip
                ->consumePluginNonParameterStateChangeNotification();
            safeThis->pluginFingerprints_[stripId] = {
                currentStrip->pluginUid,
                currentStrip->pluginParameterFingerprint()};
            safeThis->pluginStateSettleUntilMs_[stripId] =
                juce::Time::getMillisecondCounter() + kPluginStateSettleMs;
          }
          ticket->completeOnMessageThread(true, success);
        },
        req.state);
    return;
  }
}

void MainComponent::restoreStripPlugin(
    MixerStrip &strip, int pluginUid, const juce::MemoryBlock &state,
    const juce::PluginDescription *knownDescription) {
  pluginFingerprints_.erase(strip.id);
  instrumentEditors_.erase(strip.id); // a new instance's editor hasn't been open
  if (pluginUid == 0)
    return;

  strip.pluginUid = pluginUid;
  std::optional<juce::PluginDescription> matchedDescription;
  if (knownDescription && knownDescription->uniqueId == pluginUid) {
    matchedDescription = *knownDescription;
  } else {
    for (const auto &description :
         pluginScanner_.getKnownPluginList().getTypes()) {
      if (description.uniqueId == pluginUid) {
        matchedDescription = description;
        break;
      }
    }
  }

  if (matchedDescription) {
    // During startup restore, pace plug-in creation 1-at-a-time through a
    // cancellable queue so UI/WebView/AgentControl/Dorico events interleave
    // cleanly and project switches cancel queued loads in 0ms.
    if (startupPluginBatch_ && startupPluginBatch_->active &&
        startupPluginBatch_->accepting) {
      strip.markPluginLoading(*matchedDescription, state);
      ++startupPluginBatch_->total;
      ++startupPluginBatch_->pending;
      QueuedStartupPluginLoad req;
      req.stripId = strip.id;
      req.pluginUid = pluginUid;
      req.description = *matchedDescription;
      req.state = state;
      req.expectedSlotGeneration = strip.pluginLoadGeneration();
      req.queueGeneration = startupPluginQueueGeneration_;
      req.batch = startupPluginBatch_;
      startupPluginQueue_.push_back(std::move(req));
      return;
    }

    const auto stripId = strip.id;
    juce::Component::SafePointer<MainComponent> safeThis(this);
    strip.loadPlugin(
        *matchedDescription, mixer_.getFormatManager(),
        [safeThis, stripId, pluginUid, state](bool success) {
          if (safeThis == nullptr)
            return;
          auto *currentStrip = safeThis->mixer_.getStrip(stripId);
          if (currentStrip == nullptr)
            return;
          if (success) {
            (void)currentStrip->consumePluginChangeNotification();
            (void)currentStrip->consumePluginExplicitEditNotification();
            (void)currentStrip
                ->consumePluginNonParameterStateChangeNotification();
            safeThis->pluginFingerprints_[stripId] = {
                currentStrip->pluginUid,
                currentStrip->pluginParameterFingerprint()};
            safeThis->pluginStateSettleUntilMs_[stripId] =
                juce::Time::getMillisecondCounter() + kPluginStateSettleMs;
          }
          safeThis->pushMixerState(false);
          safeThis->scheduleStateRebuild();
        },
        state);
    return;
  }

  strip.markPluginMissing(pluginUid, state,
                          "Plug-in is not present in the scanned catalog");
}

void MainComponent::processPluginChangeNotifications(
    bool suppressPlaybackChanges) {
  bool changed = false;
  std::vector<std::string> editedLayerIds;
  const auto nowMs = juce::Time::getMillisecondCounter();
  for (auto *strip : mixer_.getAllStrips()) {
    instrumentEditors_[strip->id].observe(strip->isEditorVisible(), nowMs);
    const bool explicitEdit =
        strip->consumePluginExplicitEditNotification();
    const bool nonParameterStateChanged =
        strip->consumePluginNonParameterStateChangeNotification();
    if (!strip->consumePluginChangeNotification() && !explicitEdit &&
        !nonParameterStateChanged)
      continue;

    if (strip->pluginUid != 0 &&
        listenerCapableUids_.insert(strip->pluginUid).second)
      db_.savePluginCapability(strip->pluginUid);

    // JUCE mirrors incoming VST3 MIDI controllers into parameter values and
    // emits ordinary and sometimes non-parameter callbacks. Keep that
    // playback state out of the project's dirty flag while preserving genuine
    // editor gestures. Outside performance, a non-parameter notification is a
    // persistent change even if the public parameter surface is unchanged.
    if (suppressPlaybackChanges && !explicitEdit)
      continue;
    // Fingerprinting takes the process-wide control gate. Do not interrupt
    // rendering for notifications that we already know are performance-only.
    const bool parametersChanged = observeStripPluginFingerprint(*strip);
    bool stateSettling = false;
    if (const auto settling = pluginStateSettleUntilMs_.find(strip->id);
        settling != pluginStateSettleUntilMs_.end()) {
      const auto now = juce::Time::getMillisecondCounter();
      if (static_cast<juce::int32>(now - settling->second) < 0) {
        stateSettling = true;
      } else {
        pluginStateSettleUntilMs_.erase(settling);
      }
    }
    if (stateSettling && !explicitEdit)
      continue;
    if (explicitEdit)
      pluginStateSettleUntilMs_.erase(strip->id);
    // Only the user's edits make the project unsaved, not the plug-in
    // changing its own state with its editor closed (PluginEditPolicy.h).
    if (!isUserPluginEdit(explicitEdit, parametersChanged || nonParameterStateChanged,
                          instrumentEditors_[strip->id].recentlyOpen(nowMs)))
      continue;

    changed = true;
    strip->refreshPluginStateCache();
    if (strip->chairId.isNotEmpty())
      editedLayerIds.push_back(strip->id.toStdString());
  }

  if (!changed)
    return;

  if (auto *repository = db_.getLibraryRoutingRepository()) {
    for (const auto &layerId : editedLayerIds)
      repository->markLayerPluginStateEdited(layerId);
  }

  undoManager_.noteExternalChange();
  stateManager_.markDirty();
  pushConfigStatus();
  broadcastMessage("setDirtyState", true);
  pushMixerState(false);
  scheduleStateRebuild();
}

void MainComponent::pluginProgramApplied(const juce::String &stripId) {
  auto *strip = mixer_.getStrip(stripId);
  if (!strip)
    return;

  (void)strip->consumePluginChangeNotification();
  (void)strip->consumePluginExplicitEditNotification();
  (void)strip->consumePluginNonParameterStateChangeNotification();
  pluginFingerprints_[stripId] = {strip->pluginUid,
                                  strip->pluginParameterFingerprint()};
  pluginStateSettleUntilMs_[stripId] =
      juce::Time::getMillisecondCounter() + kPluginStateSettleMs;
}

bool MainComponent::shouldSuppressPluginChanges(uint32_t now) {
  const bool transportStarted =
      isTransportStarted_.load(std::memory_order_relaxed);
  if (transportStarted) {
    pluginPlaybackSettleUntilMs_ = now + 500;
    pluginPlaybackSettling_ = true;
  } else if (pluginPlaybackSettling_ &&
             static_cast<juce::int32>(now - pluginPlaybackSettleUntilMs_) >=
                 0) {
    pluginPlaybackSettling_ = false;
  }

  const auto lastPerformanceActivity =
      lastPluginPerformanceActivityMs_.load(std::memory_order_acquire);
  const bool performanceContext =
      transportStarted || pluginPlaybackSettling_ ||
      hasRecentPluginPerformanceActivity(now, lastPerformanceActivity);
  if (performanceContext) {
    pluginChangesWereSuppressed_ = true;
    return true;
  }

  if (pluginChangesWereSuppressed_) {
    // Capture MIDI-driven parameter values before polling resumes. Return one
    // final suppressed cycle as well, so pending callbacks from the tail of
    // the window are drained using playback semantics.
    captureStripPluginFingerprints();
    mixer_.masterAudio().captureParameterFingerprints();
    // captureStripPluginFingerprints already covers strip inserts. Bus inserts
    // also need a new baseline before unsuppressed polling resumes.
    for (auto *bus : mixer_.getAllBuses())
      bus->audioEngine().captureParameterFingerprints();
    pluginChangesWereSuppressed_ = false;
    return true;
  }

  return false;
}

bool MainComponent::observeStripPluginFingerprint(MixerStrip &strip) {
  if (!strip.hasPlugin()) {
    pluginFingerprints_.erase(strip.id);
    instrumentEditors_.erase(strip.id);
    return false;
  }

  const StripPluginFingerprint current{strip.pluginUid,
                                       strip.pluginParameterFingerprint()};
  auto [it, inserted] = pluginFingerprints_.try_emplace(strip.id, current);
  if (inserted)
    return false;

  // A plug-in replacement is already tracked by its undoable mixer command.
  // Treat the new instance as a fresh baseline here.
  if (it->second.pluginUid != current.pluginUid) {
    it->second = current;
    // The old instrument's open editor says nothing about this one.
    instrumentEditors_.erase(strip.id);
    return false;
  }

  if (it->second.parameters == current.parameters)
    return false;

  it->second = current;
  return true;
}

void MainComponent::captureStripPluginFingerprints() {
  pluginFingerprints_.clear();
  for (auto *strip : mixer_.getAllStrips()) {
    if (strip->hasPlugin()) {
      pluginFingerprints_.emplace(
          strip->id,
          StripPluginFingerprint{strip->pluginUid,
                                 strip->pluginParameterFingerprint()});
    }
    strip->audioEngine().captureParameterFingerprints();
  }
}

void MainComponent::pollPluginStateChanges() {
  auto strips = mixer_.getAllStrips();
  const auto now = juce::Time::getMillisecondCounter();
  for (auto *strip : strips) {
    if (!observeStripPluginFingerprint(*strip))
      continue;

    if (const auto settling = pluginStateSettleUntilMs_.find(strip->id);
        settling != pluginStateSettleUntilMs_.end()) {
      if (static_cast<juce::int32>(now - settling->second) < 0)
        continue;
      pluginStateSettleUntilMs_.erase(settling);
    }
    // A change with the editor closed is the plug-in's own (PluginEditPolicy.h).
    if (!isUserPluginEdit(false, true, instrumentEditors_[strip->id].recentlyOpen(now)))
      continue;

    std::cerr << "[PluginPoll] Parameter change detected in strip: "
              << strip->id << " (" << strip->library << ")" << std::endl;
    strip->refreshPluginStateCache();
    if (strip->chairId.isNotEmpty()) {
      if (auto *repository = db_.getLibraryRoutingRepository())
        repository->markLayerPluginStateEdited(strip->id.toStdString());
    }
    undoManager_.noteExternalChange();
    stateManager_.markDirty();
    pushConfigStatus();
    broadcastMessage("setDirtyState", true);
    pushMixerState(false);
    scheduleStateRebuild();
    return; // One dirty notification per poll cycle is enough
  }
}

void MainComponent::restorePluginCacheFromDB() {
  if (pluginScanner_.getPluginCount() > 0)
    return;
  // Try new plugin_cache table first
  auto cachedPlugins = db_.loadPluginCache();
  if (!cachedPlugins.empty()) {
    for (const auto &row : cachedPlugins)
      pluginScanner_.getKnownPluginListMutable().addType(
          descriptionFromCacheRow(row));
    std::cerr << "[loadDB] Restored " << cachedPlugins.size()
              << " plugins from plugin_cache table" << std::endl;
  } else {
    // Backward compat: try old XML blob in settings table
    std::string cacheXml = db_.loadSetting("plugin_cache");
    if (!cacheXml.empty()) {
      auto xml = juce::parseXML(juce::String(cacheXml));
      if (xml) {
        pluginScanner_.getKnownPluginListMutable().recreateFromXml(*xml);
        std::cerr << "[loadDB] Restored plugin cache from XML: "
                  << pluginScanner_.getPluginCount() << " plugins" << std::endl;
      }
    }
  }
}

void MainComponent::loadStripsFromDB() {
  mixer_.setProjectSettings(ProjectSettings::deserialize(
      db_.loadSetting("project_settings")));
  restorePluginCacheFromDB();

  std::unordered_map<int, juce::PluginDescription> pluginsByUid;
  for (const auto &description :
       pluginScanner_.getKnownPluginList().getTypes())
    pluginsByUid.emplace(description.uniqueId, description);

  std::map<std::pair<std::string, juce::String>,
           std::shared_ptr<ExpressionMapData>>
      parsedExpressionMaps;

  mixer_.clear();
  auto rows = db_.loadAllStrips();
  for (auto &row : rows) {
    juce::String newId = mixer_.addStrip();
    if (auto *strip = mixer_.getStrip(newId)) {
      strip->id = row.id;
      strip->library = row.library;
      strip->family = row.family;
      strip->isSolo = row.isSolo;
      strip->setActive(row.active);
      strip->setMuted(row.muted);
      strip->setSoloed(row.soloed);
      strip->setInputAssignment(row.inputPort, row.inputChannel);
      strip->setGainDb(row.gainDb);

      // Wire up plugin change listener for dirty detection
      setupStripPluginSlot(*strip);

      // Restore expression map (deduplicate XML parsing across strips that
      // share the same expression map snapshot).
      if (!row.expressionMapEntityID.empty()) {
        const auto cacheKey =
            std::make_pair(row.expressionMapEntityID, row.expressionMapSourceXml);
        auto it = parsedExpressionMaps.find(cacheKey);
        if (it == parsedExpressionMaps.end()) {
          if (row.expressionMapSourceXml.isEmpty())
            ensureExpressionMapIndexLoaded();
          auto parsed = xmapLibrary_.loadPersisted(row.expressionMapEntityID,
                                                   row.expressionMapSourceXml);
          it = parsedExpressionMaps.emplace(cacheKey, std::move(parsed)).first;
        }
        if (it->second) {
          strip->setExpressionMapAssignment(
              {it->second, row.expressionMapPath, row.expressionMapSourceXml});
        }
      }

      const auto pluginIt = pluginsByUid.find(row.pluginUid);
      restoreStripPlugin(*strip, row.pluginUid, row.pluginState,
                         pluginIt != pluginsByUid.end() ? &pluginIt->second
                                                        : nullptr);
      restoreStripAudio(*strip, row.audio, false);

      // Restore Lua plugins, from their saved copies when the row has them
      for (std::size_t i = 0; i < row.luaPluginFileNames.size(); ++i) {
        const auto &fileName = row.luaPluginFileNames[i];
        auto plugin = restoreLuaPlugin(
            fileName, savedLuaSource(row.luaPluginSources, row.luaPluginFileNames, i),
            luaCatalog_.resolvePluginPath(fileName),
            savedLuaSource(row.luaPluginStates, row.luaPluginFileNames, i));
        if (plugin->isLoaded()) {
          std::cerr << "[loadDB] Restored Lua plugin '" << fileName
                    << "' for strip " << strip->id << std::endl;
        } else {
          std::cerr << "[loadDB] Lua plugin unavailable; retaining unloaded "
                       "entry: "
                    << fileName << std::endl;
        }
        strip->addLuaPlugin(std::move(plugin));
      }
    }
  }
  restoreMasterAudio(db_.loadMasterAudio(), true);
  std::cerr << "[MainComponent] Loaded " << rows.size() << " strips from SQLite"
            << std::endl;
}

void MainComponent::restoreMasterAudio(const MasterAudioSnapshot &snapshot,
                                       bool publishWhenLoaded) {
  auto &master = mixer_.masterAudio();
  master.clear(false);
  master.setGainDb(snapshot.gainDb, false);

  juce::Component::SafePointer<MainComponent> safeThis(this);
  for (int index = 0; index < static_cast<int>(snapshot.inserts.size());
       ++index) {
    master.insert(
        snapshot.inserts[static_cast<std::size_t>(index)], index,
        mixer_.getFormatManager(),
        [safeThis, publishWhenLoaded](bool, const juce::String &) {
          if (publishWhenLoaded && safeThis != nullptr)
            safeThis->pushMasterAudioState();
        },
        false);
  }

  if (publishWhenLoaded)
    pushMasterAudioState();
}


void MainComponent::restoreMasterAudio(const RestoredProjectState &state,
                                       bool publishWhenLoaded) {
  MasterAudioSnapshot snapshot;
  snapshot.gainDb = state.masterGainDb;
  snapshot.inserts.reserve(state.masterInserts.size());
  for (const auto &saved : state.masterInserts) {
    MasterInsertSnapshot insert;
    insert.slotId = saved.slotId;
    insert.description.pluginFormatName = saved.formatName;
    insert.description.uniqueId = saved.pluginUid;
    insert.description.fileOrIdentifier = saved.fileOrIdentifier;
    insert.description.manufacturerName = saved.manufacturer;
    insert.description.name = saved.name;
    insert.description.category = saved.category;
    insert.description.version = saved.pluginVersion;
    insert.description.numInputChannels = saved.numInputChannels;
    insert.description.numOutputChannels = saved.numOutputChannels;
    insert.bypassed = saved.bypassed;
    insert.pluginState = saved.pluginState;
    snapshot.inserts.push_back(std::move(insert));
  }
  restoreMasterAudio(snapshot, publishWhenLoaded);
}


void MainComponent::restoreStripAudio(MixerStrip &strip,
                                      const StripAudioSnapshot &snapshot,
                                      bool publishWhenLoaded) {
  auto &audio = strip.audioEngine();
  audio.clear(false);
  audio.setBalance(snapshot.balance);
  const auto stripId = strip.id;
  juce::Component::SafePointer<MainComponent> safeThis(this);
  const auto restoreRack = [&](const std::vector<AudioInsertSnapshot> &rack,
                               StripInsertPosition position) {
    for (int index = 0; index < static_cast<int>(rack.size()); ++index) {
      audio.insert(
          rack[static_cast<std::size_t>(index)], position, index,
          mixer_.getFormatManager(),
          [safeThis, stripId, publishWhenLoaded](bool, const juce::String &) {
            if (publishWhenLoaded && safeThis != nullptr) {
              if (auto *current = safeThis->mixer_.getStrip(stripId)) {
                auto state = current->audioEngine().toJson();
                if (auto *object = state.getDynamicObject())
                  object->setProperty("stripId", stripId);
                safeThis->broadcastMessage("setStripAudioState", state);
              }
              safeThis->pushMixerState(false);
            }
          },
          false);
    }
  };
  restoreRack(snapshot.preFaderInserts, StripInsertPosition::preFader);
  restoreRack(snapshot.postFaderInserts, StripInsertPosition::postFader);
  if (publishWhenLoaded)
    pushMixerState(false);
}

void MainComponent::restoreStripAudio(MixerStrip &strip,
                                      const juce::MemoryBlock &state,
                                      bool publishWhenLoaded) {
  restoreStripAudio(strip,
                    deserializeStripAudioSnapshot(state.getData(),
                                                  state.getSize()),
                    publishWhenLoaded);
}

void MainComponent::restoreStartupBusRouting(
    const versioning::FiddleState *preloadedState) {
  // Layers come back from the session database, but audio buses and chair
  // routing are saved only in versions. Take them from the version Fiddle
  // starts on. Dorico reconnecting to that same version doesn't restore it
  // again (restoreDoricoProject), so without this they would be missing.
  std::optional<versioning::FiddleState> loadedState;
  const versioning::FiddleState *state = preloadedState;
  if (!state) {
    if (!versionStore_ || currentVersionId_.empty())
      return;
    const auto version = versionStore_->getVersion(currentVersionId_);
    loadedState =
        version ? versionStore_->getState(version->stateHash) : std::nullopt;
    if (!loadedState)
      return;
    state = &*loadedState;
  }
  const auto result = projectRestoreService().restoreBusRouting(*state);
  if (!result.accepted) {
    pushLogMessage("<b>[Restore]</b> Could not restore audio buses: " + juce::String(result.error), true);
    return;
  }
  reportInexactChairRouting(result.inexactChairRouting);
  pushGroupBusState();
}

ProjectRestoreService &MainComponent::projectRestoreService() {
  if (!projectRestoreService_) {
    ProjectRestoreService::Callbacks callbacks;
    callbacks.findInstrument = [this](int uid) -> std::optional<juce::PluginDescription> {
      for (const auto &description : pluginScanner_.getKnownPluginList().getTypes())
        if (description.uniqueId == uid)
          return description;
      return std::nullopt;
    };
    callbacks.loadMap = [this](const std::string &id,
                               const juce::String &sourceXml) {
      if (sourceXml.isEmpty())
        ensureExpressionMapIndexLoaded();
      return xmapLibrary_.loadPersisted(id, sourceXml);
    };
    callbacks.resolveLua = [this](const std::string &name) { return luaCatalog_.resolvePluginPath(name); };
    callbacks.stripCreated = [this](MixerStrip &strip) {
      pluginFingerprints_.erase(strip.id);
      instrumentEditors_.erase(strip.id);
      setupStripPluginSlot(strip);
    };
    callbacks.busCreated = [this](GroupBus &bus) { setupGroupBusAudioCallbacks(bus); };
    callbacks.instrumentReady = [this](MixerStrip &strip) {
      pluginFingerprints_[strip.id] = {strip.pluginUid, strip.pluginParameterFingerprint()};
      pluginStateSettleUntilMs_[strip.id] =
          juce::Time::getMillisecondCounter() + kPluginStateSettleMs;
    };
    callbacks.wasInstrumentEditorVisited = [this](const juce::String &stripId) {
      const auto it = instrumentEditors_.find(stripId);
      return it != instrumentEditors_.end() && it->second.seen;
    };
    callbacks.progress = [this] { pushMixerState(false); };
    callbacks.finished = [this] {
      saveAllStripsToDB(false);
      persistActiveVersionIdentity();
      pushMixerState(false);
      pushGroupBusState();
      pushMasterAudioState();
      scheduleStateRebuild();
    };
    projectRestoreService_ = std::make_unique<ProjectRestoreService>(
        mixer_, *versionStore_, db_.getLibraryRoutingRepository(), std::move(callbacks));
  }
  return *projectRestoreService_;
}

void MainComponent::reportInexactChairRouting(const std::vector<std::string> &chairs) {
  if (chairs.empty())
    return;
  juce::StringArray names;
  for (const auto &name : chairs)
    names.add(juce::String(name));
  pushLogMessage("<b>[Restore]</b> This version predates chair buses. Each chair's layers now share "
                 "one output and set of sends. These chairs' layers had different outputs or sends, "
                 "so check them: " + names.joinIntoString(", "), true);
  broadcastMessage("layerOperationResult",
      "Each chair now has one output and set of sends. Check " + names.joinIntoString(", ") +
      ": its layers were routed differently.");
}

bool MainComponent::applyVersionState(const versioning::FiddleState &state) {
  const auto restoreStart = std::chrono::steady_clock::now();
  const auto result = projectRestoreService().restore(state);
  if (!result.accepted) {
    // A failed pre-chair restore may still have added maps; they are
    // part of the collection now, not a later change for layers to take.
    if (auto *repository = db_.getLibraryRoutingRepository())
      catalogMapSnapshot_ = mapDefinitions(repository->listMaps());
    pushLogMessage("<b>[Restore]</b> Failed: " + juce::String(result.error), true);
    return false;
  }
  const auto restoreMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - restoreStart)
                             .count();
  std::cerr << "[Restore] Applied version in " << restoreMs << "ms ("
            << result.instrumentsReusedUnchanged << " reused unchanged, "
            << result.instrumentsReusedStateApplied << " state-applied, "
            << result.instrumentsLoadedFresh << " fresh)" << std::endl;

  // Prune per-strip tracking maps for strips that are no longer in the mixer.
  auto pruneMissingStrips = [&](auto &map) {
    for (auto it = map.begin(); it != map.end();) {
      if (mixer_.getStrip(it->first) == nullptr)
        it = map.erase(it);
      else
        ++it;
    }
  };
  pruneMissingStrips(pluginFingerprints_);
  pruneMissingStrips(instrumentEditors_);
  pruneMissingStrips(pluginStateSettleUntilMs_);
  // Only cancel any remaining queued startup loads and clear the persisted
  // session version identity once the restore was accepted (if rejected,
  // existing strips continue loading untouched). The new identity will be
  // persisted in ProjectRestoreService's callbacks.finished after
  // saveAllStripsToDB() writes matching strip rows.
  cancelStartupPluginQueue();
  clearActiveVersionIdentity();
  undoManager_.clear();
  if (!result.restoredTopology)
    mixer_.syncStripsToInstruments(masterList_);
  if (!result.generatedLibraries.empty()) {
    // An old version's strips became chairs and layers in generated
    // libraries. Fill in the maps their patches use, then show the libraries.
    juce::StringArray names;
    for (const auto &name : result.generatedLibraries)
      names.add(juce::String(name));
    pushLogMessage("<b>[Restore]</b> This version predates chairs. Its strips now use chairs and "
                   "these libraries: " + names.joinIntoString(", "));
    migrateLibraryMaps();
    refreshLiveLibraryMaps();
    if (auto *repository = db_.getLibraryRoutingRepository())
      catalogMapSnapshot_ = mapDefinitions(repository->listMaps());
    pushLibraryCatalogHistory();
    pushLayerCatalog();
    pushLibraryMaps();
    pushLibraryLayerStatus();
  }
  reportInexactChairRouting(result.inexactChairRouting);
  pushMixerState(false);
  pushGroupBusState();
  pushMasterAudioState();
  pushChairState();
  return true;
}

bool MainComponent::loadStoredVersion(const versioning::VersionId &versionId,
                                      const versioning::BranchId &branchId,
                                      bool selectBranchWhenDetached) {
  if (!versionStore_)
    return false;

  const auto version = versionStore_->getVersion(versionId);
  const auto state =
      version ? versionStore_->getState(version->stateHash) : std::nullopt;
  const auto branch = versionStore_->getStorage().getBranch(branchId);
  if (!version || !state || !branch)
    return false;

  if (!applyVersionState(*state))
    return false;

  const bool versionIsHead = branch->second == versionId;
  isDetached_ = !versionIsHead;
  currentVersionId_ = versionId;

  const bool selectBranch = versionIsHead || selectBranchWhenDetached;
  if (selectBranch) {
    currentBranchId_ = branchId;
    stateManager_.setCurrentBranchId(branchId);
    stateManager_.setConfigName(juce::String(branch->first));
  }
  // Do not persist last_branch_id/last_version_id here while
  // ProjectRestoreService is still loading asynchronously; callbacks.finished
  // persists the identity right after saveAllStripsToDB() commits matching
  // strip rows. If the restore already completed synchronously (0 plugins),
  // persist now.
  if (!projectRestoreService_ || !projectRestoreService_->isLoading())
    persistActiveVersionIdentity();

  const bool needsRoutingUpgrade =
      versionIsHead && state->routingState.schemaVersion == 0;
  if (needsRoutingUpgrade) {
    stateManager_.markDirty();
    broadcastMessage("setDirtyState", true);
  } else {
    stateManager_.clearDirty();
    undoManager_.markSavePoint();
    broadcastMessage("setDirtyState", false);
  }
  scheduleStateRebuild(); // Deliberately a no-op for a detached version.
  // Whatever the open Dorico project was saved with, this isn't known to be
  // it; restoreDoricoProject sets it again when it loaded exactly that.
  projectTemplate_.reset();
  broadcastTemplateDirty(); // the bridge-map callback during the load used the old one

  pushBranches();
  pushDagHistory();
  if (selectBranch)
    broadcastMessage("setCurrentBranch", juce::String(branchId));
  pushCurrentVersion();
  if (selectBranch)
    pushConfigStatus();
  return true;
}

bool MainComponent::checkoutBranchById(const versioning::BranchId &branchId) {
  if (!versionStore_)
    return false;
  const auto branch = versionStore_->getStorage().getBranch(branchId);
  return branch && loadStoredVersion(branch->second, branchId, true);
}

std::optional<DoricoProjectRecord>
MainComponent::resolveConnectedDoricoProject(
    const std::string &incomingProjectId, bool isEmptyAnnouncement) {
  auto *repo = db_.getDoricoProjectRepository();
  if (!repo)
    return std::nullopt;

  const std::string previousActiveId = activeDoricoProjectId_;
  const bool wasProvisional = activeProjectProvisional_;
  const uint64_t prevProvisionalSeq = provisionalLogActivationSeq_;
  const bool hadBoundSession = activeDoricoSessionId_.has_value();

  (void)doricoLogTracker_.poll();
  const auto connectDoc = doricoLogTracker_.latestDocumentForConnect();
  const uint64_t seq = doricoLogTracker_.activationSequence();
  const bool logUnambiguous = doricoLogTracker_.isFreshlyCreatedDocument() ||
                              doricoLogTracker_.openSessionCount() == 1;
  bool pathIsFresh =
      connectDoc.has_value() && seq != lastConsumedLogActivationSeq_ &&
      logUnambiguous;

  // Dorico's VST3 lifecycle activates the plug-in and announces <new project>
  // (empty identity) before calling setState() with the .dorico file's real
  // identity on the SAME TCP connection.
  //
  // 1) If setState() arrives with a non-empty projectId that differs from a
  //    provisional row just minted by the pre-setState() announcement, drop
  //    the provisional row so it leaves no orphan and doesn't squat on
  //    filePath, then resolve incomingProjectId cleanly.
  if (!incomingProjectId.empty() && !previousActiveId.empty() &&
      incomingProjectId != previousActiveId && wasProvisional) {
    repo->remove(previousActiveId);
    activeDoricoProjectId_.clear();
    activeProjectProvisional_ = false;
    provisionalLogActivationSeq_ = 0;
    if (connectDoc && seq == prevProvisionalSeq && logUnambiguous)
      pathIsFresh = true;
  }

  // 2) If the pre-setState() announcement ran before Opening file flushed to
  //    application.log (minting an untitled provisional row) and setState()
  //    now sees a fresh path belonging to an existing project, drop the
  //    untitled provisional row so path re-binding matches the real project.
  if (incomingProjectId.empty() && !activeDoricoProjectId_.empty() &&
      wasProvisional && pathIsFresh && connectDoc &&
      !connectDoc->filePath.empty() && !connectDoc->isNewFromTemplate) {
    if (const auto prov = repo->findById(activeDoricoProjectId_);
        prov && prov->filePath.empty()) {
      if (const auto existingByPath = repo->findByFilePath(connectDoc->filePath);
          existingByPath && existingByPath->projectId != activeDoricoProjectId_) {
        repo->remove(activeDoricoProjectId_);
        activeDoricoProjectId_.clear();
        activeProjectProvisional_ = false;
        provisionalLogActivationSeq_ = 0;
      }
    }
  }

  // Only treat an incoming projectId as a stale template ID to discard when
  // Dorico JUST created a new-from-template session (lastCreatedDocId_ set) AND
  // the incoming ID does not already belong to a known saved project on disk.
  // This prevents an unrelated open untitled score from ever throwing away a
  // reconnecting saved project's ID (or duplicating an untitled score on restart).
  bool incomingOwnsSavedPath = false;
  if (!incomingProjectId.empty()) {
    if (const auto existing = repo->findById(incomingProjectId);
        existing && !existing->filePath.empty()) {
      incomingOwnsSavedPath = true;
    }
  }
  const bool dropIncomingForTemplate =
      pathIsFresh && doricoLogTracker_.isFreshlyCreatedDocument() &&
      connectDoc && connectDoc->isNewFromTemplate && !incomingOwnsSavedPath;

  // 3) If setState() arrives on the SAME live connection with an empty
  //    projectId (legacy 2-/4-field .dorico file), reuse the projectId that
  //    the pre-setState() announcement on this connection just resolved,
  //    instead of minting a duplicate "Untitled Dorico Project".
  std::string effectiveIncomingId =
      dropIncomingForTemplate ? std::string() : incomingProjectId;
  if (effectiveIncomingId.empty() && !activeDoricoProjectId_.empty() &&
      !dropIncomingForTemplate) {
    effectiveIncomingId = activeDoricoProjectId_;
  }

  ProjectConnectionInput input;
  input.incomingProjectId = effectiveIncomingId;
  input.pathIsFresh = pathIsFresh;
  // Connect time never forks or renames a known projectId: async log lag
  // (e.g. another score still logged as active) must not hijack an existing ID.
  // Forking/renaming runs only on a confirmed same-session Saving document.
  input.allowForkOrRename = false;
  if (connectDoc && !dropIncomingForTemplate && !connectDoc->isNewFromTemplate) {
    input.activeFilePath = connectDoc->filePath;
    input.activeDisplayName = connectDoc->displayName;
  }

  const auto resolved = repo->resolveAndUpsertConnection(input);
  const bool reusedSameActiveProject =
      !previousActiveId.empty() &&
      resolved.record.projectId == previousActiveId;
  activeDoricoProjectId_ = resolved.record.projectId;
  if (isEmptyAnnouncement &&
      resolved.kind == ProjectConnectionResolution::Kind::CreatedNew) {
    activeProjectProvisional_ = true;
    provisionalLogActivationSeq_ = (connectDoc && pathIsFresh) ? seq : 0;
  } else if (!isEmptyAnnouncement || !reusedSameActiveProject) {
    activeProjectProvisional_ = false;
    provisionalLogActivationSeq_ = 0;
  }
  if (connectDoc && pathIsFresh)
    lastConsumedLogActivationSeq_ = seq;

  // Bind the Dorico document session ID when this log session belongs to the
  // connected project, or keep an existing session binding when reusing the
  // same project across pre-setState() and setState() announcements.
  if (reusedSameActiveProject && hadBoundSession &&
      doricoLogTracker_.documentForSession(*activeDoricoSessionId_)
          .has_value()) {
    // Keep activeDoricoSessionId_ and lastHandledRealSaveSeq_ intact.
  } else if (connectDoc &&
      ((!resolved.record.filePath.empty() &&
        connectDoc->filePath == resolved.record.filePath) ||
       (pathIsFresh && resolved.record.filePath.empty() &&
        connectDoc->filePath.empty()))) {
    activeDoricoSessionId_ = connectDoc->sessionId;
    lastHandledRealSaveSeq_ =
        doricoLogTracker_.realSaveSequenceForSession(connectDoc->sessionId);
  } else {
    activeDoricoSessionId_.reset();
    lastHandledRealSaveSeq_ = doricoLogTracker_.totalRealSaveSequence();
  }

  if (resolved.kind == ProjectConnectionResolution::Kind::ReboundByPath) {
    pushLogMessage("<b>[Project]</b> Re-linked Dorico project by file path: " +
                   juce::String(resolved.record.displayName));
  }
  return resolved.record;
}

void MainComponent::pollActiveDoricoDocument() {
  if (!doricoConnected_ || activeDoricoProjectId_.empty())
    return;
  // Always poll, and never return early on poll()'s boolean return — another
  // code path (e.g. handleDoricoSaveRequest or startup) may have already
  // consumed the log bytes into doricoLogTracker_.
  (void)doricoLogTracker_.poll();
  auto *repo = db_.getDoricoProjectRepository();
  if (!repo)
    return;
  const auto current = repo->findById(activeDoricoProjectId_);
  if (!current)
    return;

  if (activeDoricoSessionId_.has_value()) {
    // Watch ONLY the connected project's own Dorico document session.
    // Opening or focusing a different reference score in Dorico changes
    // activeDocId_, NOT this session's path, so it is safely ignored.
    const auto sessionDoc =
        doricoLogTracker_.documentForSession(*activeDoricoSessionId_);
    if (!sessionDoc || sessionDoc->filePath.empty() ||
        sessionDoc->filePath == current->filePath) {
      return;
    }

    const bool wasUntitled = current->filePath.empty();
    ProjectConnectionInput input;
    input.incomingProjectId = activeDoricoProjectId_;
    input.activeFilePath = sessionDoc->filePath;
    input.activeDisplayName = sessionDoc->displayName;
    input.pathIsFresh = true;
    // First save of an untitled project fills in its missing path; Save As on
    // an already-saved project forks/renames cleanly.
    input.allowForkOrRename = !wasUntitled;

    const auto prevId = activeDoricoProjectId_;
    const auto resolved = repo->resolveAndUpsertConnection(input);
    activeDoricoProjectId_ = resolved.record.projectId;
    lastConsumedLogActivationSeq_ = doricoLogTracker_.activationSequence();

    if (resolved.kind == ProjectConnectionResolution::Kind::ForkedCopy &&
        resolved.record.projectId != prevId) {
      pushLogMessage("<b>[Project]</b> Detected Save As (\"" +
                     juce::String(resolved.record.displayName) +
                     "\" from \"" + juce::String(resolved.forkedFromName) +
                     "\"); assigned a new project ID");
      repo->recordProjectState(resolved.record.projectId, currentBranchId_,
                               currentVersionId_,
                               branchNameOf(currentBranchId_).toStdString(),
                               /*clearPending=*/false);
      pushConfigStatus();
    } else if (resolved.kind ==
               ProjectConnectionResolution::Kind::RenamedExisting) {
      pushLogMessage("<b>[Project]</b> Updated Dorico project path: " +
                     juce::String(resolved.record.displayName));
    }
    pushDoricoProjects();
    return;
  }

  // No session ID was bound at connect time (e.g. connect beat the log flush).
  // Bind to a matching path or fill a missing path ONLY when the log session is
  // unambiguous (freshly created session or sole open Dorico document).
  const uint64_t seq = doricoLogTracker_.activationSequence();
  if (seq == lastConsumedLogActivationSeq_)
    return;
  const auto doc = doricoLogTracker_.latestDocumentForConnect();
  if (!doc || doc->filePath.empty() || doc->isNewFromTemplate)
    return;
  if (!current->filePath.empty()) {
    if (current->filePath == doc->filePath) {
      activeDoricoSessionId_ = doc->sessionId;
      lastConsumedLogActivationSeq_ = seq;
    }
    return;
  }
  if (!doricoLogTracker_.isFreshlyCreatedDocument() &&
      doricoLogTracker_.openSessionCount() != 1) {
    return;
  }

  ProjectConnectionInput input;
  input.incomingProjectId = activeDoricoProjectId_;
  input.activeFilePath = doc->filePath;
  input.activeDisplayName = doc->displayName;
  input.pathIsFresh = true;
  input.allowForkOrRename = false;
  const auto resolved = repo->resolveAndUpsertConnection(input);
  lastConsumedLogActivationSeq_ = seq;
  if (resolved.record.filePath == doc->filePath) {
    activeDoricoSessionId_ = doc->sessionId;
    pushDoricoProjects();
  }
}

void MainComponent::restoreDoricoProject(
    const std::string &legacyBranchName,
    const versioning::BranchId &savedBranchId,
    const versioning::VersionId &savedVersionId,
    const std::string &projectId) {
  if (metronomeHealth_.reset())
    pushMetronomeStatus();
  if (!versionStore_ || !projectRestoreReady_) {
    pendingDoricoProject_ = DoricoProjectRequest{
        legacyBranchName, savedBranchId, savedVersionId, projectId};
    return;
  }
  const DoricoProjectRequest request{legacyBranchName, savedBranchId,
                                     savedVersionId, projectId};
  unresolvedProject_.reset();
  preReassignmentRequest_.reset();

  const bool isEmptyAnnouncement = legacyBranchName.empty() &&
                                   savedBranchId.empty() &&
                                   savedVersionId.empty();
  const auto projectRecord =
      resolveConnectedDoricoProject(projectId, isEmptyAnnouncement);
  const juce::String projectName =
      projectRecord ? juce::String(projectRecord->displayName) : juce::String();
  auto *projectRepo = db_.getDoricoProjectRepository();

  RestoreReportInput report;
  report.projectName = projectName;
  report.savedBranchName = juce::String(legacyBranchName);
  const auto keepProjectIdentity = [&](RestoreOutcome outcome, const juce::String &error,
                                       bool retryAfterEdits = false) {
    // Dorico keeps the project's own identity (pushConfigStatus and Dorico
    // saves echo it) until the user picks a setup, so the original link
    // isn't overwritten with whatever Fiddle happens to have loaded.
    unresolvedProject_ = request;
    projectTemplate_.reset();
    broadcastTemplateDirty();
    report.outcome = outcome;
    report.branchName = branchNameOf(currentBranchId_);
    report.error = error;
    report.retryAfterEdits = retryAfterEdits;
    const auto built = buildRestoreReport(report);
    pushLogMessage("<span style=\"color: #fbbf24\"><b>[Project]</b> " +
                   restoreReportText(built) + "</span>");
    setRestoreReport(built);
    pushConfigStatus();
    pushDoricoProjects();
  };

  // 1. Check for a pending branch/version move queued for this Dorico project.
  if (projectRecord && projectRecord->hasPendingMove()) {
    const auto resolvePending =
        [this](const std::string &b, const std::string &v)
            -> std::optional<std::pair<std::string, std::string>> {
      auto t = versionStore_->resolveProjectRestoreTarget(b, v, "");
      if (!t)
        return std::nullopt;
      return std::make_pair(t->branchId, t->versionId);
    };
    const auto isAncestorFn = [this](const std::string &anc,
                                     const std::string &desc) {
      return versionStore_->isAncestor(anc, desc);
    };

    auto eval = evaluatePendingMove(*projectRecord, savedBranchId, savedVersionId,
                                    resolvePending, isAncestorFn);

    if (eval.action == PendingMoveEvaluation::Action::SupersededByDescendant ||
        eval.action == PendingMoveEvaluation::Action::StaleTarget) {
      // Either the user already edited/saved a descendant in Fiddle after the
      // move, or the target branch/version was deleted. Clear the pending move
      // and fall through to normal resolution of the announced identity.
      if (projectRepo && !activeDoricoProjectId_.empty())
        projectRepo->clearPendingMove(activeDoricoProjectId_);
    } else if (eval.action == PendingMoveEvaluation::Action::Apply ||
               eval.action == PendingMoveEvaluation::Action::AlreadyOnTarget) {
      // Derive the revert target from the project's saved .dorico identity:
      // on a reconnect carrying the already-moved target, OR after reapplying
      // a playback template (which announces an empty identity), read the
      // original identity from projectRecord->last* instead of clobbering it.
      const bool hasAnnouncedIdentity =
          !legacyBranchName.empty() || !savedBranchId.empty() ||
          !savedVersionId.empty();
      const bool useStoredLastIdentity =
          (eval.action == PendingMoveEvaluation::Action::AlreadyOnTarget ||
           !hasAnnouncedIdentity) &&
          (!projectRecord->lastBranchId.empty() ||
           !projectRecord->lastVersionId.empty() ||
           !projectRecord->savedBranchName.empty());
      const DoricoProjectRequest revertCandidate =
          useStoredLastIdentity
              ? DoricoProjectRequest{projectRecord->savedBranchName,
                                     projectRecord->lastBranchId,
                                     projectRecord->lastVersionId,
                                     activeDoricoProjectId_}
              : request;
      const bool originalExists =
          (!revertCandidate.legacyBranchName.empty() ||
           !revertCandidate.branchId.empty() ||
           !revertCandidate.versionId.empty()) &&
          (revertCandidate.branchId != eval.targetBranchId ||
           revertCandidate.versionId != eval.targetVersionId) &&
          versionStore_
              ->resolveProjectRestoreTarget(revertCandidate.branchId,
                                            revertCandidate.versionId,
                                            revertCandidate.legacyBranchName)
              .has_value();

      if (eval.targetBranchId != currentBranchId_ ||
          eval.targetVersionId != currentVersionId_) {
        if (stateManager_.isDirty()) {
          const auto versionBefore = currentVersionId_;
          if (!saveConfig()) {
            keepProjectIdentity(
                RestoreOutcome::notSwitched,
                "your unsaved Fiddle changes couldn't be saved first", true);
            return;
          }
          if (currentVersionId_ != versionBefore)
            report.savedEditsBranch = branchNameOf(currentBranchId_);
          eval = evaluatePendingMove(*projectRecord, savedBranchId, savedVersionId,
                                     resolvePending, isAncestorFn);
          if (eval.action != PendingMoveEvaluation::Action::Apply &&
              eval.action != PendingMoveEvaluation::Action::AlreadyOnTarget) {
            if (projectRepo && !activeDoricoProjectId_.empty())
              projectRepo->clearPendingMove(activeDoricoProjectId_);
            // Fall through to normal restore below.
          }
        }
      }

      if (eval.action == PendingMoveEvaluation::Action::Apply ||
          eval.action == PendingMoveEvaluation::Action::AlreadyOnTarget) {
        if (eval.targetBranchId != currentBranchId_ ||
            eval.targetVersionId != currentVersionId_) {
          if (!loadStoredVersion(eval.targetVersionId, eval.targetBranchId,
                                 true)) {
            keepProjectIdentity(
                RestoreOutcome::notSwitched,
                "its reassigned version couldn't be loaded");
            return;
          }
        }
        if (originalExists)
          preReassignmentRequest_ = revertCandidate;
        if (eval.action == PendingMoveEvaluation::Action::Apply &&
            hasAnnouncedIdentity && projectRepo &&
            !activeDoricoProjectId_.empty()) {
          // Record the saved identity the .dorico file still carries; keep
          // pending_* intact until Dorico actually saves (or Fiddle saves a
          // descendant). Skipped when announced identity is empty (e.g. after
          // reapplying a playback template) so last_* is preserved.
          projectRepo->recordProjectState(
              activeDoricoProjectId_, savedBranchId, savedVersionId,
              legacyBranchName, /*clearPending=*/false);
        }

        // Preserve the project's embedded template lines from its original saved
        // version, and warn explicitly if the target version's chairs or bridge
        // maps differ (even when the target template is globally installed).
        const auto savedTemplate =
            !revertCandidate.versionId.empty()
                ? templateLinesForVersion(revertCandidate.versionId)
                : std::nullopt;
        projectTemplate_ = savedTemplate;
        broadcastTemplateDirty();

        report.outcome = RestoreOutcome::reassigned;
        report.savedBranchName = juce::String(revertCandidate.legacyBranchName);
        if (report.savedBranchName.isEmpty() && !revertCandidate.branchId.empty())
          report.savedBranchName = branchNameOf(revertCandidate.branchId);
        report.branchName = branchNameOf(eval.targetBranchId);
        report.canRevertReassignment = originalExists;
        report.changes = environmentChangesSince(eval.targetVersionId);
        if (savedTemplate && *savedTemplate != chairTemplateLines()) {
          report.changes.push_back(
              "Chairs or bridge maps changed from this project's saved setup — "
              "reapply Fiddle's playback template in Dorico.");
        }
        const auto built = buildRestoreReport(report);
        pushLogMessage("<b>[Project]</b> " + restoreReportText(built));
        setRestoreReport(built);
        pushConfigStatus();
        pushDoricoProjects();
        return;
      }
    }
  }

  // 2. Brand-new Dorico project (no saved Fiddle branch/version yet).
  if (legacyBranchName.empty() && savedBranchId.empty() &&
      savedVersionId.empty()) {
    // Only record current branch/version if this project has no recorded
    // version yet: Dorico sends an empty <new project> announcement before
    // setState() on every open, so avoid flashing an existing project onto the
    // wrong DAG node before setState() restores its real version.
    if (projectRepo && !activeDoricoProjectId_.empty() &&
        !currentVersionId_.empty() &&
        (!projectRecord || projectRecord->lastVersionId.empty())) {
      projectRepo->recordProjectState(
          activeDoricoProjectId_, currentBranchId_, currentVersionId_,
          branchNameOf(currentBranchId_).toStdString(), /*clearPending=*/false);
    }
    pushConfigStatus();
    pushDoricoProjects();
    return;
  }

  auto target = versionStore_->resolveProjectRestoreTarget(
      savedBranchId, savedVersionId, legacyBranchName);
  if (!target) {
    if (projectRepo && !activeDoricoProjectId_.empty()) {
      projectRepo->recordProjectState(activeDoricoProjectId_, savedBranchId,
                                      savedVersionId, legacyBranchName,
                                      /*clearPending=*/false);
    }
    keepProjectIdentity(RestoreOutcome::notFound, {});
    return;
  }

  const auto recordConnectedTarget = [&](const versioning::ProjectRestoreTarget &t) {
    if (projectRepo && !activeDoricoProjectId_.empty()) {
      const auto resolvedName = branchNameOf(t.branchId).toStdString();
      projectRepo->recordProjectState(
          activeDoricoProjectId_, t.branchId, t.versionId,
          resolvedName.empty() ? legacyBranchName : resolvedName,
          /*clearPending=*/false);
    }
  };

  if (target->branchId == currentBranchId_ &&
      target->versionId == currentVersionId_) {
    // The native plug-in announces its saved identity again after every TCP
    // reconnect. Do not reload the mixer and discard unsaved edits when it is
    // already attached to that same project version. A fallback (the saved
    // version is gone, or only the branch name was saved) is still reported;
    // a banner about an earlier unresolved setup no longer applies.
    if (target->match != versioning::ProjectRestoreTarget::Match::ExactVersion) {
      report.outcome = target->match == versioning::ProjectRestoreTarget::Match::BranchId
                           ? RestoreOutcome::newerOnBranch
                           : RestoreOutcome::byBranchName;
      report.branchName = branchNameOf(target->branchId);
      setRestoreReport(buildRestoreReport(report));
    } else if (const auto changes = environmentChangesSince(target->versionId);
               !changes.empty() && changesKey(target->versionId, changes) != dismissedChanges_) {
      // Already loaded (say, after restarting Fiddle), but something it
      // depends on changed since the project was saved. Not again on a
      // reconnect if the user dismissed this same list.
      report.outcome = RestoreOutcome::exact;
      report.branchName = branchNameOf(target->branchId);
      report.changes = changes;
      const auto built = buildRestoreReport(report);
      pushLogMessage("<b>[Project]</b> " + restoreReportText(built));
      setRestoreReport(built);
    } else if (restoreReport_["action"].toString().isNotEmpty()) {
      setRestoreReport({});
    } else if (const auto *stale = restoreReport_["changes"].getArray(); stale && !stale->isEmpty()) {
      setRestoreReport(withoutChanges(restoreReport_));
    }
    projectTemplate_ = target->match == versioning::ProjectRestoreTarget::Match::ExactVersion
                           ? templateLinesForVersion(target->versionId)
                           : std::nullopt;
    broadcastTemplateDirty();
    recordConnectedTarget(*target);
    pushConfigStatus();
    pushDoricoProjects();
    return;
  }

  // Switching versions replaces the mixer and clears Undo, so unsaved edits
  // are saved as a version first rather than lost.
  if (stateManager_.isDirty()) {
    const auto versionBefore = currentVersionId_;
    if (!saveConfig()) {
      keepProjectIdentity(RestoreOutcome::notSwitched,
                          "your unsaved Fiddle changes couldn't be saved first", true);
      return;
    }
    if (currentVersionId_ != versionBefore)
      report.savedEditsBranch = branchNameOf(currentBranchId_);
    // A save on the target's branch moves its head.
    target = versionStore_->resolveProjectRestoreTarget(savedBranchId, savedVersionId,
                                                        legacyBranchName);
    if (!target) {
      keepProjectIdentity(RestoreOutcome::notFound, {});
      return;
    }
  }

  if (!loadStoredVersion(target->versionId, target->branchId, true)) {
    keepProjectIdentity(RestoreOutcome::notSwitched, "its saved version couldn't be loaded");
    return;
  }

  // The project has its own copy of the template it was saved with; only an
  // exact restore knows which one that is.
  if (target->match == versioning::ProjectRestoreTarget::Match::ExactVersion) {
    projectTemplate_ = templateLinesForVersion(target->versionId);
    broadcastTemplateDirty();
    report.changes = environmentChangesSince(target->versionId);
  }
  recordConnectedTarget(*target);
  report.outcome = target->match == versioning::ProjectRestoreTarget::Match::ExactVersion
                       ? RestoreOutcome::exact
                   : target->match == versioning::ProjectRestoreTarget::Match::BranchId
                       ? RestoreOutcome::newerOnBranch
                       : RestoreOutcome::byBranchName;
  report.branchName = branchNameOf(target->branchId);
  const auto built = buildRestoreReport(report);
  pushLogMessage("<b>[Project]</b> " + restoreReportText(built));
  setRestoreReport(built);
  pushConfigStatus();
  pushDoricoProjects();
}

void MainComponent::revertProjectReassignment() {
  if (!preReassignmentRequest_)
    return;
  const auto original = *preReassignmentRequest_;
  preReassignmentRequest_.reset();
  if (auto *repo = db_.getDoricoProjectRepository();
      repo && !activeDoricoProjectId_.empty()) {
    repo->clearPendingMove(activeDoricoProjectId_);
  }
  restoreDoricoProject(original.legacyBranchName, original.branchId,
                       original.versionId, activeDoricoProjectId_);
}

void MainComponent::noteUserChoseSetupForConnectedProject() {
  if (!doricoConnected_ || activeDoricoProjectId_.empty())
    return;
  preReassignmentRequest_.reset();
  if (auto *repo = db_.getDoricoProjectRepository()) {
    if (auto rec = repo->findById(activeDoricoProjectId_);
        rec && rec->hasPendingMove()) {
      repo->clearPendingMove(activeDoricoProjectId_);
    }
  }
  if (restoreReport_["kind"].toString() == "reassigned")
    setRestoreReport({});
  pushDoricoProjects();
}

juce::String MainComponent::changesKey(const versioning::VersionId &versionId,
                                       const std::vector<juce::String> &changes) {
  juce::String key(versionId);
  for (const auto &change : changes) key << '\n' << change;
  return key;
}

juce::String MainComponent::branchNameOf(const versioning::BranchId &branchId) const {
  if (!versionStore_ || branchId.empty())
    return {};
  const auto branch = versionStore_->getStorage().getBranch(branchId);
  return branch ? juce::String(branch->first) : juce::String();
}

void MainComponent::bindUnresolvedProject() {
  if (!unresolvedProject_) {
    // A later choice while the "now uses" banner is up keeps it accurate.
    if (restoreReport_["kind"].toString() == "boundToCurrent")
      setRestoreReport(boundToCurrentReport(branchNameOf(currentBranchId_)));
    noteUserChoseSetupForConnectedProject();
    return;
  }
  unresolvedProject_.reset();
  setRestoreReport(boundToCurrentReport(branchNameOf(currentBranchId_)));
  noteUserChoseSetupForConnectedProject();
  pushConfigStatus();
}

namespace {
/// A plug-in's details read from its bundle on disk, not Fiddle's scan cache
/// (which keeps neither version nor date), so an update shows even before the
/// next scan. nullopt when the bundle isn't there.
std::optional<ProjectEnvironment::Plugin> pluginOnDisk(const juce::PluginDescription &description,
                                                       bool instrument) {
  const auto path = description.fileOrIdentifier;
  if (!juce::File::isAbsolutePath(path))
    return std::nullopt;
  const juce::File bundle(path);
  if (!bundle.exists())
    return std::nullopt;
  return ProjectEnvironment::Plugin{description.name, description.manufacturerName,
                                    bundle.getVersion(),
                                    bundle.getLastModificationTime().toMilliseconds(), path,
                                    instrument};
}

// The scripts the layers run, by name: the text each one loaded, which is
// the version's saved copy when it has one (docs/lua-scripts.md). Loaded
// scripts only: an unloaded placeholder names a missing file.
std::map<juce::String, ProjectEnvironment::Script> runningScripts(MixerModel &mixer) {
  std::map<juce::String, ProjectEnvironment::Script> scripts;
  for (auto *strip : mixer.getAllStrips()) {
    auto lock = strip->lockMidiState();
    for (const auto &lua : strip->luaPlugins) {
      const auto name = juce::String(lua->meta().name);
      if (!lua->isLoaded() || name.isEmpty() || scripts.count(name))
        continue;
      const auto &source = lua->source();
      scripts[name] = {juce::String(lua->filePath()),
                       ProjectEnvironment::fingerprintOf(
                           juce::String::fromUTF8(source.data(), static_cast<int>(source.size())))};
    }
  }
  return scripts;
}
} // namespace

ProjectEnvironment MainComponent::captureEnvironment() {
  ProjectEnvironment environment;
  if (auto *app = juce::JUCEApplicationBase::getInstance())
    environment.appVersion = app->getApplicationVersion();
  if (auto *device = deviceManager.getCurrentAudioDevice())
    environment.sampleRate = device->getCurrentSampleRate();
  std::set<int> instrumentUids;
  std::vector<juce::PluginDescription> effects;
  for (auto *strip : mixer_.getAllStrips()) {
    // The instrument the layer is set to, including one still loading.
    if (const auto uid = strip->requestedPluginUid() != 0 ? strip->requestedPluginUid() : strip->pluginUid; uid != 0)
      instrumentUids.insert(uid);
    for (auto &description : strip->audioEngine().insertDescriptions())
      effects.push_back(std::move(description));
  }
  environment.scripts = runningScripts(mixer_);
  for (auto *bus : mixer_.getAllBuses())
    for (auto &description : bus->audioEngine().insertDescriptions())
      effects.push_back(std::move(description));
  for (auto &description : mixer_.masterAudio().insertDescriptions())
    effects.push_back(std::move(description));
  for (const auto &description : pluginScanner_.getKnownPluginList().getTypes())
    if (instrumentUids.count(description.uniqueId))
      if (const auto plugin = pluginOnDisk(description, true))
        environment.plugins[description.uniqueId] = *plugin;
  for (const auto &description : effects)
    if (description.uniqueId != 0 && !environment.plugins.count(description.uniqueId))
      if (const auto plugin = pluginOnDisk(description, false))
        environment.plugins[description.uniqueId] = *plugin;
  return environment;
}

void MainComponent::recordEnvironment(const versioning::VersionId &versionId) {
  if (versionId.empty())
    return;
  db_.saveSetting("environment." + versionId,
                  juce::JSON::toString(captureEnvironment().toJson(), true).toStdString());
  // The record now reflects what's installed: a later change is news again,
  // even if it reads like a list the user dismissed before.
  dismissedChanges_.clear();
}

std::vector<juce::String> MainComponent::environmentChangesSince(const versioning::VersionId &versionId) {
  const auto stored = versionId.empty() ? std::string() : db_.loadSetting("environment." + versionId, "");
  const auto saved = stored.empty() ? std::nullopt
                                    : ProjectEnvironment::fromJson(juce::JSON::parse(juce::String(stored)));
  if (!saved)
    return {};
  // Now, for the same plug-ins, read from disk. A plug-in whose bundle moved
  // is found again by its ID in the scan.
  ProjectEnvironment now;
  if (auto *app = juce::JUCEApplicationBase::getInstance())
    now.appVersion = app->getApplicationVersion();
  if (auto *device = deviceManager.getCurrentAudioDevice())
    now.sampleRate = device->getCurrentSampleRate();
  for (const auto &[uid, plugin] : saved->plugins) {
    juce::PluginDescription description;
    description.name = plugin.name;
    description.manufacturerName = plugin.manufacturer;
    description.fileOrIdentifier = plugin.path;
    auto found = pluginOnDisk(description, plugin.instrument);
    if (!found)
      for (const auto &known : pluginScanner_.getKnownPluginList().getTypes())
        if (known.uniqueId == uid && (found = pluginOnDisk(known, plugin.instrument)))
          break;
    if (found)
      now.plugins[uid] = *found;
  }
  // Scripts as the layers run them: a version with saved copies runs what
  // it saved, so only an older version, which loads the file, can differ.
  now.scripts = runningScripts(mixer_);
  return environmentChanges(*saved, now);
}

void MainComponent::setRestoreReport(const juce::var &report) {
  restoreReport_ = report;
  broadcastMessage("setRestoreReport", report);
}

MainComponent::~MainComponent() {
  const auto shutdownStart = std::chrono::steady_clock::now();
  auto shutdownPhase = shutdownStart;
  const auto shutdownLogFile =
      FiddleConfig::getAppDataDir().getChildFile("last-shutdown.log");
  shutdownLogFile.replaceWithText("");
  const auto logShutdown = [&](const juce::String &label) {
    const auto now = std::chrono::steady_clock::now();
    const auto phaseMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                             now - shutdownPhase)
                             .count();
    const auto totalMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                             now - shutdownStart)
                             .count();
    shutdownPhase = now;
    const juce::String line = "[Shutdown] " + label + " (" +
                              juce::String(phaseMs) + "ms, total " +
                              juce::String(totalMs) + "ms)";
    std::cerr << line << std::endl;
    shutdownLogFile.appendText(line + "\n");
  };

  stopTimer();
  cancelStartupPluginQueue();
  if (startupBackgroundCancel_)
    startupBackgroundCancel_->store(true, std::memory_order_relaxed);
  startupBackgroundPool_.removeAllJobs(true, 10000);
  logShutdown("cancel startup queue + background pool");

  toolWindows_.clear();
  logShutdown("toolWindows.clear");

  agentControlServer_.reset();
  logShutdown("agentControlServer.reset");

  // Stop incoming transport/MIDI callbacks before destroying the render
  // worker they wake.
  server.reset();
  logShutdown("MidiTcpServer.reset");

  renderAheadForMidi_.store(nullptr, std::memory_order_release);
  deviceManager.removeAudioCallback(this);
  renderAhead_.reset();
  logShutdown("audioCallback + renderAhead.reset");

  mixer_.masterAudio().setOnChanged(nullptr);
  std::cerr << "[MainComponent] Destructor Invoked. Saving to SQLite..."
            << std::endl;
  try {
    const bool restoreInFlight =
        projectRestoreService_ && projectRestoreService_->isLoading();
    if (!restoreInFlight) {
      // Only call getStateInformation() on plug-ins whose editor was opened
      // during this session (or whose cached state is empty); untouched
      // restored plug-ins already hold their exact state in cachedPluginState.
      int refreshedInstruments = 0;
      for (auto *strip : mixer_.getAllStrips()) {
        const auto it = instrumentEditors_.find(strip->id);
        const bool editorVisited =
            strip->isEditorVisible() ||
            (it != instrumentEditors_.end() && it->second.seen);
        if (editorVisited ||
            (strip->pluginUid != 0 && strip->cachedPluginState().isEmpty())) {
          strip->refreshPluginStateCache();
          ++refreshedInstruments;
        }
        strip->audioEngine().captureVisitedEditorStateCaches();
      }
      mixer_.masterAudio().captureVisitedEditorStateCaches();
      logShutdown("capture visited editor states (" +
                  juce::String(refreshedInstruments) + " instruments)");
    }
    saveAllStripsToDB(false);
    if (!restoreInFlight)
      persistActiveVersionIdentity();
    logShutdown("saveAllStripsToDB");
    std::cerr << "[MainComponent] State saved successfully to SQLite"
              << std::endl;
  } catch (const std::exception &e) {
    std::cerr << "[MainComponent] Exception during save: " << e.what()
              << std::endl;
  }

  // Persist history window geometry + visibility on quit.
  if (historyWindow_) {
    fiddle::WindowSettings ws;
    ws.windowId = "history";
    auto bounds = historyWindow_->getBounds();
    ws.x = bounds.getX();
    ws.y = bounds.getY();
    ws.width = bounds.getWidth();
    ws.height = bounds.getHeight();
    ws.visible = historyWindow_->isVisible();
    db_.saveWindowSettings(ws);
  }

  // Persist library manager window geometry on quit.
  if (libraryManagerWindow_) {
    fiddle::WindowSettings ws;
    ws.windowId = "library";
    auto bounds = libraryManagerWindow_->getBounds();
    ws.x = bounds.getX();
    ws.y = bounds.getY();
    ws.width = bounds.getWidth();
    ws.height = bounds.getHeight();
    ws.visible = libraryManagerWindow_->isVisible();
    db_.saveWindowSettings(ws);
  }

  audioSettings_.reset();
  jsTestBridge_.reset();
  logShutdown("window geometry + jsTestBridge.reset (entering member dtors)");
}

void MainComponent::scanPersistedExpressionMapSources() {
  const auto saved = juce::JSON::parse(
      juce::String(db_.loadSetting("expression_map_source_dirs", "[]")));
  if (!saved.isArray())
    return;
  for (const auto &item : *saved.getArray()) {
    const juce::File directory(item.toString());
    if (directory.isDirectory())
      xmapLibrary_.scanDirectory(directory);
  }
}

void MainComponent::rememberExpressionMapSourceDirectory(
    const juce::File &directory) {
  if (!directory.isDirectory())
    return;
  const auto path = directory.getFullPathName();
  auto saved = juce::JSON::parse(
      juce::String(db_.loadSetting("expression_map_source_dirs", "[]")));
  juce::Array<juce::var> directories;
  if (saved.isArray())
    directories = *saved.getArray();
  for (const auto &item : directories)
    if (item.toString() == path)
      return;
  directories.add(path);
  db_.saveSetting("expression_map_source_dirs",
                  juce::JSON::toString(juce::var(directories), false)
                      .toStdString());
}

void MainComponent::pushUndoState() {
  auto *state = new juce::DynamicObject();
  state->setProperty("canUndo", undoManager_.canUndo());
  state->setProperty("canRedo", undoManager_.canRedo());
  state->setProperty("undoDescription", undoManager_.undoDescription());
  state->setProperty("redoDescription", undoManager_.redoDescription());
  broadcastMessage("setUndoState", juce::var(state));
  pushLibraryLayerStatus();
}

void MainComponent::pushLibraryLayerStatus() {
  auto *repository = db_.getLibraryRoutingRepository();
  if (!repository) return;
  std::map<std::string, int> counts;
  for (const auto &row : repository->listLayers()) ++counts[row.patchId];
  juce::Array<juce::var> status;
  for (const auto &[id, count] : counts) {
    auto *item = new juce::DynamicObject();
    item->setProperty("patchId", juce::String(id));
    item->setProperty("usageCount", count);
    status.add(juce::var(item));
  }
  broadcastMessage("setLibraryLayerStatus", status);
  pushMapUsage();
}

void MainComponent::pushProjectSettings() {
  mixer_.initialiseLegacyChairLevels();
  const auto settings = mixer_.projectSettings();
  auto *state = new juce::DynamicObject();
  state->setProperty("playbackDelayMs", settings.playbackDelayMs);
  juce::Array<juce::var> locks;
  for (const auto &id : settings.lockedChairIds) locks.add(juce::String(id));
  state->setProperty("lockedChairIds", locks);
  auto *levels = new juce::DynamicObject();
  for (const auto &[id, level] : settings.chairLevels) {
    auto *item = new juce::DynamicObject();
    item->setProperty("targetDb", level.targetDb);
    auto *weights = new juce::DynamicObject();
    for (const auto &[strip, weight] : level.weights) weights->setProperty(juce::Identifier(strip), weight);
    item->setProperty("weights", juce::var(weights));
    levels->setProperty(juce::Identifier(id), juce::var(item));
  }
  state->setProperty("chairLevels", juce::var(levels));
  broadcastMessage("setProjectSettings", juce::var(state));
}

void MainComponent::pushMixerState(bool markDirty) {
  if (!webViewBridge_.isLoaded())
    return;
  pushUndoState();
  pushProjectSettings();
  if (markDirty) {
    bool wasDirty = stateManager_.isDirty();
    stateManager_.markDirty();
    broadcastMessage("setDirtyState", true);
    // Notify plugin on first dirty transition (not on every fader drag)
    if (!wasDirty)
      pushConfigStatus();
  }
  auto state = mixer_.toVar();
  std::set<std::string> outOfDateLayerIds;
  if (auto *repository = db_.getLibraryRoutingRepository()) {
    const auto ids = repository->outOfDateLayerIds();
    outOfDateLayerIds.insert(ids.begin(), ids.end());
  }
  if (auto *strips = state.getArray()) {
    for (auto &strip : *strips) {
      if (auto *object = strip.getDynamicObject()) {
        const auto id = object->getProperty("id").toString().toStdString();
        object->setProperty("sourcePatchOutOfDate",
                            outOfDateLayerIds.count(id) != 0);
      }
    }
  }
  broadcastMessage("setMixerState", state);
}

void MainComponent::pushMasterAudioState() {
  if (webViewBridge_.isLoaded())
    broadcastMessage("setMasterAudioState", mixer_.masterAudio().toJson());
}

void MainComponent::pushMixPrintState(const juce::String &errorOverride) {
  if (errorOverride.isNotEmpty()) printErrorOverride_ = errorOverride;
  const auto print = toolWindows_.find("print");
  if (print == toolWindows_.end()) return;
  juce::var state;
  if (renderAhead_) {
    state = renderAhead_->mixPrintState();
  } else {
    auto *empty = new juce::DynamicObject();
    empty->setProperty("armed", false);
    empty->setProperty("recording", false);
    empty->setProperty("finalizing", false);
    empty->setProperty("filePath", "");
    empty->setProperty("fileName", "");
    empty->setProperty("sampleRate", 0.0);
    empty->setProperty("samples", static_cast<juce::int64>(0));
    empty->setProperty("durationSeconds", 0.0);
    empty->setProperty("droppedBlocks", static_cast<juce::int64>(0));
    empty->setProperty("droppedSamples", static_cast<juce::int64>(0));
    empty->setProperty("error", "Audio rendering is not running");
    empty->setProperty("format", juce::String::fromUTF8("Stereo WAV · 32-bit float"));
    state = juce::var(empty);
  }
  if (printErrorOverride_.isNotEmpty())
    if (auto *object = state.getDynamicObject())
      object->setProperty("error", printErrorOverride_);
  // Export needs only bus identity, not processor state or the debug feed.
  juce::Array<juce::var> buses;
  for (auto *bus : mixer_.getAllGroupBuses()) {
    auto *item = new juce::DynamicObject();
    item->setProperty("id", bus->id);
    item->setProperty("name", bus->name);
    buses.add(juce::var(item));
  }
  state.getDynamicObject()->setProperty("buses", buses);
  print->second->sendMessage("setMixPrintState", state);
}

void MainComponent::pushMixerMeters() {
  if (!webViewBridge_.isLoaded() || meterUpdatePending_)
    return;
  // No database reads, plug-in program queries, or full-state round trip.
  const auto json = juce::JSON::toString(mixer_.meterLevels(), true);
  meterUpdatePending_ = true;
  juce::Component::SafePointer<MainComponent> safeThis(this);
  webViewBridge_.getMainWebComponent().evaluateJavascript(
      "window.__dispatchFromCpp && window.__dispatchFromCpp({type:'setMixerMeters',data:" + json + "})",
      [safeThis](juce::WebBrowserComponent::EvaluationResult) {
        if (safeThis != nullptr) safeThis->meterUpdatePending_ = false;
      });
}

void MainComponent::pushGroupBusState() {
  if (!webViewBridge_.isLoaded())
    return;
  broadcastMessage("setGroupBusState",
                   juce::JSON::fromString(mixer_.groupBusesToJson()));
  broadcastMessage("setChairBusState",
                   juce::JSON::fromString(mixer_.chairBusesToJson()));
}

void MainComponent::masterAudioChanged() {
  const bool wasDirty = stateManager_.isDirty();
  stateManager_.markDirty();
  if (!wasDirty)
    pushConfigStatus();
  broadcastMessage("setDirtyState", true);
  saveMasterAudioToDB();
  pushMasterAudioState();
  scheduleStateRebuild();
}

void MainComponent::stripAudioChanged(const juce::String &stripId) {
  auto *strip = mixer_.getStrip(stripId);
  if (!strip)
    return;
  mixer_.refreshAudioRouting(); // Pre-fader branches skip the post-fader rack latency.
  db_.saveStripAudio(stripId, strip->audioEngine().snapshotAll());
  auto state = strip->audioEngine().toJson();
  if (auto *object = state.getDynamicObject()) {
    object->setProperty("stripId", stripId);
    object->setProperty("stripName",
                        strip->layerName.isNotEmpty() ? strip->layerName
                                                     : strip->library);
  }
  broadcastMessage("setStripAudioState", state);
  pushMixerState(true);
  scheduleStateRebuild();
}

void MainComponent::groupBusAudioChanged(const juce::String &busId) {
  if (!mixer_.getGroupBus(busId))
    return;
  mixer_.refreshAudioRouting();
  pushGroupBusState();
  pushMixerState(true);
  scheduleStateRebuild();
}

void MainComponent::pushLogMessage(const juce::String &msg, bool isError) {
  juce::DynamicObject::Ptr obj = new juce::DynamicObject();
  obj->setProperty("msg", msg.substring(0, 8192));
  obj->setProperty("isError", isError);
  debugUiFeed_.push("addLogMessage", juce::var(obj.get()));
}

void MainComponent::pushDebugUiBatch() {
  const bool visible = debugWindow_ && debugWindow_->isDebugReady() &&
                       debugWindow_->isVisible() && !debugWindow_->isMinimised();
  debugUiFeed_.setActive(visible);
  const auto now = juce::Time::getMillisecondCounterHiRes();
  if (!visible || now - lastDebugUiPushMs_ < 100.0) return;
  lastDebugUiPushMs_ = now;
  const auto batch = debugUiFeed_.takeBatch();
  if (batch.isVoid()) return;
  const auto json = juce::JSON::toString(batch, true);
  juce::Component::SafePointer<MainComponent> safeThis(this);
  debugWindow_->getWebView().evaluateJavascript(
      "window.__dispatchFromCpp && window.__dispatchFromCpp({type:'setDebugBatch',data:" + json + "})",
      [safeThis](juce::WebBrowserComponent::EvaluationResult result) {
        if (safeThis != nullptr) safeThis->debugUiFeed_.complete(result.getError() == nullptr);
      });
}

void MainComponent::pushEventToWebView(const fiddle::MidiEvent &event) {
  std::string text;
  google::protobuf::TextFormat::PrintToString(event, &text);
  pushLogMessage(juce::String::fromUTF8(text.c_str())
                     .replace("\n", "<br/>")
                     .replace(" ", "&nbsp;"));
}

void MainComponent::pushSubnoteToWebView(const fiddle::Subnote &subnote) {
  // Subnote logging removed — too noisy for the event log.
  juce::ignoreUnused(subnote);
}

void MainComponent::pushToDebugWindow(const juce::String &js) {
  if (debugWindow_ && debugWindow_->isDebugReady()) {
    debugWindow_->evaluateJavascript(js);
  }
}

void MainComponent::showView(const juce::String &viewId) {
  static const std::map<juce::String, juce::String> tools{
      {"print", "Print Audio"}, {"chairs", "Chairs"},
      {"audio-performance", "Audio Performance"}};
  if (const auto spec = tools.find(viewId); spec != tools.end()) {
    auto &window = toolWindows_[viewId];
    if (!window) {
      const auto settings = db_.loadWindowSettings("tool-" + viewId);
      const auto bounds = settings.found ? juce::Rectangle<int>(settings.x, settings.y, settings.width, settings.height)
                                         : juce::Rectangle<int>{};
      window = std::make_unique<ToolWindow>(viewId, spec->second, webViewBridge_.createWebOptions(),
          bounds, viewId == "print" ? 760 : 1040, 780,
          [this, viewId](juce::Rectangle<int> bounds) {
            WindowSettings settings;
            settings.windowId = "tool-" + viewId;
            settings.x = bounds.getX(); settings.y = bounds.getY();
            settings.width = bounds.getWidth(); settings.height = bounds.getHeight();
            settings.visible = false; // Restore geometry, not unsolicited windows at launch.
            db_.saveWindowSettings(settings);
          });
    }
    window->show();
    refreshToolWindow(viewId);
    return;
  }
  if (viewId == "library-manager") {
    showLibraryManagerWindow();
    return;
  }
  if (viewId == "project-history") {
    showHistoryWindow();
    return;
  }
  if (viewId == "settings" || viewId == "audio-settings") {
    showSettings();
    return;
  }

  const std::map<juce::String, juce::String> debugTabs{
      {"timeline", "timeline"}, {"event-log", "eventlog"},
      {"plugins", "plugins"}, {"midi-capture", "capture"}};
  if (const auto found = debugTabs.find(viewId); found != debugTabs.end()) {
    ensureDebugWindow();
    if (debugWindow_) {
      debugWindow_->selectTab(found->second);
      debugWindow_->setMinimised(false);
      debugWindow_->setVisible(true);
      debugWindow_->toFront(true);
      debugWindow_->grabKeyboardFocus();
      saveDebugWindowGeometry();
    }
    return;
  }

  // Mixer-owned panes and dialogs share one typed command, regardless of
  // whether the request came from the native menu or the toolbar directory.
  static const juce::StringArray mixerViews{
      "main", "inspector", "audio-bank"};
  if (!mixerViews.contains(viewId))
    return;
  if (auto *window = findParentComponentOfClass<juce::DocumentWindow>()) {
    window->setMinimised(false);
    window->setVisible(true);
    window->toFront(true);
  }
  if (viewId == "main")
    return;
  auto *message = new juce::DynamicObject();
  message->setProperty("type", "showMixerView");
  message->setProperty("data", viewId);
  const auto json = juce::JSON::toString(juce::var(message));
  webViewBridge_.getMainWebComponent().evaluateJavascript(
      "window.__dispatchFromCpp && window.__dispatchFromCpp(" + json + ")");
}

void MainComponent::refreshToolWindow(const juce::String &id) {
  const auto found = toolWindows_.find(id);
  if (found == toolWindows_.end()) return;
  if (id == "print") pushMixPrintState();
  else if (id == "audio-performance") pushAudioDiagnostics();
  else if (id == "chairs") {
    pushChairState();
    pushUndoState();
    broadcastTemplateDirty();
    pushBridgeMapState();
    if (instrumentBrowser_.isLoaded())
      found->second->sendMessage("setDoricoInstruments",
                                 instrumentBrowser_.getInstrumentsAsVar());
  }
}

void MainComponent::toggleDebugWindow() {
  ensureDebugWindow();
  if (debugWindow_) {
    bool wasVisible = debugWindow_->isVisible();
    bool nowVisible = !wasVisible;
    debugWindow_->setVisible(nowVisible);
    if (nowVisible)
      debugWindow_->toFront(true);

    // Save explicitly with the new visibility state — don't re-read
    // from the window, as isVisible() may return stale state.
    fiddle::WindowSettings ws;
    ws.windowId = "debug";
    auto bounds = debugWindow_->getBounds();
    ws.x = bounds.getX();
    ws.y = bounds.getY();
    ws.width = bounds.getWidth();
    ws.height = bounds.getHeight();
    ws.visible = nowVisible;
    db_.saveWindowSettings(ws);
  }
}

bool MainComponent::isDebugWindowVisible() const {
  return debugWindow_ && debugWindow_->isVisible();
}

void MainComponent::showHistoryWindow() {
  if (!historyWindow_ && versionStore_) {
    historyWindow_ =
        std::make_unique<HistoryWindow>(webViewBridge_.createWebOptions());
    historyWindowLoaded_ = false;
    historyWindow_->setGeometrySaver(
        [this]() { saveHistoryWindowGeometry(); });
    const auto root = juce::WebBrowserComponent::getResourceProviderRoot();
    historyWindow_->getWebView().goToURL(root + "index.html?view=history");
    const auto settings = db_.loadWindowSettings("history");
    if (settings.width > 0 && settings.height > 0) {
      historyWindow_->restoreGeometry(settings.x, settings.y, settings.width,
                                      settings.height, false);
      LaunchWindowPlacement::instance().remember(*historyWindow_,
                                                 historyWindow_->getBounds());
    }
  }
  if (!historyWindow_)
    return;
  historyWindow_->setMinimised(false);
  historyWindow_->setVisible(true);
  historyWindow_->toFront(true);
  historyWindow_->grabKeyboardFocus();
  saveHistoryWindowGeometry();
}

void MainComponent::toggleHistoryWindow() {
  // Lazily create the History window on first toggle (same logic as the JS
  // "openHistoryWindow" handler).
  if (!historyWindow_ && versionStore_) {
    historyWindow_ =
        std::make_unique<HistoryWindow>(webViewBridge_.createWebOptions());
    historyWindowLoaded_ = false;
    historyWindow_->setGeometrySaver(
        [this]() { saveHistoryWindowGeometry(); });
    juce::String root = juce::WebBrowserComponent::getResourceProviderRoot();
    historyWindow_->getWebView().goToURL(root + "index.html?view=history");

    // Restore saved geometry (if any).
    auto hws = db_.loadWindowSettings("history");
    if (hws.width > 0 && hws.height > 0) {
      historyWindow_->restoreGeometry(hws.x, hws.y, hws.width, hws.height,
                                      false /* we toggle below */);
    }
  }

  if (historyWindow_) {
    bool wasVisible = historyWindow_->isVisible();
    bool nowVisible = !wasVisible;
    historyWindow_->setVisible(nowVisible);
    if (nowVisible)
      historyWindow_->toFront(true);

    // Persist geometry + visibility.
    fiddle::WindowSettings ws;
    ws.windowId = "history";
    auto bounds = historyWindow_->getBounds();
    ws.x = bounds.getX();
    ws.y = bounds.getY();
    ws.width = bounds.getWidth();
    ws.height = bounds.getHeight();
    ws.visible = nowVisible;
    db_.saveWindowSettings(ws);
  }
}

bool MainComponent::isHistoryWindowVisible() const {
  return historyWindow_ && historyWindow_->isVisible();
}

void MainComponent::showLibraryManagerWindow() {
  // Lazily create the Library Manager window on first request.
  if (!libraryManagerWindow_) {
    libraryManagerWindow_ = std::make_unique<LibraryManagerWindow>(
        webViewBridge_.createWebOptions());
    libraryManagerWindowLoaded_ = false;
    juce::String root = juce::WebBrowserComponent::getResourceProviderRoot();
    libraryManagerWindow_->getWebView().goToURL(root +
                                                "index.html?view=library");
    libraryManagerWindow_->setGeometrySaver(
        [this]() { saveLibraryManagerWindowGeometry(); });

    // Restore saved geometry (if any).
    auto lws = db_.loadWindowSettings("library");
    if (lws.width > 0 && lws.height > 0) {
      libraryManagerWindow_->restoreGeometry(
          lws.x, lws.y, lws.width, lws.height, false /* shown below */);
    }
  }

  if (libraryManagerWindow_) {
    libraryManagerWindow_->setMinimised(false);
    libraryManagerWindow_->setVisible(true);
    libraryManagerWindow_->toFront(true);
    libraryManagerWindow_->grabKeyboardFocus();

    auto bounds = libraryManagerWindow_->getBounds();
    fiddle::WindowSettings ws;
    ws.windowId = "library";
    ws.x = bounds.getX();
    ws.y = bounds.getY();
    ws.width = bounds.getWidth();
    ws.height = bounds.getHeight();
    ws.visible = true;
    db_.saveWindowSettings(ws);
  }
}

void MainComponent::toggleLibraryManagerWindow() {
  if (!libraryManagerWindow_ || !libraryManagerWindow_->isVisible()) {
    showLibraryManagerWindow();
    return;
  }

  libraryManagerWindow_->setVisible(false);
  auto bounds = libraryManagerWindow_->getBounds();
  fiddle::WindowSettings ws;
  ws.windowId = "library";
  ws.x = bounds.getX();
  ws.y = bounds.getY();
  ws.width = bounds.getWidth();
  ws.height = bounds.getHeight();
  ws.visible = false;
  db_.saveWindowSettings(ws);
}

bool MainComponent::isLibraryManagerWindowVisible() const {
  return libraryManagerWindow_ && libraryManagerWindow_->isVisible();
}

void MainComponent::saveMainWindowGeometry(int x, int y, int w, int h) {
  fiddle::WindowSettings ws;
  ws.windowId = "main";
  ws.x = x;
  ws.y = y;
  ws.width = w;
  ws.height = h;
  ws.visible = true;
  db_.saveWindowSettings(ws);
}

void MainComponent::saveDebugWindowGeometry() {
  if (!debugWindow_)
    return;
  fiddle::WindowSettings ws;
  ws.windowId = "debug";
  auto bounds = LaunchWindowPlacement::instance().boundsToSave(*debugWindow_);
  ws.x = bounds.getX();
  ws.y = bounds.getY();
  ws.width = bounds.getWidth();
  ws.height = bounds.getHeight();
  ws.visible = debugWindow_->isVisible();
  db_.saveWindowSettings(ws);
}

void MainComponent::saveHistoryWindowGeometry() {
  if (!historyWindow_)
    return;
  fiddle::WindowSettings settings;
  settings.windowId = "history";
  const auto bounds = LaunchWindowPlacement::instance().boundsToSave(*historyWindow_);
  settings.x = bounds.getX();
  settings.y = bounds.getY();
  settings.width = bounds.getWidth();
  settings.height = bounds.getHeight();
  settings.visible = historyWindow_->isVisible();
  db_.saveWindowSettings(settings);
}

void MainComponent::saveLibraryManagerWindowGeometry() {
  if (!libraryManagerWindow_)
    return;
  // Only persist position/size from move/resize/close callbacks.
  // Visibility is managed explicitly by toggleLibraryManagerWindow() and the
  // destructor — NOT from closeButtonPressed, which calls setVisible(false)
  // before this callback fires, causing isVisible() to return stale (false).
  auto existing = db_.loadWindowSettings("library");
  fiddle::WindowSettings ws;
  ws.windowId = "library";
  auto bounds = LaunchWindowPlacement::instance().boundsToSave(*libraryManagerWindow_);
  ws.x = bounds.getX();
  ws.y = bounds.getY();
  ws.width = bounds.getWidth();
  ws.height = bounds.getHeight();
  ws.visible =
      existing.found ? existing.visible : libraryManagerWindow_->isVisible();
  db_.saveWindowSettings(ws);
}

juce::Rectangle<int> MainComponent::restoreMainWindowGeometry() {
  auto ws = db_.loadWindowSettings("main");
  auto bounds = juce::Rectangle<int>(ws.x, ws.y, ws.width, ws.height);

  // Validate against display bounds
  auto displays = juce::Desktop::getInstance().getDisplays();
  auto totalBounds = displays.getTotalBounds(true);
  if (!totalBounds.intersects(bounds)) {
    // Off screen — use defaults
    bounds = juce::Rectangle<int>(0, 0, 800, 600);
  }
  // Clamp minimum size
  if (bounds.getWidth() < 400)
    bounds.setWidth(400);
  if (bounds.getHeight() < 300)
    bounds.setHeight(300);

  return bounds;
}

void MainComponent::timerCallback() {
  pushDebugUiBatch();
  // Notes still waiting for their dynamic when no later event has arrived.
  noteStartSettler_.releaseOlderThan(juce::Time::getMillisecondCounterHiRes());
  if (renderAhead_)
    renderAhead_->setAuditionNotesActive(noteTracker.hasActiveNotes());

  if (renderAhead_ &&
      renderAhead_->mixPrintNeedsFinalizing(audioStreamTimeMs())) {
    renderAhead_->stopMixPrint();
    pushMixPrintState();
  }

  const auto diagnosticsNow = juce::Time::getMillisecondCounterHiRes();
  if (metronomeHealth_.tick(diagnosticsNow,
                            currentBpm_.load(std::memory_order_relaxed))) {
    pushMetronomeStatus();
  }
  if (diagnosticsNow - lastDiagnosticsPushMs_ >= 250.0) {
    lastDiagnosticsPushMs_ = diagnosticsNow;
    pushAudioDiagnostics();
    if (effectivePlaybackDelayMs() != reportedPlaybackDelayMs_.load(std::memory_order_relaxed))
      pushConfigStatus();
  }
  subnoteGenerator.tick(noteTracker.getSessionSamples());

  // Library patch previews are not project mixer strips. Their editor changes
  // enable the Library Manager's Save button without dirtying the branch.
  for (const auto &patchId :
       libraryPatchPreviewHost_.consumeChangedPatchIds())
    broadcastMessage("libraryPatchPreviewChanged", juce::String(patchId));
  noteAgentPatchPlayerChanges();

  // Only peak levels at meter frequency. Structural state is pushed by its
  // change handlers. Do not enqueue full-state refreshes on this timer.
  static int meterCounter = 0;
  if (++meterCounter % 3 == 0) {
    pushMixerMeters();
  }

  static int hbCounter = 0;
  if (++hbCounter % 50 == 0) { // Every 1 second (20ms * 50)
    safeCallAsync([this, val = hbCounter / 50]() {
      broadcastMessage("setHeartbeat", val);
    });
  }
  if (doricoConnected_ && ++doricoLogPollCounter_ % 100 == 0) { // Every ~2 seconds
    pollActiveDoricoDocument();
  }

  // Poll hosted VST plug-in parameters every ~2s (100 × 20ms).
  // Many VST3 plug-ins (e.g. Vienna Synchron Player) don't consistently fire
  // AudioProcessorListener callbacks. Compare their stable parameter surface,
  // not opaque state blobs that may contain changing playback data.
  const auto now = juce::Time::getMillisecondCounter();
  const bool suppressPlaybackChanges = shouldSuppressPluginChanges(now);

  processPluginChangeNotifications(suppressPlaybackChanges);
  bool externalFxEdit = mixer_.masterAudio().consumePluginChanges(suppressPlaybackChanges);
  if (mixer_.masterAudio().consumeLatencyDisplayChange())
    pushMasterAudioState();
  bool stripLatencyChanged = false;
  for (auto *strip : mixer_.getAllStrips()) {
    externalFxEdit |= strip->audioEngine().consumePluginChanges(suppressPlaybackChanges);
    if (strip->audioEngine().consumeLatencyDisplayChange()) {
      stripLatencyChanged = true;
      auto state = strip->audioEngine().toJson();
      state.getDynamicObject()->setProperty("stripId", strip->id);
      broadcastMessage("setStripAudioState", state);
    }
  }
  bool busLatencyChanged = false;
  for (auto *bus : mixer_.getAllBuses()) {
    externalFxEdit |= bus->audioEngine().consumePluginChanges(suppressPlaybackChanges);
    busLatencyChanged |= bus->audioEngine().consumeLatencyDisplayChange();
  }
  if (busLatencyChanged)
    pushGroupBusState();
  if (stripLatencyChanged || busLatencyChanged)
    mixer_.refreshAudioRouting();
  if (++pluginPollCounter_ % 100 == 0) {
    if (!suppressPlaybackChanges) {
      pollPluginStateChanges();
      externalFxEdit |= mixer_.masterAudio().refreshPluginStateCaches();
      for (auto *strip : mixer_.getAllStrips())
        externalFxEdit |= strip->audioEngine().refreshPluginStateCaches();
      for (auto *bus : mixer_.getAllBuses())
        externalFxEdit |= bus->audioEngine().refreshPluginStateCaches();
    }
  }
  if (externalFxEdit)
    undoManager_.noteExternalChange();

  // Flush any deferred state rebuild (throttled to 1/sec)
  if (stateRebuildPending_ &&
      !(projectRestoreService_ && projectRestoreService_->isLoading())) {
    auto now = juce::Time::getMillisecondCounter();
    if (now - lastStateRebuildMs_ >= 1000) {
      lastStateRebuildMs_ = now;
      stateRebuildPending_ = false;
      stateManager_.scheduleRebuild([this]() -> juce::MemoryBlock {
        if (isDetached_ || (projectRestoreService_ && projectRestoreService_->isLoading()))
          return {};
        const bool capture = std::exchange(stateRebuildNeedsLiveCapture_, false);
        return stateManager_.buildStateBlob(mixer_, capture);
      });
    }
  }
}

void MainComponent::paint(juce::Graphics &g) {
  // Match the web UI's dark background while WKWebView renders its first frame.
  g.fillAll(juce::Colour(0xff020617));
}

void MainComponent::resized() {
  webViewBridge_.getMainWebComponent().setBounds(getLocalBounds());
}

void MainComponent::audioDeviceAboutToStart(juce::AudioIODevice *device) {
  // Pass the actual device sample rate and block size down to the mixer and
  // plugins
  if (device) {
    renderAhead_->setTransportActive(
        isTransportStarted_.load(std::memory_order_acquire));
    renderAhead_->setAuditionNotesActive(noteTracker.hasActiveNotes());
    const auto error = renderAhead_->start(device->getCurrentSampleRate(), device->getCurrentBufferSizeSamples());
    audioDeviceRunning_.store(error.isEmpty(), std::memory_order_relaxed);
    safeCallAsync([this, error] {
      renderAheadError_ = error;
      pushConfigStatus(); // tells the native consumer to map this new generation
    });
  }
}

void MainComponent::audioDeviceStopped() {
  if (renderAhead_) renderAhead_->stop();
  audioDeviceRunning_.store(false, std::memory_order_relaxed);
}

void MainComponent::audioDeviceIOCallbackWithContext(
    const float *const *inputChannelData, int numInputChannels,
    float *const *outputChannelData, int numOutputChannels, int numSamples,
    const juce::AudioIODeviceCallbackContext &context) {

  // The device supplies configuration, not the render clock. Never run DSP or
  // wait for the render worker here. Dorico consumption drives audio production.
  for (int i = 0; i < numOutputChannels; ++i) {
    if (outputChannelData[i] != nullptr) {
      juce::FloatVectorOperations::clear(outputChannelData[i], numSamples);
    }
  }

}

int MainComponent::effectivePlaybackDelayMs() const {
  const auto reserve = renderAhead_ ? renderAhead_->reserveMs() : 0.0;
  return juce::jmax(mixer_.getPlaybackDelayMs(),
                   int(std::ceil(reserve + mixer_.maximumPathLatencyMs())));
}

double MainComponent::getDelayedTriggerTimeMs() {
  if (!isTransportStarted_.load(std::memory_order_relaxed)) return 0.0;
  return delayedTriggerTimeNowMs();
}

double MainComponent::delayedTriggerTimeNowMs() const {
  // The renderer now uses future *presentation* time, so do NOT subtract the
  // reserve again. It naturally consumes MIDI early while rendering ahead.
  return audioStreamTimeMs() + reportedPlaybackDelayMs_.load(std::memory_order_relaxed)
         - mixer_.masterLatencyMs();
}

double MainComponent::delayedOutputPresentationTimeMs() const {
  // MIDI is advanced independently for strip, bus, and Master latency. Their
  // final post-Master output therefore reaches this common presentation time.
  return audioStreamTimeMs() +
         reportedPlaybackDelayMs_.load(std::memory_order_relaxed);
}

void MainComponent::showSettings() {
  if (audioSettings_) audioSettings_->show();
}

bool MainComponent::canChangeRenderWorkerCount() const {
  return !isTransportStarted_.load(std::memory_order_acquire) &&
         !(renderAhead_ && renderAhead_->mixPrintIsArmed());
}

void MainComponent::changeRenderWorkerCount(int count) {
  if (count < 1 || count > MixerModel::maximumRenderWorkerCount())
    return;
  if (!canChangeRenderWorkerCount()) {
    pushLogMessage(
        "Stop Dorico playback and disarm printing before changing render "
        "workers.",
        true);
    return;
  }
  mixer_.setRenderWorkerCount(count);
  // Local preference only: never included in project versions or undo.
  db_.saveSetting("audio_render_workers", std::to_string(count));
  pushAudioDiagnostics();
}

void MainComponent::changeDoricoPlayback(const DoricoPlaybackSettings &dorico) {
  auto settings = mixer_.projectSettings();
  for (size_t i = 0; i < kDurationCategoryCount; ++i)
    settings.doricoDurationPercents[i] =
        std::clamp(dorico.durations[i], kMinDurationPercent, kMaxDurationPercent);
  settings.doricoSwitchLeadTicks = std::clamp(dorico.switchLeadTicks, 0, kMaxSwitchLeadTicks);
  settings.doricoDynamics = dorico.dynamics;
  if (settings.doricoDynamics.minLevel >= settings.doricoDynamics.maxLevel)
    return;
  if (!undoManager_.perform(std::make_unique<SetProjectSettingsAction>(
          mixer_, settings, "Change Dorico playback options", "dorico-playback")))
    return;
  saveAllStripsToDB(false);
  pushMixerState();
  scheduleStateRebuild();
}

void MainComponent::changePlaybackDelay(int milliseconds) {
  auto settings = mixer_.projectSettings();
  settings.playbackDelayMs = std::clamp(milliseconds, 0, 5000);
  if (!undoManager_.perform(std::make_unique<SetProjectSettingsAction>(
          mixer_, settings, "Change playback delay", "playback-delay")))
    return;
  saveAllStripsToDB(false);
  pushMixerState();
  scheduleStateRebuild();
  pushConfigStatus();
  pushLogMessage("<b>[Mixer]</b> Playback delay set to " +
                 juce::String(settings.playbackDelayMs) + " ms");
}

juce::var MainComponent::buildAudioDiagnosticsSnapshot() {
  audioDiagnostics_.takeLatest(latestAudioDiagnostics_);
  const auto &s = latestAudioDiagnostics_;
  const auto now = juce::Time::getMillisecondCounterHiRes();
  auto *data = new juce::DynamicObject();
  data->setProperty("running", audioDeviceRunning_.load(std::memory_order_relaxed));
#if JUCE_DEBUG
  data->setProperty("buildConfiguration", "Debug");
#else
  data->setProperty("buildConfiguration", "Release");
#endif
  if (audioSettings_) data->setProperty("device", audioSettings_->diagnostics());
  if (renderAhead_) data->setProperty("renderAhead", renderAhead_->diagnostics());
  data->setProperty("renderAheadError", renderAheadError_);
  data->setProperty("effectiveDelayMs", reportedPlaybackDelayMs_.load(std::memory_order_relaxed));
  data->setProperty("requestedDelayMs", mixer_.getPlaybackDelayMs());
  data->setProperty("returnProtocol", int(returnDiagnostics_.audio_protocol()));
  data->setProperty("plugins", mixer_.pluginTimings(now));
  data->setProperty("pluginLoad", s.pluginLoad * 100.0);
  data->setProperty("parallelRendering", s.parallelRendering);
  data->setProperty("otherLoad", s.parallelRendering ? juce::var() : juce::var(s.otherLoad * 100.0));
  data->setProperty("renderWorkerChangeAllowed", !isTransportStarted_.load(std::memory_order_acquire)
                    && !(renderAhead_ && renderAhead_->mixPrintIsArmed()));
  data->setProperty("recentMaxGapMs", s.recentMaxGapMs);
  data->setProperty("lastLongGapMs", s.lastLongGapMs);
  data->setProperty("renderBeforeLongGapMs", s.renderBeforeLongGapMs);
  data->setProperty("ageMs", s.timestampMs > 0 ? now - s.timestampMs : -1.0);
  data->setProperty("sampleRate", s.sampleRate);
  data->setProperty("load", s.load * 100.0);
  data->setProperty("peakLoad", s.peakLoad * 100.0);
  data->setProperty("maxLoad", s.maxLoad * 100.0);
  data->setProperty("maxRenderMs", s.maxRenderMs);
  data->setProperty("maxGapMs", s.maxGapMs);
  data->setProperty("lastOverrunAgeMs", s.lastOverrunMs > 0 ? now - s.lastOverrunMs : -1.0);
  data->setProperty("callbacks", static_cast<juce::int64>(s.callbacks));
  data->setProperty("overruns", static_cast<juce::int64>(s.overruns));
  data->setProperty("longGaps", static_cast<juce::int64>(s.longGaps));
  data->setProperty("ringOverflows", static_cast<juce::int64>(s.ringOverflows));
  data->setProperty("unavailableBlocks", static_cast<juce::int64>(s.unavailableBlocks));
  data->setProperty("droppedReports", static_cast<juce::int64>(s.droppedReports));
  data->setProperty("blockSize", s.blockSize);
  data->setProperty("minBlockSize", s.minBlockSize);
  data->setProperty("maxBlockSize", s.maxBlockSize);
  data->setProperty("deviceXruns", deviceManager.getXRunCount());
  data->setProperty("returnFresh", returnDiagnosticsReceivedMs_ > 0 && now - returnDiagnosticsReceivedMs_ < 3000);
  data->setProperty("returnSampleRate", returnDiagnostics_.sample_rate());
  data->setProperty("returnCallbacks", static_cast<juce::int64>(returnDiagnostics_.callbacks()));
  data->setProperty("underruns", static_cast<juce::int64>(returnDiagnostics_.underruns()));
  data->setProperty("bufferingFrames", static_cast<juce::int64>(returnDiagnostics_.buffering_frames()));
  data->setProperty("unavailableFrames", static_cast<juce::int64>(returnDiagnostics_.unavailable_frames()));
  data->setProperty("safetyMuteEpisodes", static_cast<juce::int64>(returnDiagnostics_.safety_mute_episodes()));
  data->setProperty("safetyMutedFrames", static_cast<juce::int64>(returnDiagnostics_.safety_muted_frames()));
  data->setProperty("minimumQueuedFrames", static_cast<juce::int64>(returnDiagnostics_.minimum_queued_frames()));
  data->setProperty("safetyMuteVersion", int(returnDiagnostics_.safety_mute_version()));
  data->setProperty("droppedMidiEvents", static_cast<juce::int64>(returnDiagnostics_.dropped_midi_events()));
  return juce::var(data);
}

void MainComponent::pushAudioDiagnostics() {
  audioDiagnostics_.takeLatest(latestAudioDiagnostics_);
  if (!webViewBridge_.isLoaded() || diagnosticsUpdatePending_) return;
  const auto data = buildAudioDiagnosticsSnapshot();
  // Only the CPU badge and performance window need this snapshot. Hidden
  // windows retain the latest state without scheduling JavaScript work.
  if (const auto performance = toolWindows_.find("audio-performance"); performance != toolWindows_.end())
    performance->second->sendMessage("setAudioDiagnostics", data);
  const auto json = juce::JSON::toString(data, true);
  diagnosticsUpdatePending_ = true;
  juce::Component::SafePointer<MainComponent> safeThis(this);
  webViewBridge_.getMainWebComponent().evaluateJavascript(
      "window.__dispatchFromCpp && window.__dispatchFromCpp({type:'setAudioDiagnostics',data:" + json + "})",
      [safeThis](juce::WebBrowserComponent::EvaluationResult) {
        if (safeThis != nullptr) safeThis->diagnosticsUpdatePending_ = false;
      });
}

void MainComponent::pushBranches() {
  if (!versionStore_)
    return;
  auto branches = versionStore_->getStorage().listBranches();

  juce::Array<juce::var> arr;
  for (const auto &b : branches) {
    auto *obj = new juce::DynamicObject();
    obj->setProperty("id", juce::String(std::get<0>(b)));
    obj->setProperty("name", juce::String(std::get<1>(b)));
    obj->setProperty("headHash", juce::String(std::get<2>(b)));
    arr.add(juce::var(obj));
  }

  broadcastMessage("setBranches", juce::var(arr));
}

void MainComponent::pushDagHistory() {
  if (!versionStore_)
    return;
  auto versions = versionStore_->listAllVersions();

  juce::Array<juce::var> arr;
  for (const auto &vPair : versions) {
    auto *obj = new juce::DynamicObject();
    obj->setProperty("hash", juce::String(vPair.first));

    const auto &ver = vPair.second;
    obj->setProperty("stateHash", juce::String(ver.stateHash));
    obj->setProperty("branchId", juce::String(ver.branchId));
    if (!ver.parentId.empty()) {
      obj->setProperty("parentHash", juce::String(ver.parentId));
    }
    if (!ver.mergeParentId.empty()) {
      obj->setProperty("mergeParentHash", juce::String(ver.mergeParentId));
    }
    if (!ver.createdAt.empty()) {
      obj->setProperty("createdAt", juce::String(ver.createdAt));
    }

    arr.add(juce::var(obj));
  }

  broadcastMessage("setDagHistory", juce::var(arr));
}

void MainComponent::pushDoricoProjects() {
  auto *payload = new juce::DynamicObject();
  payload->setProperty("activeProjectId", juce::String(activeDoricoProjectId_));
  payload->setProperty("connected", doricoConnected_);

  juce::Array<juce::var> list;
  if (auto *repo = db_.getDoricoProjectRepository()) {
    for (const auto &rec : repo->listAll()) {
      auto *item = new juce::DynamicObject();
      item->setProperty("projectId", juce::String(rec.projectId));
      item->setProperty("displayName", juce::String(rec.displayName));
      item->setProperty("nameIsCustom", rec.nameIsCustom);
      item->setProperty("filePath", juce::String(rec.filePath));
      item->setProperty("lastBranchId", juce::String(rec.lastBranchId));
      item->setProperty("lastVersionId", juce::String(rec.lastVersionId));
      item->setProperty("savedBranchName", juce::String(rec.savedBranchName));
      item->setProperty("pendingBranchId", juce::String(rec.pendingBranchId));
      item->setProperty("pendingVersionId", juce::String(rec.pendingVersionId));
      item->setProperty("lastSeenAt", juce::String(rec.lastSeenAt));
      list.add(juce::var(item));
    }
  }
  payload->setProperty("projects", juce::var(list));
  broadcastMessage("setDoricoProjects", juce::var(payload));
}

void MainComponent::pushCurrentVersion() {
  broadcastMessage("setCurrentVersion", juce::String(currentVersionId_));
  broadcastMessage("setDetachedHead", isDetached_);
}

void MainComponent::broadcastMessage(const juce::String &type,
                                     const juce::var &data) {
  if (DebugUiFeed::accepts(type)) {
    debugUiFeed_.push(type, data);
    return;
  }
  static const juce::StringArray chairTopics{
      "setChairState", "setDoricoInstruments", "setTemplateDirty", "setUndoState",
      "chairOperationResult", "chairTemplateResult", "setBridgeMapState",
      "projectBranchSwitchResult"};
  for (auto &[id, window] : toolWindows_)
    if (id == "chairs" && chairTopics.contains(type))
      window->sendMessage(type, data);
  auto *envelope = new juce::DynamicObject();
  envelope->setProperty("type", type);
  envelope->setProperty("data", data);
  juce::String json = juce::JSON::toString(juce::var(envelope), true);
  juce::String js =
      "window.__dispatchFromCpp && window.__dispatchFromCpp(" + json + ")";
  webViewBridge_.broadcastJavascript(
      js, historyWindow_ ? &historyWindow_->getWebView() : nullptr,
      libraryManagerWindow_ ? &libraryManagerWindow_->getWebView() : nullptr);
  // Include debug window so broadcastMessage reaches the Plugins/Timeline
  // panels
  if (debugWindow_) {
    debugWindow_->evaluateJavascript(js);
  }
}

void MainComponent::pushLibraryCatalogHistory() {
  auto *state = new juce::DynamicObject();
  state->setProperty("canUndo", libraryUndoManager_.canUndo());
  state->setProperty("canRedo", libraryUndoManager_.canRedo());
  state->setProperty("undoDescription", libraryUndoManager_.undoDescription());
  state->setProperty("redoDescription", libraryUndoManager_.redoDescription());
  broadcastMessage("setLibraryCatalogHistory", juce::var(state));
  juce::Array<juce::var> libraries;
  for (const auto &library : db_.listLibraries()) {
    auto *item = new juce::DynamicObject();
    item->setProperty("id", library.id); item->setProperty("name", library.name);
    item->setProperty("vendor", library.vendor); item->setProperty("variant", library.variant);
    libraries.add(juce::var(item));
  }
  broadcastMessage("setLibraryList", juce::var(libraries));
}

void MainComponent::setupJsHandlers() {
  setupBridgeMapHandlers();
  setupScoreTestHandlers();
  jsRouter_.registerHandler("setLibraryDraftDirty", [this](const juce::var &payload) {
    if (payload.isArray() && payload.size() > 0) libraryDraftDirty_ = (bool)payload[0];
  });
  libraryUndoManager_.onChanged = [this] { pushLibraryCatalogHistory(); };
  jsRouter_.registerHandler("requestLibraryCatalogHistory", [this](const juce::var &) {
    safeCallAsync([this] { pushLibraryCatalogHistory(); });
  });
  for (const auto &command : {juce::String("undoLibraryCatalog"), juce::String("redoLibraryCatalog")}) {
    jsRouter_.registerHandler(command, [this, command](const juce::var &) {
      safeCallAsync([this, command] {
        const bool success = command == "undoLibraryCatalog" ? libraryUndoManager_.undo() : libraryUndoManager_.redo();
        if (!success) broadcastMessage("setLibraryDeleteResult",
          juce::var("Catalog history could not be applied. A patch may now be used by a layer. History has been kept."));
        pushLibraryCatalogHistory();
        pushLayerCatalog();
        syncLayersToChangedMaps();
        pushLibraryMaps();
        pushMixerState(false);
        pushLibraryLayerStatus();
      });
    });
  }
  setupLibraryMapHandlers();
  jsRouter_.registerHandler("showAudioSettings", [this](const juce::var &) {
    safeCallAsync([this] { showSettings(); });
  });
  jsRouter_.registerHandler("showView", [this](const juce::var &payload) {
    if (!payload.isArray() || payload.size() != 1)
      return;
    const auto viewId = payload[0].toString();
    safeCallAsync([this, viewId]() { showView(viewId); });
  });
  jsRouter_.registerHandler("setRenderWorkerCount", [this](const juce::var &payload) {
    if (!payload.isArray() || payload.size() != 1) return;
    const auto value = static_cast<double>(payload[0]);
    if (!std::isfinite(value) || value != std::floor(value) || value < 1.0 ||
        value > MixerModel::maximumRenderWorkerCount())
      return;
    safeCallAsync([this, count = static_cast<int>(value)] {
      changeRenderWorkerCount(count);
    });
  });
  jsRouter_.registerHandler("requestMixPrintState", [this](const juce::var &) {
    safeCallAsync([this] { pushMixPrintState(); });
  });
  jsRouter_.registerHandler("hidePrintWindow", [this](const juce::var &) {
    safeCallAsync([this] {
      if (const auto print = toolWindows_.find("print"); print != toolWindows_.end())
        print->second->closeButtonPressed();
    });
  });
  jsRouter_.registerHandler("hideToolWindow", [this](const juce::var &payload) {
    if (!payload.isArray() || payload.size() != 1) return;
    const auto id = payload[0].toString();
    safeCallAsync([this, id] {
      if (const auto window = toolWindows_.find(id); window != toolWindows_.end())
        window->second->closeButtonPressed();
    });
  });
  jsRouter_.registerHandler("toolWindowReady", [this](const juce::var &payload) {
    if (!payload.isArray() || payload.size() != 1) return;
    const auto id = payload[0].toString();
    safeCallAsync([this, id] {
      if (const auto window = toolWindows_.find(id); window != toolWindows_.end()) {
        window->second->ready();
        refreshToolWindow(id);
      }
    });
  });
  jsRouter_.registerHandler("startMixPrint", [this](const juce::var &payload) {
    if (!payload.isArray() || payload.size() > 1) return;
    const auto tailSeconds = payload.size() == 1 ? static_cast<double>(payload[0]) : 5.0;
    if (!std::isfinite(tailSeconds) || tailSeconds < 0 || tailSeconds > 60) return;
    safeCallAsync([this, tailSeconds] {
      if (isTransportStarted_.load(std::memory_order_acquire)) {
        pushMixPrintState("Stop Dorico playback before arming a print");
        return;
      }
      const auto defaultName =
          "Fiddle Mix " +
          juce::Time::getCurrentTime().formatted("%Y-%m-%d %H-%M-%S") +
          ".wav";
      auto chooser = std::make_shared<juce::FileChooser>(
          "Print Fiddle Master Mix",
          juce::File::getSpecialLocation(juce::File::userDesktopDirectory)
              .getChildFile(defaultName),
          "*.wav");
      const juce::Component::SafePointer<MainComponent> safeThis(this);
      fiddle::launchFileChooser(*chooser,
          juce::FileBrowserComponent::saveMode |
              juce::FileBrowserComponent::canSelectFiles |
              juce::FileBrowserComponent::warnAboutOverwriting,
          [safeThis, chooser, tailSeconds](const juce::FileChooser &fc) {
            if (safeThis == nullptr)
              return;
            const auto results = fc.getResults();
            if (results.isEmpty())
              return;
            if (safeThis->isTransportStarted_.load(
                    std::memory_order_acquire)) {
              safeThis->pushMixPrintState(
                  "Stop Dorico playback before arming a print");
              return;
            }
            auto file = results[0];
            if (file.getFileExtension().isEmpty())
              file = file.withFileExtension(".wav");
            safeThis->printErrorOverride_.clear();
            const auto error = safeThis->renderAhead_
                                   ? safeThis->renderAhead_->startMixPrint(file, tailSeconds)
                                   : juce::String("Audio rendering is not running");
            safeThis->pushMixPrintState(error);
          });
    });
  });
  jsRouter_.registerHandler("stopMixPrint", [this](const juce::var &) {
    safeCallAsync([this] {
      if (renderAhead_)
        renderAhead_->stopMixPrint();
      pushMixPrintState();
    });
  });
  jsRouter_.registerHandler("startStemPrint", [this](const juce::var &payload) {
    if (!payload.isArray() || (payload.size() != 2 && payload.size() != 3) || !payload[0].isArray() ||
        !payload[1].isBool()) return;
    const auto tailSeconds = payload.size() == 3 ? static_cast<double>(payload[2]) : 5.0;
    if (!std::isfinite(tailSeconds) || tailSeconds < 0 || tailSeconds > 60) return;
    juce::StringArray busIds;
    for (const auto &value : *payload[0].getArray()) {
      if (!value.isString() || value.toString().isEmpty() || busIds.contains(value.toString())) return;
      busIds.add(value.toString());
    }
    const bool includeMaster = static_cast<bool>(payload[1]);
    if (busIds.size() + (includeMaster ? 1 : 0) < 1 ||
        busIds.size() + (includeMaster ? 1 : 0) > 64) return;
    safeCallAsync([this, busIds, includeMaster, tailSeconds] {
      if (isTransportStarted_.load() || (renderAhead_ && renderAhead_->mixPrintIsArmed())) {
        pushMixPrintState("Stop Dorico playback and finish any current print before arming stems");
        return;
      }
      auto chooser = std::make_shared<juce::FileChooser>(
          "Choose parent folder for a new Fiddle stem take",
          juce::File::getSpecialLocation(juce::File::userDesktopDirectory));
      const juce::Component::SafePointer<MainComponent> safeThis(this);
      fiddle::launchFileChooser(*chooser, juce::FileBrowserComponent::openMode |
                              juce::FileBrowserComponent::canSelectDirectories,
          [safeThis, chooser, busIds, includeMaster, tailSeconds](const juce::FileChooser &fc) {
            if (safeThis == nullptr || fc.getResults().isEmpty()) return;
            if (safeThis->isTransportStarted_.load()) {
              safeThis->pushMixPrintState("Stop Dorico playback before arming stems");
              return;
            }
            safeThis->printErrorOverride_.clear();
            const auto error = safeThis->renderAhead_
                ? safeThis->renderAhead_->startStemPrint(fc.getResult(), busIds, includeMaster, tailSeconds)
                : juce::String("Audio rendering is not running");
            safeThis->pushMixPrintState(error);
          });
    });
  });
  jsRouter_.registerHandler("copyAudioDiagnosticsReport", [](const juce::var &payload) {
    if (payload.isArray() && payload.size() > 0)
      juce::SystemClipboard::copyTextToClipboard(payload[0].toString());
  });
  undoManager_.onChanged = [this] {
    safeCallAsync([this] { pushUndoState(); });
  };
  jsRouter_.registerHandler("beginHistoryGesture", [this](const juce::var &) {
    safeCallAsync([this] { undoManager_.beginGesture(); });
  });
  jsRouter_.registerHandler("resetMeterClips", [this](const juce::var &payload) {
    if (!payload.isArray() || payload.size() != 2 || !payload[0].isString() || !payload[1].isString()) return;
    const auto kind = payload[0].toString(), id = payload[1].toString();
    safeCallAsync([this, kind, id] {
      if (kind == "strip") { if (auto *strip = mixer_.getStrip(id)) strip->meter().resetClips(); }
      else if (kind == "bus") { if (auto *bus = mixer_.getGroupBus(id)) bus->meter().resetClips(); }
      else if (kind == "master") mixer_.masterAudio().meter().resetClips();
      else if (kind == "all") {
        for (auto *strip : mixer_.getAllStrips()) strip->meter().resetClips();
        for (auto *bus : mixer_.getAllBuses()) bus->meter().resetClips();
        mixer_.masterAudio().meter().resetClips();
      }
      pushMixerMeters(); // Meter resets are not project edits or Undo actions.
    });
  });
  jsRouter_.registerHandler("resetMasterLoudness", [this](const juce::var &) {
    safeCallAsync([this] { mixer_.masterAudio().loudness().reset(); pushMixerMeters(); });
  });
  jsRouter_.registerHandler("setMixerControls", [this](const juce::var &payload) {
    if (!payload.isArray() || payload.size() < 2 || !payload[0].isArray()) return;
    const auto values = payload[0];
    const auto label = payload[1].toString();
    const auto levels = payload.size() > 2 ? payload[2] : juce::var();
    safeCallAsync([this, values, label, levels] {
      std::optional<ProjectSettings> settings;
      if (!levels.isVoid()) {
        if (!levels.isArray()) return;
        settings = mixer_.projectSettings();
        for (const auto &value : *levels.getArray()) {
          const auto id = value["id"].toString().toStdString();
          if (!settings->lockedChairIds.count(id) || !value.hasProperty("targetDb")) return;
          ChairLevelState level;
          level.targetDb = static_cast<double>(value["targetDb"]);
          if (!std::isfinite(level.targetDb) || level.targetDb < -120 || level.targetDb > 60) return;
          const auto *weights = value["weights"].getDynamicObject();
          if (!weights) return;
          for (const auto &entry : weights->getProperties()) {
            const double weight = static_cast<double>(entry.value);
            if (!std::isfinite(weight) || weight < 0 || weight > 1e6) return;
            const auto stripId = entry.name.toString();
            const auto *strip = mixer_.getStrip(stripId);
            if (!strip) continue; // A remembered layer may have since been removed.
            if (strip->chairId.toStdString() != id) return;
            level.weights[stripId.toStdString()] = weight;
          }
          settings->chairLevels[id] = std::move(level);
        }
      }
      std::vector<SetMixerControlsAction::Change> changes;
      std::set<juce::String> seen;
      for (const auto &value : *values.getArray()) {
        const auto id = value["id"].toString();
        auto *strip = mixer_.getStrip(id);
        if (!strip || !seen.insert(id).second) return;
        const auto before = SetMixerControlsAction::Values::of(*strip);
        auto after = before;
        if (value.hasProperty("gainDb")) {
          const float gain = static_cast<float>(value["gainDb"]);
          if (!std::isfinite(gain)) return;
          after.gainDb = std::clamp(gain, -120.0f, 6.0f);
        }
        if (value.hasProperty("muted")) after.muted = value["muted"];
        if (value.hasProperty("soloed")) after.soloed = value["soloed"];
        if (value.hasProperty("active")) after.active = value["active"];
        changes.push_back({id, before, after});
      }
      if (undoManager_.perform(std::make_unique<SetMixerControlsAction>(
              mixer_, std::move(changes), label, label == "Adjust layer gains", std::move(settings)))) {
        saveAllStripsToDB(false);
        pushMixerState();
        scheduleStateRebuild();
      }
    });
  });
  jsRouter_.registerHandler("clearSolos", [this](const juce::var &) {
    safeCallAsync([this] {
      std::vector<std::unique_ptr<UndoableAction>> actions;
      std::vector<SetMixerControlsAction::Change> changes;
      for (auto *strip : mixer_.getAllStrips()) {
        if (!strip->isSoloed()) continue;
        const auto before = SetMixerControlsAction::Values::of(*strip);
        auto after = before;
        after.soloed = false;
        changes.push_back({strip->id, before, after});
      }
      if (!changes.empty()) actions.push_back(std::make_unique<SetMixerControlsAction>(
          mixer_, std::move(changes), "Clear layer solos"));
      for (auto *bus : mixer_.getAllBuses())
        if (bus->isSoloed()) actions.push_back(std::make_unique<SetGroupBusSoloAction>(
            mixer_, bus->id, true, false));
      if (undoManager_.perform(std::make_unique<CompoundAction>("Clear solos", std::move(actions)))) {
        saveAllStripsToDB(false);
        pushMixerState();
        pushGroupBusState();
        scheduleStateRebuild();
      }
    });
  });
  jsRouter_.registerHandler("endHistoryGesture", [this](const juce::var &) {
    safeCallAsync([this] { undoManager_.endGesture(); });
  });
  jsRouter_.registerHandler("setChairLevelLock", [this](const juce::var &payload) {
    if (!payload.isArray() || payload.size() < 2) return;
    const auto id = payload[0].toString().toStdString();
    const bool locked = payload[1];
    safeCallAsync([this, id, locked] {
      auto *repository = db_.getLibraryRoutingRepository();
      if (!repository || !repository->getChair(id)) return;
      auto settings = mixer_.projectSettings();
      if (locked) {
        settings.lockedChairIds.insert(id);
        settings.chairLevels[id] = mixer_.captureChairLevel(id);
      } else {
        settings.lockedChairIds.erase(id);
        settings.chairLevels.erase(id);
      }
      if (undoManager_.perform(std::make_unique<SetProjectSettingsAction>(
              mixer_, std::move(settings), "Change chair level lock"))) {
        saveAllStripsToDB(false);
        pushMixerState();
        scheduleStateRebuild();
      }
    });
  });
  mixerCommandService_ = std::make_unique<MixerCommandService>(
      mixer_, undoManager_,
      [this](const juce::String &stripId) { pluginProgramApplied(stripId); });
  mixerJsHandlers_ = std::make_unique<MixerJsHandlers>(
      jsRouter_, *mixerCommandService_,
      MixerJsHandlers::Callbacks{[this](MixerJsHandlers::Task task) {
                                   safeCallAsync(std::move(task));
                                 },
                                 [this] { pushMixerState(); },
                                 [this] { saveAllStripsToDB(false); },
                                 [this] {
                                   const auto now =
                                       juce::Time::getMillisecondCounter();
                                   processPluginChangeNotifications(
                                       shouldSuppressPluginChanges(now));
                                 }});
  mixerJsHandlers_->registerHandlers();

  groupBusCommandService_ =
      std::make_unique<GroupBusCommandService>(mixer_, pluginScanner_,
                                                undoManager_);
  groupBusCommandService_->chairName = [this](const juce::String &chairId) {
    auto *repository = db_.getLibraryRoutingRepository();
    const auto chair = repository ? repository->getChair(chairId.toStdString())
                                  : std::nullopt;
    return chair ? juce::String::fromUTF8(chair->name.c_str()) : juce::String{};
  };
  groupBusJsHandlers_ = std::make_unique<GroupBusJsHandlers>(
      jsRouter_, *groupBusCommandService_,
      GroupBusJsHandlers::Callbacks{
          [this](GroupBusJsHandlers::Task task) {
            safeCallAsync(std::move(task));
          },
          [this] {
            for (auto *bus : mixer_.getAllBuses())
              setupGroupBusAudioCallbacks(*bus);
            pushGroupBusState();
            pushMixerState(true);
            scheduleStateRebuild();
          },
          [this] { pushGroupBusState(); },
          [this](const juce::String &id, bool bus) {
            // Balance gestures must not query vendor program/state APIs or
            // rebuild the routing graph while the render thread is running.
            if (bus) pushGroupBusState();
            else if (auto *strip = mixer_.getStrip(id)) {
              auto state = strip->audioEngine().toJson();
              state.getDynamicObject()->setProperty("stripId", id);
              broadcastMessage("setStripAudioState", state);
            }
            const bool wasDirty = stateManager_.isDirty();
            stateManager_.markDirty();
            broadcastMessage("setDirtyState", true);
            if (!wasDirty) pushConfigStatus();
            scheduleStateRebuild(false);
          }});
  groupBusJsHandlers_->registerHandlers();

  masterAudioCommandService_ = std::make_unique<MasterAudioCommandService>(
      mixer_, pluginScanner_, undoManager_);
  masterAudioJsHandlers_ = std::make_unique<MasterAudioJsHandlers>(
      jsRouter_, *masterAudioCommandService_,
      MasterAudioJsHandlers::Callbacks{
          [this](MasterAudioJsHandlers::Task task) {
            safeCallAsync(std::move(task));
          },
          [this](const juce::var &state) {
            broadcastMessage("setMasterAudioState", state);
          }});
  masterAudioJsHandlers_->registerHandlers();
  mixer_.masterAudio().setOnChanged([this] { masterAudioChanged(); });
  mixer_.masterAudio().setOnEditorVisibilityChanged([this] { pushMasterAudioState(); });

  stripAudioCommandService_ = std::make_unique<StripAudioCommandService>(
      mixer_, pluginScanner_, undoManager_);
  stripAudioJsHandlers_ = std::make_unique<StripAudioJsHandlers>(
      jsRouter_, *stripAudioCommandService_,
      StripAudioJsHandlers::Callbacks{
          [this](StripAudioJsHandlers::Task task) {
            safeCallAsync(std::move(task));
          },
          [this](const juce::var &state) {
            broadcastMessage("setStripAudioState", state);
          }});
  stripAudioJsHandlers_->registerHandlers();

  pluginCommandService_ = std::make_unique<PluginCommandService>(
      mixer_, pluginScanner_, undoManager_, db_);
  juce::Component::SafePointer<MainComponent> safeThis(this);
  pluginJsHandlers_ = std::make_unique<PluginJsHandlers>(
      jsRouter_, *pluginCommandService_,
      PluginJsHandlers::Callbacks{
          [this](PluginJsHandlers::Task task) {
            safeCallAsync(std::move(task));
          },
          [safeThis](const juce::String &message) {
            if (safeThis != nullptr)
              safeThis->pushLogMessage(message);
          },
          [safeThis](bool scanning) {
            if (safeThis != nullptr)
              safeThis->broadcastMessage("isScanningPlugins", scanning);
          },
          [safeThis](const juce::var &plugins) {
            if (safeThis != nullptr)
              safeThis->broadcastMessage("setPluginList", plugins);
          },
          [safeThis] {
            if (safeThis != nullptr) {
              safeThis->safeCallAsync([safeThis] {
                if (safeThis == nullptr) return;
                // Completion can occur after Undo has returned to the saved
                // state. Loading that state is not a new user edit.
                const bool dirty = !safeThis->undoManager_.isAtSavePoint();
                safeThis->saveAllStripsToDB(false);
                safeThis->pushMixerState(dirty);
                if (!dirty) {
                  safeThis->stateManager_.clearDirty();
                  safeThis->broadcastMessage("setDirtyState", false);
                }
                safeThis->scheduleStateRebuild();
              });
            }
          }});
  pluginJsHandlers_->registerHandlers();

  expressionMapCommandService_ = std::make_unique<ExpressionMapCommandService>(
      mixer_, xmapLibrary_, undoManager_);
  expressionMapCommandService_->setSources(libraryExpressionMapSources());
  expressionMapJsHandlers_ = std::make_unique<ExpressionMapJsHandlers>(
      jsRouter_, *expressionMapCommandService_,
      ExpressionMapJsHandlers::Callbacks{
          [this](ExpressionMapJsHandlers::Task task) {
            safeCallAsync(std::move(task));
          },
          [safeThis](ExpressionMapJsHandlers::FileSelection selection) {
            if (safeThis == nullptr)
              return;
            auto chooser = std::make_shared<juce::FileChooser>(
                "Load Expression Map", juce::File{}, "*.doricolib");
            fiddle::launchFileChooser(*chooser,
                juce::FileBrowserComponent::openMode |
                    juce::FileBrowserComponent::canSelectFiles,
                [safeThis, chooser, selection = std::move(selection)](
                    const juce::FileChooser &fc) {
                  if (safeThis == nullptr)
                    return;
                  const auto results = fc.getResults();
                  if (!results.isEmpty())
                    selection(results[0]);
                });
          },
          [safeThis](const juce::var &catalog) {
            if (safeThis != nullptr)
              safeThis->broadcastMessage("setExpressionMaps", catalog);
          },
          [safeThis](const juce::var &details) {
            if (safeThis != nullptr)
              safeThis->broadcastMessage("setExpressionMapDetails", details);
          },
          [safeThis] {
            if (safeThis != nullptr) {
              safeThis->saveAllStripsToDB(false);
              safeThis->pushMixerState();
              safeThis->pushMapUsage(); // the picker's suggestions
              safeThis->scheduleStateRebuild();
            }
          }});
  expressionMapJsHandlers_->registerHandlers();

  jsRouter_.registerHandler("signalReady", [this](const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();
    juce::String viewMode = "mixer";
    if (args.size() > 0) {
      viewMode = args[0].toString();
    }

    juce::WebBrowserComponent *targetWebComponent =
        &webViewBridge_.getMainWebComponent();
    bool isHistoryWindow = false;

    if (viewMode == "history" && historyWindow_) {
      targetWebComponent = &(historyWindow_->getWebView());
      historyWindowLoaded_ = true;
      isHistoryWindow = true;
      std::cerr << "[WebView] Handshake: History window ready" << std::endl;

    } else if (viewMode == "library" && libraryManagerWindow_) {
      targetWebComponent = &(libraryManagerWindow_->getWebView());
      libraryManagerWindowLoaded_ = true;
      isHistoryWindow = true; // Reuse flag to skip main-window-only init
      std::cerr << "[WebView] Handshake: Library Manager window ready"
                << std::endl;
      if (pendingGuidedLibraryId_.isNotEmpty()) {
        broadcastMessage("openGuidedLibrary", pendingGuidedLibraryId_);
        pendingGuidedLibraryId_.clear();
      }
    } else {
      webViewBridge_.setLoaded(true);
      logStartupPhase("WebView signalReady (main window mounted)");
      std::cerr << "[WebView] Handshake: Main window ready" << std::endl;

      pushLogMessage("<i>Server started and listening for connections...</i>");
    }

    // Send Version
    if (auto *app = juce::JUCEApplication::getInstance()) {
      broadcastMessage("setServerVersion",
                       juce::var(app->getApplicationVersion()));
    }

    if (connectionWarning_.isNotEmpty())
      broadcastMessage("setConnectionWarning", connectionWarning_);
    if (!restoreReport_.isVoid())
      broadcastMessage("setRestoreReport", restoreReport_);
    pushMetronomeStatus();
    broadcastTemplateDirty();

    // Push current BPM
    double bpm = currentBpm_.load(std::memory_order_relaxed);
    if (bpm > 0.0) {
      juce::DynamicObject::Ptr tempoObj = new juce::DynamicObject();
      tempoObj->setProperty("bpm", bpm);
      // Hardcode initial marker to 0, future ones get correct absoluteSamples
      tempoObj->setProperty("samplePosition", (juce::int64)0);
      tempoObj->setProperty("timeSigNumerator", 4);
      tempoObj->setProperty("timeSigDenominator", 4);
      broadcastMessage("setTempo", juce::var(tempoObj.get()));
    }

    // Push channel map (port/channel → instrument) to Timeline
    {
      juce::String mapJson = masterList_.getChannelMapAsJson();
      broadcastMessage("setInstrumentMap", juce::JSON::fromString(mapJson));
    }

    // Push cached plugin list (if any prior scan exists)
    if (pluginScanner_.getPluginCount() > 0) {
      juce::String json = pluginScanner_.getPluginListAsJson();
      broadcastMessage("setPluginList", juce::JSON::fromString(json));
    }

    // Push current mixer state
    if (!isHistoryWindow) {
      pushMixerState(false);

      // Push available Lua plugins catalog
      {
        juce::Array<juce::var> pluginArr;
        for (const auto &meta : luaCatalog_.plugins()) {
          auto *obj = new juce::DynamicObject();
          obj->setProperty("name", juce::String(meta.name));
          obj->setProperty("version", juce::String(meta.version));
          obj->setProperty("author", juce::String(meta.author));
          obj->setProperty("description", juce::String(meta.description));
          obj->setProperty("filePath", juce::String(meta.filePath));
          juce::Array<juce::var> params;
          for (const auto &p : meta.params) {
            auto *pObj = new juce::DynamicObject();
            pObj->setProperty("name", juce::String(p.name));
            pObj->setProperty("type", juce::String(p.type));
            pObj->setProperty("min", p.min);
            pObj->setProperty("max", p.max);
            pObj->setProperty("default", std::visit([](const auto &v) {
              using T = std::decay_t<decltype(v)>;
              if constexpr (std::is_same_v<T, std::string>) return juce::var(juce::String(v));
              else if constexpr (std::is_same_v<T, std::int64_t>) return juce::var(static_cast<juce::int64>(v));
              else return juce::var(v);
            }, p.defaultValue));
            juce::Array<juce::var> opts;
            for (const auto &o : p.options)
              opts.add(juce::String(o));
            pObj->setProperty("options", opts);
            params.add(juce::var(pObj));
          }
          obj->setProperty("params", params);
          pluginArr.add(juce::var(obj));
        }
        broadcastMessage("setLuaPluginCatalog", juce::var(pluginArr));
      }

      // Send Dorico instruments (with score order) so mixer can sort.
      // If background load is still running, applyInstrumentBrowserResult()
      // broadcasts setDoricoInstruments as soon as it finishes.
      if (instrumentBrowser_.isLoaded()) {
        const juce::var instrVar = instrumentBrowser_.getInstrumentsAsVar();
        safeCallAsync([this, instrVar]() {
          broadcastMessage("setDoricoInstruments", instrVar);
        });
      }
    }

    // Restore saved main window mode.
    if (!isHistoryWindow && db_.isOpen()) {
      auto mws = db_.loadWindowSettings("main");
      juce::String mode = mws.mode;
      broadcastMessage("setMainMode", juce::var(mode));
    }

    if (isHistoryWindow) {
      safeCallAsync([this]() {
        pushDagHistory();
        pushBranches();
        pushCurrentVersion();
        pushDoricoProjects();
      });
    }

    // Push branches to main window
    if (!isHistoryWindow) {
      pushBranches();
      pushCurrentVersion();
      pushDoricoProjects();
      if (!startupPluginPumpStarted_ && !startupPluginQueue_.empty()) {
        const uint64_t queueGen = startupPluginQueueGeneration_;
        juce::Component::SafePointer<MainComponent> safeThis(this);
        juce::Timer::callAfterDelay(30, [safeThis, queueGen]() {
          if (safeThis != nullptr &&
              safeThis->startupPluginQueueGeneration_ == queueGen &&
              !safeThis->startupPluginPumpStarted_)
            safeThis->pumpNextStartupPlugin();
        });
      }
    }
    return;
  });
  jsRouter_.registerHandler("setMode", [this](const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();

    if (args.size() > 0) {
      juce::String mode = args[0].toString();
      if (mode == "mixer" || mode == "setup") {
        // Save mode to window_settings for the main window
        auto ws = db_.loadWindowSettings("main");
        ws.mode = mode;
        db_.saveWindowSettings(ws);
      }
    }
    return;
  });
  jsRouter_.registerHandler("nativeLog", [this](const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();

    if (args.size() > 0)
      std::cerr << "[JS NativeLog] " << args[0].toString() << std::endl;
    return;
  });
  jsRouter_.registerHandler("requestSetupData", [this](
                                                    const juce::var &payload) {
    std::cerr << "[Setup] requestSetupData called" << std::endl;

    // Send Dorico instruments list
    {
      ensureInstrumentBrowserLoaded();
      const juce::var instrVar = instrumentBrowser_.getInstrumentsAsVar();
      safeCallAsync([this, instrVar]() {
        broadcastMessage("setDoricoInstruments", instrVar);
      });
    }

    // Push saved selections to the UI
    {
      juce::String selJson = masterList_.getSlotsAsJson();
      safeCallAsync([this, selJson]() {
        broadcastMessage("setSelectedInstruments",
                         juce::JSON::fromString(selJson));
      });
    }

    // Push channel map (port/channel → instrument) to the UI
    {
      juce::String mapJson = masterList_.getChannelMapAsJson();
      safeCallAsync([this, mapJson]() {
        broadcastMessage("setInstrumentMap", juce::JSON::fromString(mapJson));
      });
    }
    return;
  });
  jsRouter_.registerHandler(
      "saveSelectedInstruments", [this](const juce::var &payload) {
        if (!mixer_.projectSettings().bridgeMapsJson.empty()) {
          safeCallAsync([this] {
            broadcastMessage("setSaveResult", juce::var("Error: Install from Chairs when using project bridge maps; this preserves their MIDI destinations."));
          });
          return;
        }
        juce::Array<juce::var> args;
        if (payload.isArray())
          args = *payload.getArray();

        if (args.size() < 1) {
          safeCallAsync([this]() {
            broadcastMessage("setSaveResult", juce::var("Error: no data"));
          });
          return;
        }
        juce::String json = args[0].toString();
        if (masterList_.setSlotsFromJson(json)) {
          masterList_.saveToDB(db_);

          // Reconcile stable channel assignments
          bool compacted = masterList_.reconcileAssignments(db_);

          // Generate Dorico config files
          ensureInstrumentBrowserLoaded();
          DoricoConfigGenerator generator;
          auto slots = masterList_.getSlots();
          auto assignments = DoricoConfigGenerator::expandSlots(slots);
          int numChannels = masterList_.totalSlotCount();

          auto result = generator.generateAndInstallFiles(
              assignments, numChannels, instrumentBrowser_.getInstruments());
          juce::String msg;
          if (result.wasOk()) {
            msg = "OK: Installed " + juce::String((int)assignments.size()) +
                  " presets (" + juce::String(numChannels) + " channels)";

            // Rebuild channel_assignments from the sequential flat indices used
            // by the generated Dorico playback template. reconcileAssignments
            // above tries to preserve stable indices across score changes, but
            // can diverge from the template's sequential order (e.g. after
            // reordering ensemble slots). By rebuilding here we guarantee the
            // DB always matches the MIDI port/channel layout that Dorico will
            // use.
            std::vector<ChannelAssignmentRow> newRows;
            newRows.reserve(assignments.size());
            // Track instanceNum per (entityID, isSolo) pair
            std::map<std::pair<juce::String, bool>, int> instanceCounts;
            for (int idx = 0; idx < (int)assignments.size(); ++idx) {
              const auto &a = assignments[idx];
              auto key = std::make_pair(a.entityID, a.isSolo);
              int instanceNum = ++instanceCounts[key];
              ChannelAssignmentRow row;
              row.flatIndex = idx;
              row.entityID = a.entityID;
              row.isSolo = a.isSolo;
              row.instanceNum = instanceNum;
              newRows.push_back(row);
            }
            db_.saveChannelAssignments(newRows);
            // Reload into masterList so getChannelMapAsJson reflects new order
            masterList_.reconcileAssignments(db_);
          } else {
            msg = "Error: " + result.getErrorMessage();
          }
          safeCallAsync([this, msg]() {
            broadcastMessage("setSaveResult", juce::var(msg));
          });

          if (compacted) {
            pushLogMessage("<b>[Setup]</b> ⚠️ Channel assignments were "
                           "compacted. Existing Dorico projects may need "
                           "their playback template re-applied.");
          }

          // Sync mixer strips to match updated instruments
          mixer_.syncStripsToInstruments(masterList_);

          // Update channel map for Timeline
          juce::String mapJson2 = masterList_.getChannelMapAsJson();
          safeCallAsync([this, mapJson2]() {
            broadcastMessage("setInstrumentMap",
                             juce::JSON::fromString(mapJson2));
          });

          // Push updated mixer state to UI
          pushMixerState();
        } else {
          safeCallAsync([this]() {
            broadcastMessage("setSaveResult", juce::var("Error: Invalid JSON"));
          });
        }
        return;
      });
  jsRouter_.registerHandler(
      "getAnnotationRecords", [this](const juce::var &payload) {
        juce::Array<juce::var> args;
        if (payload.isArray())
          args = *payload.getArray();

        if (args.size() < 1)
          return;
        juce::String stripId = args[0].toString();
        safeCallAsync([this, stripId]() {
          auto *strip = mixer_.getStrip(stripId);
          if (!strip)
            return;
          juce::String json = strip->getAnnotationRecordsAsJson();
          auto *envelope = new juce::DynamicObject();
          envelope->setProperty("stripId", stripId);
          envelope->setProperty("records", juce::JSON::parse(json));
          broadcastMessage("setAnnotationRecords", juce::var(envelope));
        });
        return;
      });
  jsRouter_.registerHandler("clearAnnotationRecords",
                            [this](const juce::var &payload) {
                              juce::Array<juce::var> args;
                              if (payload.isArray())
                                args = *payload.getArray();

                              if (args.size() < 1)
                                return;
                              juce::String stripId = args[0].toString();
                              safeCallAsync([this, stripId]() {
                                auto *strip = mixer_.getStrip(stripId);
                                if (!strip)
                                  return;
                                strip->clearAnnotations();
                              });
                              return;
                            });
  jsRouter_.registerHandler("startMidiCapture", [this](
                                                    const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();
    if (args.size() < 2)
      return;
    juce::String stripId = args[0].toString();
    juce::String mode = args[1].toString(); // "incoming", "emitted", or "both"

    auto *strip = mixer_.getStrip(stripId);
    if (!strip)
      return;
    if (mode == "incoming" || mode == "both")
      strip->incomingCapture.startCapture();
    if (mode == "emitted" || mode == "both")
      strip->emittedCapture.startCapture();
    return;
  });
  jsRouter_.registerHandler("stopMidiCapture",
                            [this](const juce::var &payload) {
                              juce::Array<juce::var> args;
                              if (payload.isArray())
                                args = *payload.getArray();
                              if (args.size() < 2)
                                return;
                              juce::String stripId = args[0].toString();
                              juce::String mode = args[1].toString();

                              auto *strip = mixer_.getStrip(stripId);
                              if (!strip)
                                return;
                              if (mode == "incoming" || mode == "both")
                                strip->incomingCapture.stopCapture();
                              if (mode == "emitted" || mode == "both")
                                strip->emittedCapture.stopCapture();
                              return;
                            });
  jsRouter_.registerHandler("getMidiCapture", [this](const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();
    if (args.size() < 2)
      return;
    juce::String stripId = args[0].toString();
    juce::String mode = args[1].toString(); // "incoming" or "emitted"

    safeCallAsync([this, stripId, mode]() {
      auto *strip = mixer_.getStrip(stripId);
      if (!strip)
        return;
      auto *envelope = new juce::DynamicObject();
      envelope->setProperty("stripId", stripId);
      envelope->setProperty("mode", mode);
      if (mode == "incoming")
        envelope->setProperty("events", strip->incomingCapture.toVar());
      else
        envelope->setProperty("events", strip->emittedCapture.toVar());
      envelope->setProperty("count",
                            (int)(mode == "incoming"
                                      ? strip->incomingCapture.eventCount()
                                      : strip->emittedCapture.eventCount()));
      broadcastMessage("setMidiCapture", juce::var(envelope));
    });
    return;
  });
  jsRouter_.registerHandler("clearMidiCapture",
                            [this](const juce::var &payload) {
                              juce::Array<juce::var> args;
                              if (payload.isArray())
                                args = *payload.getArray();
                              if (args.size() < 2)
                                return;
                              juce::String stripId = args[0].toString();
                              juce::String mode = args[1].toString();

                              auto *strip = mixer_.getStrip(stripId);
                              if (!strip)
                                return;
                              if (mode == "incoming" || mode == "both")
                                strip->incomingCapture.clear();
                              if (mode == "emitted" || mode == "both")
                                strip->emittedCapture.clear();
                              return;
                            });
  jsRouter_.registerHandler(
      "getCaptureStripList", [this](const juce::var &payload) {
        safeCallAsync([this]() {
          juce::Array<juce::var> arr;
          for (auto *strip : mixer_.getAllStrips()) {
            // Only show strips that have an expression map assigned
            if (!strip->expressionMap)
              continue;
            auto *obj = new juce::DynamicObject();
            obj->setProperty("id", strip->id);
            obj->setProperty("name",
                             strip->library.isNotEmpty()
                                 ? strip->library + " (" + strip->family + ")"
                                 : strip->id);
            const auto state = strip->realtimeState();
            obj->setProperty("port", state.inputPort + 1); // 1-based for Dorico
            obj->setProperty("channel", state.inputChannel);
            arr.add(juce::var(obj));
          }
          broadcastMessage("setCaptureStripList", juce::var(arr));
        });
        return;
      });
  jsRouter_.registerHandler("exportCaptureFile", [this](
                                                     const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();
    if (args.size() < 2)
      return;
    juce::String text = args[0].toString();
    juce::String defaultName = args[1].toString();

    auto chooser = std::make_shared<juce::FileChooser>(
        "Export MIDI Capture",
        juce::File::getSpecialLocation(juce::File::userDesktopDirectory)
            .getChildFile(defaultName + ".midi-dump"),
        "*.midi-dump");

    fiddle::launchFileChooser(*chooser, juce::FileBrowserComponent::saveMode |
                             juce::FileBrowserComponent::canSelectFiles |
                             juce::FileBrowserComponent::warnAboutOverwriting,
                         [text, chooser](const juce::FileChooser &fc) {
                           auto results = fc.getResults();
                           if (results.isEmpty())
                             return;
                           auto file = results[0];
                           file.replaceWithText(text);
                         });
    return;
  });
  jsRouter_.registerHandler("addStripLuaPlugin", [this](
                                                     const juce::var &payload) {
    // payload: [stripId, pluginFilePath]
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();
    if (args.size() < 2)
      return;
    juce::String stripId = args[0].toString();
    std::string pluginPath = args[1].toString().toStdString();

    // Verify the plugin is in the catalog (try full path first, then just
    // filename)
    std::string fileName =
        std::filesystem::path(pluginPath).filename().string();
    const auto *meta = luaCatalog_.findByPath(pluginPath);
    if (!meta)
      meta = luaCatalog_.findByFileName(fileName);
    if (!meta) {
      std::cerr << "[Lua] Plugin not in catalog: " << pluginPath << std::endl;
      return;
    }
    const auto pluginReference = meta->filePath;
    safeCallAsync([this, stripId, pluginReference]() {
      auto action = std::make_unique<AddLuaPluginAction>(mixer_, luaCatalog_,
                                                         stripId,
                                                         pluginReference);
      if (!undoManager_.perform(std::move(action))) {
        pushLogMessage("<b>[Lua]</b> Could not add processor; the script "
                       "did not load and no history entry was created.",
                       true);
        return;
      }
      saveAllStripsToDB(false);
      pushMixerState();
      scheduleStateRebuild();
    });
    return;
  });
  jsRouter_.registerHandler(
      "removeStripLuaPlugin", [this](const juce::var &payload) {
        // payload: [stripId, pluginIndex]
        juce::Array<juce::var> args;
        if (payload.isArray())
          args = *payload.getArray();
        if (args.size() < 2)
          return;
        juce::String stripId = args[0].toString();
        int pluginIndex = (int)args[1];

        safeCallAsync([this, stripId, pluginIndex]() {
          auto action = std::make_unique<RemoveLuaPluginAction>(
              mixer_, stripId, pluginIndex);
          if (!undoManager_.perform(std::move(action))) {
            pushLogMessage("<b>[Lua]</b> Could not remove processor; no "
                           "history entry was created.",
                           true);
            return;
          }
          saveAllStripsToDB(false);
          pushMixerState();
          scheduleStateRebuild();
        });
        return;
      });
  // "Use new file": layers running a saved copy of a script switch to the
  // file's current text (docs/lua-scripts.md).
  jsRouter_.registerHandler("useLuaFile", [this](const juce::var &payload) {
    // payload: [fileName]
    const auto fileName = payload.isArray() && payload.size() > 0
                              ? payload[0].toString().toStdString()
                              : payload.toString().toStdString();
    if (fileName.empty())
      return;
    safeCallAsync([this, fileName]() {
      auto action = std::make_unique<UseLuaFileAction>(mixer_, fileName);
      const auto error = action->error();
      if (!undoManager_.perform(std::move(action))) {
        pushLogMessage("<b>[Lua]</b> Layers keep their saved copy of " + juce::String(fileName) +
                           (error.empty() ? juce::String(": no layer runs a copy that differs from the file.")
                                          : ": the file didn't load. " + juce::String(error)),
                       true);
        pushMixerState(false); // shows the file's error on the layers
        return;
      }
      saveAllStripsToDB(false);
      pushMixerState();
      scheduleStateRebuild();
    });
  });
  // A layer script's parameters and bypass (docs/lua-scripts.md). Like the
  // gain fader, each change is an Undo step (a knob drag coalesces) that
  // updates the mixer and marks the project unsaved.
  jsRouter_.registerHandler("setLuaParam", [this](const juce::var &payload) {
    // payload: [stripId, pluginIndex, name, value]
    if (!payload.isArray() || payload.size() < 4)
      return;
    const auto stripId = payload[0].toString();
    const int pluginIndex = static_cast<int>(payload[1]);
    const auto name = payload[2].toString().toStdString();
    const auto value = luaParamFromVar(payload[3]);
    if (!value) {
      safeCallAsync([this]() { pushMixerState(false); }); // puts the control back
      return;
    }
    safeCallAsync([this, stripId, pluginIndex, name, value = *value]() {
      if (undoManager_.perform(SetLuaParamsAction::one(mixer_, stripId, pluginIndex, name, value)))
        pushMixerState();
      else
        pushMixerState(false); // puts the control back
    });
  });
  jsRouter_.registerHandler("resetLuaParams", [this](const juce::var &payload) {
    // payload: [stripId, pluginIndex]
    if (!payload.isArray() || payload.size() < 2)
      return;
    const auto stripId = payload[0].toString();
    const int pluginIndex = static_cast<int>(payload[1]);
    safeCallAsync([this, stripId, pluginIndex]() {
      if (undoManager_.perform(SetLuaParamsAction::resetAll(mixer_, stripId, pluginIndex))) {
        saveAllStripsToDB(false); // a single change, like mute; knob drags save later, like gain
        pushMixerState();
      }
    });
  });
  jsRouter_.registerHandler("setLuaEnabled", [this](const juce::var &payload) {
    // payload: [stripId, pluginIndex, enabled]
    if (!payload.isArray() || payload.size() < 3)
      return;
    const auto stripId = payload[0].toString();
    const int pluginIndex = static_cast<int>(payload[1]);
    const bool enabled = static_cast<bool>(payload[2]);
    safeCallAsync([this, stripId, pluginIndex, enabled]() {
      if (undoManager_.perform(std::make_unique<SetLuaEnabledAction>(mixer_, stripId, pluginIndex, enabled))) {
        saveAllStripsToDB(false);
        pushMixerState();
      } else
        pushMixerState(false);
    });
  });
  jsRouter_.registerHandler(
      "getLuaPluginCatalog", [this](const juce::var &payload) {
        // Re-push the catalog (e.g., after a rescan)
        juce::Array<juce::var> pluginArr;
        for (const auto &meta : luaCatalog_.plugins()) {
          auto *obj = new juce::DynamicObject();
          obj->setProperty("name", juce::String(meta.name));
          obj->setProperty("version", juce::String(meta.version));
          obj->setProperty("author", juce::String(meta.author));
          obj->setProperty("description", juce::String(meta.description));
          obj->setProperty("filePath", juce::String(meta.filePath));
          pluginArr.add(juce::var(obj));
        }
        broadcastMessage("setLuaPluginCatalog", juce::var(pluginArr));
        return;
      });
  jsRouter_.registerHandler("requestChairs", [this](const juce::var &) {
    safeCallAsync([this]() {
      pushChairState();
      pushUndoState();
      pushLayerCatalog();
      broadcastTemplateDirty();
    });
    return;
  });
  jsRouter_.registerHandler("requestDoricoInstruments",
                            [this](const juce::var &) {
    safeCallAsync([this]() {
      ensureInstrumentBrowserLoaded();
      broadcastMessage("setDoricoInstruments",
                       instrumentBrowser_.getInstrumentsAsVar());
    });
    return;
  });
  jsRouter_.registerHandler("requestLayerCatalog", [this](const juce::var &) {
    safeCallAsync([this]() { pushLayerCatalog(); });
    return;
  });
  jsRouter_.registerHandler("assignPatchToChair",
                            [this](const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();
    auto *data = args.isEmpty() ? nullptr : args[0].getDynamicObject();
    if (!data)
      return;
    const auto chairId =
        data->getProperty("chairId").toString().toStdString();
    const auto patchId =
        data->getProperty("patchId").toString().toStdString();
    // kit: also give the patch to every other chair in the chair's
    // percussion kit that doesn't have it yet, as one step.
    const bool wholeKit = static_cast<bool>(data->getProperty("kit"));
    safeCallAsync([this, chairId, patchId, wholeKit]() {
      addChairLayers(chairId, patchId, wholeKit);
    });
    return;
  });
  jsRouter_.registerHandler("removeChairLayer",
                            [this](const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();
    if (args.isEmpty())
      return;
    const auto layerId = args[0].toString();
    // [layerId, kit]: kit removes the layer's linked copies on the other
    // chairs of its percussion kit too, as one step.
    const bool wholeKit = args.size() > 1 && static_cast<bool>(args[1]);
    safeCallAsync([this, layerId, wholeKit]() {
      removeChairLayers(layerId.toStdString(), wholeKit);
    });
    return;
  });
  jsRouter_.registerHandler("refreshChairLayerFromLibrary",
                            [this](const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();
    if (args.isEmpty())
      return;
    const auto layerId = args[0].toString().toStdString();
    safeCallAsync([this, layerId]() {
      auto *repository = db_.getLibraryRoutingRepository();
      auto before = repository ? repository->getLayer(layerId) : std::nullopt;
      auto *strip = mixer_.getStrip(juce::String(layerId));
      const auto patch = before && repository
                             ? repository->getPatch(before->patchId)
                             : std::nullopt;
      if (!before || !strip || !patch) {
        broadcastMessage("layerOperationResult",
                         juce::var("Could not refresh the layer from its "
                                   "library patch"));
        return;
      }

      // A kit's linked layers refresh together (docs/percussion-kits.md).
      if (!refreshLayersFromPatch(*patch, kitLinkedLayers(*before))) {
        broadcastMessage("layerOperationResult", juce::var("Could not refresh the layer"));
        return;
      }
      pushMixerState();
      scheduleStateRebuild();

      auto *result = new juce::DynamicObject();
      result->setProperty("success", true);
      result->setProperty("operation", "refresh");
      result->setProperty("layerId", juce::String(layerId));
      result->setProperty("message", "Layer updated from library");
      broadcastMessage("layerOperationResult", juce::var(result));
    });
    return;
  });
  jsRouter_.registerHandler("createChair", [this](const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();
    auto *data = args.isEmpty() ? nullptr : args[0].getDynamicObject();
    if (!data)
      return;

    ChairRow chair;
    chair.id = juce::Uuid().toString().toStdString();
    chair.instrumentEntityId =
        data->getProperty("entityID").toString().toStdString();
    chair.name = data->getProperty("name").toString().trim().toStdString();
    chair.family = data->getProperty("family").toString().toStdString();
    chair.role = data->getProperty("role").toString() == "section"
                     ? DoricoRole::section
                     : DoricoRole::solo;
    // Adding an instrument to an existing kit (docs/percussion-kits.md).
    chair.kitId = data->getProperty("kitId").toString().toStdString();
    chair.kitName = data->getProperty("kitName").toString().trim().toStdString();
    if (!chair.kitId.empty()) chair.role = DoricoRole::solo;

    safeCallAsync([this, chair = std::move(chair)]() mutable {
      auto *repository = db_.getLibraryRoutingRepository();
      if (!repository) { chairEditChanged(false); return; }
      undoManager_.perform(std::make_unique<AddChairAction>(
          *repository, mixer_, std::move(chair),
          [this](bool success) { chairEditChanged(success); }));
    });
    return;
  });
  jsRouter_.registerHandler("updateChair", [this](const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();
    auto *data = args.isEmpty() ? nullptr : args[0].getDynamicObject();
    if (!data)
      return;
    const auto chairId = data->getProperty("id").toString().toStdString();
    const auto name = data->getProperty("name").toString().trim().toStdString();
    const auto roleText = data->getProperty("role").toString();
    const bool updateRole = roleText == "solo" || roleText == "section";
    const auto requestedRole = roleText == "section" ? DoricoRole::section
                                                      : DoricoRole::solo;
    if (chairId.empty() || (name.empty() && !updateRole))
      return;

    safeCallAsync([this, chairId, name, updateRole, requestedRole]() {
      auto *repository = db_.getLibraryRoutingRepository();
      if (!repository) { chairEditChanged(false); return; }
      EditChairsAction::Edit edit{chairId, std::nullopt, std::nullopt, std::nullopt};
      if (!name.empty()) edit.name = name;
      if (updateRole) edit.role = requestedRole;
      undoManager_.perform(std::make_unique<EditChairsAction>(
          *repository, mixer_, std::vector<EditChairsAction::Edit>{edit},
          [this](bool success) { chairEditChanged(success); }));
    });
    return;
  });
  jsRouter_.registerHandler("updateChairRoles",
                            [this](const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();
    auto *data = args.isEmpty() ? nullptr : args[0].getDynamicObject();
    if (!data)
      return;

    const auto roleText = data->getProperty("role").toString();
    const auto ids = data->getProperty("ids");
    auto *idsValue = ids.getArray();
    if (!idsValue || (roleText != "solo" && roleText != "section"))
      return;
    std::vector<std::string> chairIds;
    chairIds.reserve(static_cast<std::size_t>(idsValue->size()));
    for (const auto &id : *idsValue) {
      const auto text = id.toString().toStdString();
      if (!text.empty())
        chairIds.push_back(text);
    }
    const auto requestedRole = roleText == "section" ? DoricoRole::section
                                                      : DoricoRole::solo;

    safeCallAsync([this, chairIds = std::move(chairIds), requestedRole]() {
      auto *repository = db_.getLibraryRoutingRepository();
      if (!repository) { chairEditChanged(false); return; }
      std::vector<EditChairsAction::Edit> edits;
      for (const auto &chairId : chairIds) {
        edits.push_back({chairId, std::nullopt, requestedRole, std::nullopt});
      }
      undoManager_.perform(std::make_unique<EditChairsAction>(
          *repository, mixer_, edits,
          [this](bool success) { chairEditChanged(success); }));
    });
    return;
  });
  jsRouter_.registerHandler("deleteChair", [this](const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();
    if (args.isEmpty())
      return;
    const auto chairId = args[0].toString().toStdString();
    safeCallAsync([this, chairId]() {
      auto *repository = db_.getLibraryRoutingRepository();
      if (!repository) { chairEditChanged(false); return; }
      undoManager_.perform(std::make_unique<RemoveChairAction>(
          *repository, mixer_, chairId,
          [this](bool success) { chairEditChanged(success); }));
    });
    return;
  });
  // A percussion kit: one solo chair per instrument, sharing a kit ID
  // (docs/percussion-kits.md). Payload: {name, family, instruments:
  // [{entityID, name}]}; every chair takes the kit's family so the kit stays
  // together.
  jsRouter_.registerHandler("createKit", [this](const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();
    auto *data = args.isEmpty() ? nullptr : args[0].getDynamicObject();
    if (!data)
      return;
    const auto kitName = data->getProperty("name").toString().trim().toStdString();
    const auto family = data->getProperty("family").toString().toStdString();
    const auto *instruments = data->getProperty("instruments").getArray();
    if (kitName.empty() || !instruments || instruments->isEmpty())
      return;
    const auto kitId = juce::Uuid().toString().toStdString();
    std::vector<ChairRow> chairs;
    for (const auto &item : *instruments) {
      ChairRow chair;
      chair.id = juce::Uuid().toString().toStdString();
      chair.instrumentEntityId = item["entityID"].toString().toStdString();
      chair.name = item["name"].toString().trim().toStdString();
      chair.family = family;
      chair.role = DoricoRole::solo;
      chair.kitId = kitId;
      chair.kitName = kitName;
      if (chair.instrumentEntityId.empty() || chair.name.empty())
        return;
      chairs.push_back(std::move(chair));
    }
    safeCallAsync([this, chairs = std::move(chairs)]() mutable {
      auto *repository = db_.getLibraryRoutingRepository();
      if (!repository) { chairEditChanged(false); return; }
      undoManager_.perform(std::make_unique<AddKitAction>(
          *repository, mixer_, std::move(chairs),
          [this](bool success) { chairEditChanged(success); }));
    });
    return;
  });
  jsRouter_.registerHandler("deleteKit", [this](const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();
    if (args.isEmpty())
      return;
    const auto kitId = args[0].toString().toStdString();
    if (kitId.empty())
      return;
    safeCallAsync([this, kitId]() {
      auto *repository = db_.getLibraryRoutingRepository();
      if (!repository) { chairEditChanged(false); return; }
      undoManager_.perform(std::make_unique<RemoveKitAction>(
          *repository, mixer_, kitId,
          [this](bool success) { chairEditChanged(success); }));
    });
    return;
  });
  jsRouter_.registerHandler("renameKit", [this](const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();
    auto *data = args.isEmpty() ? nullptr : args[0].getDynamicObject();
    if (!data)
      return;
    const auto kitId = data->getProperty("kitId").toString().toStdString();
    const auto name = data->getProperty("name").toString().trim().toStdString();
    if (kitId.empty() || name.empty())
      return;
    safeCallAsync([this, kitId, name]() {
      auto *repository = db_.getLibraryRoutingRepository();
      if (!repository) { chairEditChanged(false); return; }
      std::vector<EditChairsAction::Edit> edits;
      for (const auto &chair : repository->listChairs())
        if (chair.kitId == kitId)
          edits.push_back({chair.id, std::nullopt, std::nullopt, name});
      if (edits.empty()) return;
      undoManager_.perform(std::make_unique<EditChairsAction>(
          *repository, mixer_, edits,
          [this](bool success) { chairEditChanged(success); }));
    });
    return;
  });
  jsRouter_.registerHandler("installChairTemplate",
                            [this](const juce::var &) {
                              safeCallAsync(
                                  [this]() { installChairPlaybackTemplate(); });
                              return;
                            });
  jsRouter_.registerHandler(
      "requestLibraries", [this](const juce::var &payload) {
        safeCallAsync([this]() {
          auto libs = db_.listLibraries();
          juce::Array<juce::var> arr;
          for (const auto &lib : libs) {
            auto *obj = new juce::DynamicObject();
            obj->setProperty("id", lib.id);
            obj->setProperty("name", lib.name);
            obj->setProperty("vendor", lib.vendor);
            obj->setProperty("variant", lib.variant);
            arr.add(juce::var(obj));
          }
          broadcastMessage("setLibraryList", juce::var(arr));
          pushLayerCatalog();
        });
        return;
      });
  jsRouter_.registerHandler("openLibraryPatchEditor",
                            [this](const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();
    auto *data = args.isEmpty() ? nullptr : args[0].getDynamicObject();
    if (!data)
      return;

    const auto patchId =
        data->getProperty("patchId").toString().toStdString();
    const auto sourcePatchId =
        data->getProperty("sourcePatchId").toString().toStdString();
    const auto previewId = data->hasProperty("previewId")
      ? data->getProperty("previewId").toString().toStdString() : patchId;
    const bool useSavedState = !data->hasProperty("useSavedState") || (bool)data->getProperty("useSavedState");
    const auto title = data->getProperty("title").toString();
    const int pluginUid = static_cast<int>(data->getProperty("pluginUid"));

    safeCallAsync([this, patchId, previewId, sourcePatchId, useSavedState, title, pluginUid]() {
      std::optional<juce::PluginDescription> description;
      for (const auto &candidate :
           pluginScanner_.getKnownPluginList().getTypes()) {
        if (candidate.uniqueId == pluginUid) {
          description = candidate;
          break;
        }
      }
      if (!description) {
        broadcastMessage("libraryPatchPreviewResult",
                         juce::var("Plug-in is not available"));
        return;
      }

      juce::MemoryBlock initialState;
      std::vector<std::uint8_t> previewState;
      bool foundState = libraryPatchPreviewHost_.captureState(previewId, pluginUid, previewState);
      if (!foundState && useSavedState && !sourcePatchId.empty()) {
        foundState = libraryPatchPreviewHost_.captureState(
            sourcePatchId, pluginUid, previewState);
      }
      if (foundState) {
        if (!previewState.empty())
          initialState.append(previewState.data(), previewState.size());
      } else if (auto *repository = useSavedState ? db_.getLibraryRoutingRepository() : nullptr) {
        auto patch = repository->getPatch(patchId);
        if (!patch && !sourcePatchId.empty())
          patch = repository->getPatch(sourcePatchId);
        if (patch && patch->pluginUid == pluginUid &&
            !patch->pluginState.empty()) {
          initialState.append(patch->pluginState.data(),
                              patch->pluginState.size());
        }
      }

      juce::Component::SafePointer<MainComponent> safeThis(this);
      if (!libraryPatchPreviewHost_.open(
              previewId, title, *description, initialState,
              [safeThis](bool success, const juce::String &error) {
                if (safeThis == nullptr || success)
                  return;
                safeThis->broadcastMessage(
                    "libraryPatchPreviewResult",
                    juce::var(error.isNotEmpty() ? error
                                                 : "Could not open plug-in"));
              })) {
        broadcastMessage("libraryPatchPreviewResult",
                         juce::var("Could not open plug-in"));
      }
    });
    return;
  });
  jsRouter_.registerHandler("discardLibraryPatchPreview",
                            [this](const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();
    if (args.isEmpty())
      return;
    const auto patchId = args[0].toString().toStdString();
    safeCallAsync(
        [this, patchId]() { libraryPatchPreviewHost_.discard(patchId); });
    return;
  });
  jsRouter_.registerHandler("closeLibraryPatchEditor",
                            [this](const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();
    if (args.isEmpty())
      return;
    const auto patchId = args[0].toString().toStdString();
    safeCallAsync(
        [this, patchId]() { libraryPatchPreviewHost_.closeEditor(patchId); });
  });
  jsRouter_.registerHandler("showLibraryDraftPreviews", [this](const juce::var &payload) {
    std::vector<std::string> ids;
    if (payload.isArray() && payload.size() > 0 && payload[0].isArray())
      for (const auto &id : *payload[0].getArray()) ids.push_back(id.toString().toStdString());
    std::optional<std::vector<std::string>> retained;
    if (payload.isArray() && payload.size() > 1 && payload[1].isArray()) {
      retained.emplace();
      for (const auto &id : *payload[1].getArray()) retained->push_back(id.toString().toStdString());
    }
    safeCallAsync([this, ids, retained] {
      for (const auto &id : libraryPatchPreviewHost_.consumeChangedPatchIds())
        broadcastMessage("libraryPatchPreviewChanged", juce::String(id));
      libraryPatchPreviewHost_.showOnly(ids);
      if (retained) libraryPatchPreviewHost_.retainOnly(*retained);
    });
  });
  jsRouter_.registerHandler("cloneLibraryPatchPreview", [this](const juce::var &payload) {
    if (!payload.isArray() || payload.size() == 0) return;
    const auto data = payload[0];
    safeCallAsync([this, data] {
      const auto id = data["previewId"].toString().toStdString();
      const int uid = (int)data["pluginUid"];
      std::vector<std::uint8_t> state;
      if (!libraryPatchPreviewHost_.captureState(data["sourcePreviewId"].toString().toStdString(), uid, state)) {
        if (auto *repository = (bool)data["useSavedState"] ? db_.getLibraryRoutingRepository() : nullptr)
          if (auto patch = repository->getPatch(data["sourcePatchId"].toString().toStdString()); patch && patch->pluginUid == uid)
            state = patch->pluginState;
      }
      libraryPatchPreviewHost_.seedState(id, uid, std::move(state));
    });
  });
  jsRouter_.registerHandler("closeLibraryPatchPreviews",
                            [this](const juce::var &) {
    safeCallAsync([this]() { libraryPatchPreviewHost_.closeAll(); });
    return;
  });
  jsRouter_.registerHandler("saveLibrary", [this](const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();
    if (args.isEmpty())
      return;

    auto *data = args[0].getDynamicObject();
    if (!data)
      return;

    fiddle::LibraryRow lib;
    lib.id = data->getProperty("id").toString();
    lib.name = data->getProperty("name").toString();
    lib.vendor = data->getProperty("vendor").toString();
    lib.variant = data->getProperty("variant").toString();

    if (libraryPatchPreviewHost_.isLoading()) {
      auto *result = new juce::DynamicObject();
      result->setProperty("id", lib.id); result->setProperty("success", false);
      result->setProperty("message", "A player is still loading. Wait for it to finish, then save again.");
      broadcastMessage("librarySaveResult", juce::var(result));
      return;
    }

    std::vector<fiddle::LibraryInstrumentRow> instruments;
    std::vector<fiddle::LibraryPatchRow> patches;
    for (const auto &id : libraryPatchPreviewHost_.consumeChangedPatchIds())
      broadcastMessage("libraryPatchPreviewChanged", juce::String(id));
    bool usesPatchModel = false;
    if (auto *patchArr = data->getProperty("patches").getArray()) {
      usesPatchModel = true;
      int sortOrder = 0;
      for (const auto &item : *patchArr) {
        if (auto *patchObj = item.getDynamicObject()) {
          fiddle::LibraryPatchRow patch;
          patch.id = patchObj->getProperty("id").toString().toStdString();
          patch.libraryId = lib.id.toStdString();
          patch.position = sortOrder++;
          patch.name = patchObj->getProperty("name").toString().toStdString();
          patch.instrumentEntityId =
              patchObj->getProperty("entityID").toString().toStdString();
          patch.family =
              patchObj->getProperty("family").toString().toStdString();
          patch.character =
              patchObj->getProperty("character").toString().toStdString();
          patch.pluginUid = (int)patchObj->getProperty("vstPlugin");
          patch.expressionMapId =
              patchObj->getProperty("exprMap").toString().toStdString();
          patch.percussionMapId =
              patchObj->getProperty("percMap").toString().toStdString();
          patch.expectedPresetName = patchObj->getProperty("expectedPresetName")
                                         .toString()
                                         .toStdString();
          // Play as defaults, kept only for instruments the map lists.
          if (const auto *playAs = patchObj->getProperty("percPlayAs").getDynamicObject();
              playAs && !patch.percussionMapId.empty())
            if (auto *repository = db_.getLibraryRoutingRepository())
              if (const auto row = repository->getMap(LibraryMapKind::percussion, patch.percussionMapId))
                if (const auto map = compilePercussionMap(juce::String::fromUTF8(row->xml.c_str()))) {
                  const auto listed = map->instrumentsInOrder();
                  for (const auto &property : playAs->getProperties()) {
                    const auto mapInstrument = property.value.toString().toStdString();
                    if (std::find(listed.begin(), listed.end(), mapInstrument) != listed.end())
                      patch.percussionPlayAs[property.name.toString().toStdString()] = mapInstrument;
                  }
                }
          patch.setupComplete =
              !patchObj->hasProperty("setupComplete") ||
              (bool)patchObj->getProperty("setupComplete");

          // An isolated preview owns the newest explicitly configured state.
          if (libraryPatchPreviewHost_.captureState(
                  patchObj->hasProperty("previewId") ? patchObj->getProperty("previewId").toString().toStdString() : patch.id,
                  patch.pluginUid, patch.pluginState)) {
            // Captured successfully, including the valid empty-state case.
          } else if ((bool)patchObj->getProperty("hasPluginState")) {
            // Loading and saving a library without opening every plug-in must
            // not erase the catalog's stored default state. A newly duplicated
            // patch may explicitly inherit the source patch's saved state.
            if (auto *repository = db_.getLibraryRoutingRepository()) {
              auto existing = repository->getPatch(patch.id);
              if (!existing) {
                const auto sourcePatchId =
                    patchObj->getProperty("sourcePatchId").toString();
                if (sourcePatchId.isNotEmpty())
                  existing =
                      repository->getPatch(sourcePatchId.toStdString());
              }
              if (existing && existing->pluginUid == patch.pluginUid)
                patch.pluginState = existing->pluginState;
            }
          }

          patches.push_back(std::move(patch));
        }
      }
    } else if (auto *instArr =
                   data->getProperty("instruments").getArray()) {
      int sortOrder = 0;
      for (const auto &item : *instArr) {
        if (auto *instObj = item.getDynamicObject()) {
          fiddle::LibraryInstrumentRow inst;
          inst.libraryId = lib.id;
          inst.sortOrder = sortOrder++;
          inst.entityId = instObj->getProperty("entityID").toString();
          inst.name = instObj->getProperty("name").toString();
          inst.family = instObj->getProperty("family").toString();
          inst.category = instObj->getProperty("category").toString();
          auto sizeStr = instObj->getProperty("size").toString();
          inst.isSolo = (sizeStr != "section");
          inst.vstPlugin = instObj->getProperty("vstPlugin").toString();
          inst.exprMap = instObj->getProperty("exprMap").toString();
          inst.note = instObj->getProperty("note").toString();
          auto instNumProp = instObj->getProperty("instanceNums");
          if (instNumProp.isArray()) {
            inst.instanceNums.clear();
            for (const auto &v : *instNumProp.getArray())
              inst.instanceNums.push_back((int)v);
            if (inst.instanceNums.empty())
              inst.instanceNums.push_back(1);
          } else {
            // Legacy: single integer
            int n = instNumProp.isVoid() ? 1 : (int)instNumProp;
            inst.instanceNums = {n};
          }
          // Capture live plugin state from the mixer strip (if linked)
          juce::String stripId = instObj->getProperty("stripId").toString();
          if (stripId.isNotEmpty()) {
            if (auto *strip = mixer_.getStrip(stripId)) {
              inst.pluginUid = strip->pluginUid;
              strip->refreshPluginStateCache();
              inst.pluginState = strip->cachedPluginState();
            }
          }
          // Ensure pluginUid is populated from the vstPlugin string
          // even when no live strip was linked during this save.
          if (inst.pluginUid == 0 && inst.vstPlugin.isNotEmpty())
            inst.pluginUid = inst.vstPlugin.getIntValue();
          instruments.push_back(std::move(inst));
        }
      }
    }

    safeCallAsync(
        [this, lib = std::move(lib), instruments = std::move(instruments),
         patches = std::move(patches), usesPatchModel]() {
          if (usesPatchModel) {
            auto *repository = db_.getLibraryRoutingRepository();
            LibraryCatalogSnapshot target;
            target.id = lib.id.toStdString(); target.name = lib.name.toStdString();
            target.vendor = lib.vendor.toStdString(); target.variant = lib.variant.toStdString();
            target.exists = true; target.patches = patches;
            bool success = false;
            if (repository) {
              auto action = std::make_unique<LibraryCatalogAction>(*repository, std::move(target));
              success = action->isNoOp() || libraryUndoManager_.perform(std::move(action));
            }
            auto *result = new juce::DynamicObject();
            result->setProperty("id", lib.id); result->setProperty("success", success);
            juce::Array<juce::var> savedPatches;
            for (const auto &patch : patches) {
              auto *item = new juce::DynamicObject();
              item->setProperty("id", juce::String(patch.id));
              item->setProperty("hasPluginState", !patch.pluginState.empty());
              item->setProperty("setupComplete", patch.setupComplete);
              savedPatches.add(juce::var(item));
            }
            result->setProperty("patches", juce::var(savedPatches));
            result->setProperty("message", success ? "Library saved" :
              "Could not save the library. A removed patch may still be assigned to a chair. Your draft has been kept.");
            broadcastMessage("librarySaveResult", juce::var(result));
            if (!success) return;
          } else {
            db_.saveLibrary(lib, instruments);
            libraryUndoManager_.clear(); // Legacy callers cannot retain stale catalog history.
          }

          // Broadcast updated library list
          auto libs = db_.listLibraries();
          juce::Array<juce::var> arr;
          for (const auto &l : libs) {
            auto *obj = new juce::DynamicObject();
            obj->setProperty("id", l.id);
            obj->setProperty("name", l.name);
            obj->setProperty("vendor", l.vendor);
            obj->setProperty("variant", l.variant);
            arr.add(juce::var(obj));
          }
          broadcastMessage("setLibraryList", juce::var(arr));
          pushLayerCatalog();
          // Catalog edits can make individual chair layers eligible for a
          // refresh even though the project itself has not changed yet.
          pushMixerState(false);
          pushLibraryLayerStatus();
        });
    return;
  });
  jsRouter_.registerHandler("loadLibrary", [this](const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();
    if (args.isEmpty())
      return;

    juce::String libraryId = args[0].toString();
    safeCallAsync([this, libraryId]() {
      auto libs = db_.listLibraries();
      fiddle::LibraryRow foundLib;
      bool found = false;
      for (const auto &lib : libs) {
        if (lib.id == libraryId) {
          foundLib = lib;
          found = true;
          break;
        }
      }
      if (!found)
        return;

      libraryPatchPreviewHost_.closeAll();

      auto instruments = db_.loadLibraryInstruments(libraryId);
      std::vector<fiddle::LibraryPatchRow> patches;
      auto *repository = db_.getLibraryRoutingRepository();
      if (repository)
        patches = repository->listPatches(libraryId.toStdString());

      auto *result = new juce::DynamicObject();
      result->setProperty("id", foundLib.id);
      result->setProperty("name", foundLib.name);
      result->setProperty("vendor", foundLib.vendor);
      result->setProperty("variant", foundLib.variant);

      juce::Array<juce::var> patchArr;
      if (!patches.empty()) {
        for (const auto &patch : patches) {
          libraryPatchPreviewHost_.seedState(patch.id, patch.pluginUid, patch.pluginState);
          auto *patchObj = new juce::DynamicObject();
          patchObj->setProperty("id", juce::String(patch.id));
          patchObj->setProperty("entityID",
                                juce::String(patch.instrumentEntityId));
          patchObj->setProperty("name", juce::String(patch.name));
          patchObj->setProperty("family", juce::String(patch.family));
          patchObj->setProperty("character", juce::String(patch.character));
          patchObj->setProperty("vstPlugin", patch.pluginUid);
          patchObj->setProperty("exprMap",
                                juce::String(patch.expressionMapId));
          patchObj->setProperty("percMap",
                                juce::String(patch.percussionMapId));
          patchObj->setProperty("expectedPresetName",
                                juce::String(patch.expectedPresetName));
          auto *playAs = new juce::DynamicObject();
          for (const auto &[instrument, mapInstrument] : patch.percussionPlayAs)
            playAs->setProperty(juce::Identifier(juce::String(instrument)), juce::String(mapInstrument));
          patchObj->setProperty("percPlayAs", juce::var(playAs));
          patchObj->setProperty("setupComplete", patch.setupComplete);
          patchObj->setProperty("pluginUid", patch.pluginUid);
          patchObj->setProperty("hasPluginState", !patch.pluginState.empty());
          patchObj->setProperty("usageCount",
                                repository->patchUsageCount(patch.id));
          patchArr.add(juce::var(patchObj));
        }
      } else {
        // A best-effort one-time view of pre-redesign library rows. Saving the
        // library assigns stable patch UUIDs and writes the new catalog.
        for (const auto &inst : instruments) {
          auto *patchObj = new juce::DynamicObject();
          patchObj->setProperty("id", juce::Uuid().toString());
          patchObj->setProperty("entityID", inst.entityId);
          patchObj->setProperty("name", inst.name);
          patchObj->setProperty("family", inst.family);
          patchObj->setProperty("character",
                                inst.isSolo ? "solo" : "section");
          patchObj->setProperty("vstPlugin", inst.pluginUid);
          patchObj->setProperty("exprMap", inst.exprMap);
          patchObj->setProperty("pluginUid", inst.pluginUid);
          patchObj->setProperty("hasPluginState",
                                inst.pluginState.getSize() > 0);
          patchObj->setProperty("usageCount", 0);
          patchArr.add(juce::var(patchObj));
        }
      }
      result->setProperty("patches", juce::var(patchArr));

      broadcastMessage("setLibraryData", juce::var(result));
    });
    return;
  });
  jsRouter_.registerHandler("deleteLibrary", [this](const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();
    if (args.isEmpty())
      return;

    juce::String libraryId = args[0].toString();
    safeCallAsync([this, libraryId]() {
      if (auto *repository = db_.getLibraryRoutingRepository()) {
        const auto patches =
            repository->listPatches(libraryId.toStdString());
        int referencedPatchCount = 0;
        int layerReferenceCount = 0;
        for (const auto &patch : patches) {
          const int usageCount = repository->patchUsageCount(patch.id);
          if (usageCount > 0) {
            ++referencedPatchCount;
            layerReferenceCount += usageCount;
          }
        }
        if (referencedPatchCount > 0) {
          broadcastMessage(
              "setLibraryDeleteResult",
              juce::var("Cannot delete this library: " +
                        juce::String(referencedPatchCount) +
                        (referencedPatchCount == 1 ? " patch is" :
                                                     " patches are") +
                        " used by " + juce::String(layerReferenceCount) +
                        (layerReferenceCount == 1 ? " layer" : " layers")));
          return;
        }
      }
      auto *repository = db_.getLibraryRoutingRepository();
      LibraryCatalogSnapshot target;
      target.id = libraryId.toStdString();
      if (!repository || !libraryUndoManager_.perform(
          std::make_unique<LibraryCatalogAction>(*repository, std::move(target)))) {
        broadcastMessage("setLibraryDeleteResult", juce::var("Could not delete the library. Nothing was changed."));
        return;
      }

      auto libs = db_.listLibraries();
      juce::Array<juce::var> arr;
      for (const auto &l : libs) {
        auto *obj = new juce::DynamicObject();
        obj->setProperty("id", l.id);
        obj->setProperty("name", l.name);
        obj->setProperty("vendor", l.vendor);
        obj->setProperty("variant", l.variant);
        arr.add(juce::var(obj));
      }
      broadcastMessage("setLibraryList", juce::var(arr));
      pushLayerCatalog();
    });
    return;
  });
  jsRouter_.registerHandler("undo", [this](const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();

    safeCallAsync([this]() {
      if (undoManager_.undo()) {
        saveAllStripsToDB(false);
        pushMixerState();
        pushGroupBusState();
        pushMasterAudioState();
        scheduleStateRebuild();
        if (undoManager_.isAtSavePoint()) {
          stateManager_.clearDirty();
          broadcastMessage("setDirtyState", false);
          pushConfigStatus();
        }
      }
    });
    return;
  });
  jsRouter_.registerHandler("redo", [this](const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();

    safeCallAsync([this]() {
      if (undoManager_.redo()) {
        saveAllStripsToDB(false);
        pushMixerState();
        pushGroupBusState();
        pushMasterAudioState();
        scheduleStateRebuild();
        if (undoManager_.isAtSavePoint()) {
          stateManager_.clearDirty();
          broadcastMessage("setDirtyState", false);
          pushConfigStatus();
        }
      }
    });
    return;
  });
  jsRouter_.registerHandler(
      "requestMixerState", [this](const juce::var &payload) {
        juce::Array<juce::var> args;
        if (payload.isArray())
          args = *payload.getArray();

        safeCallAsync([this]() {
          pushMixerState(false);
          pushGroupBusState();
          pushMasterAudioState();
          pushMixerMeters();
        });
        return;
      });
  jsRouter_.registerHandler(
      "getAvailableInputs", [this](const juce::var &payload) {
        juce::Array<juce::var> args;
        if (payload.isArray())
          args = *payload.getArray();

        safeCallAsync([this]() {
          juce::String json = masterList_.getChannelMapAsJson();
          broadcastMessage("setAvailableInputs", juce::JSON::parse(json));
        });
        return;
      });
  jsRouter_.registerHandler(
      "setPlaybackDelay", [this](const juce::var &payload) {
        juce::Array<juce::var> args;
        if (payload.isArray())
          args = *payload.getArray();

        if (args.size() >= 1) {
          int ms = static_cast<int>(args[0]);
          safeCallAsync([this, ms]() { changePlaybackDelay(ms); });
        }
        return;
      });
  jsRouter_.registerHandler(
      "getPlaybackDelay", [this](const juce::var &payload) {
        juce::Array<juce::var> args;
        if (payload.isArray())
          args = *payload.getArray();

        safeCallAsync([this]() {
          int ms = mixer_.getPlaybackDelayMs();
          broadcastMessage("setPlaybackDelay", juce::var(ms));
        });
        return;
      });
  jsRouter_.registerHandler("requestBranches",
                            [this](const juce::var &payload) {
                              safeCallAsync([this]() { pushBranches(); });
                              return;
                            });
  jsRouter_.registerHandler(
      "requestCurrentBranch", [this](const juce::var &payload) {
        safeCallAsync([this]() {
          if (versionStore_) {
            auto b = versionStore_->getStorage().getBranch(currentBranchId_);
            if (b) {
              broadcastMessage("setCurrentBranch",
                               juce::var(juce::String(currentBranchId_)));
              return;
            }
          }
          broadcastMessage("setCurrentBranch",
                           juce::var(juce::String("default")));
        });
        return;
      });
  jsRouter_.registerHandler("openHistoryWindow", [this](
                                                     const juce::var &payload) {
    safeCallAsync([this]() { showHistoryWindow(); });
    return;
  });
  jsRouter_.registerHandler("showLibraryManagerWindow", [this](
                                                           const juce::var &) {
    safeCallAsync([this]() { showLibraryManagerWindow(); });
    return;
  });
  jsRouter_.registerHandler("dismissRestoreReport", [this](const juce::var &) {
    safeCallAsync([this]() {
      // A dismissed list of changes stays dismissed across reconnects for
      // this run of Fiddle.
      if (const auto *changes = restoreReport_["changes"].getArray(); changes && !changes->isEmpty()) {
        std::vector<juce::String> list;
        for (const auto &change : *changes) list.push_back(change.toString());
        dismissedChanges_ = changesKey(currentVersionId_, list);
      }
      setRestoreReport({});
    });
  });
  // A project whose setup isn't here uses the current one from now on.
  jsRouter_.registerHandler("useCurrentSetupForProject", [this](const juce::var &) {
    safeCallAsync([this]() { bindUnresolvedProject(); });
  });
  // Try again to load the connected project's setup (after saving edits).
  jsRouter_.registerHandler("retryProjectRestore", [this](const juce::var &) {
    safeCallAsync([this]() {
      if (!unresolvedProject_) return;
      const auto request = *unresolvedProject_;
      restoreDoricoProject(request.legacyBranchName, request.branchId,
                           request.versionId, request.projectId);
    });
  });
  // Undo a pending Fiddle move applied when the Dorico project opened.
  jsRouter_.registerHandler("revertProjectReassignment", [this](const juce::var &) {
    safeCallAsync([this]() { revertProjectReassignment(); });
  });
  jsRouter_.registerHandler("requestDoricoProjects", [this](const juce::var &) {
    safeCallAsync([this]() { pushDoricoProjects(); });
  });
  jsRouter_.registerHandler("moveDoricoProjects", [this](const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();
    std::vector<std::string> projectIds;
    if (args.size() >= 1 && args[0].isArray()) {
      for (const auto &v : *args[0].getArray()) {
        const auto id = v.toString().toStdString();
        if (!id.empty())
          projectIds.push_back(id);
      }
    }
    const std::string targetBranchId =
        args.size() >= 2 ? args[1].toString().toStdString() : std::string();
    const std::string targetVersionId =
        args.size() >= 3 ? args[2].toString().toStdString() : std::string();

    safeCallAsync([this, projectIds, targetBranchId, targetVersionId]() {
      const auto sendResult = [this](bool ok, const juce::String &message) {
        auto *res = new juce::DynamicObject();
        res->setProperty("ok", ok);
        res->setProperty("message", message);
        broadcastMessage("doricoProjectsActionResult", juce::var(res));
      };
      auto *repo = db_.getDoricoProjectRepository();
      if (!repo || !versionStore_) {
        sendResult(false, "Project database unavailable");
        return;
      }
      if (projectIds.empty() || targetBranchId.empty()) {
        sendResult(false, "Select at least one Dorico project and a target branch");
        return;
      }
      const auto resolvedTarget = versionStore_->resolveProjectRestoreTarget(
          targetBranchId, targetVersionId, "");
      if (!resolvedTarget) {
        sendResult(false, "Target branch or version no longer exists");
        return;
      }

      // Queue pending move for all selected projects first.
      if (!repo->setPendingMove(projectIds, targetBranchId, targetVersionId)) {
        sendResult(false, "Could not save project move");
        return;
      }

      // If the currently connected Dorico project is among them, apply right away.
      bool switchedLive = false;
      bool liveSwitchFailed = false;
      const bool includesActive =
          doricoConnected_ && !activeDoricoProjectId_.empty() &&
          std::find(projectIds.begin(), projectIds.end(), activeDoricoProjectId_) !=
              projectIds.end();
      if (includesActive) {
        const auto activeBefore = repo->findById(activeDoricoProjectId_);
        const bool dirtyOk = !stateManager_.isDirty() || saveConfig();
        const auto liveTarget =
            dirtyOk ? versionStore_->resolveProjectRestoreTarget(
                          targetBranchId, targetVersionId, "")
                    : std::nullopt;
        if (liveTarget && loadStoredVersion(liveTarget->versionId,
                                            liveTarget->branchId, true)) {
          switchedLive = true;
          unresolvedProject_.reset();
          pushConfigStatus();
          RestoreReportInput report;
          report.outcome = RestoreOutcome::reassigned;
          std::optional<PlaybackTemplateRecord::Lines> savedTemplate;
          if (activeBefore) {
            report.projectName = juce::String(activeBefore->displayName);
            report.savedBranchName = juce::String(activeBefore->savedBranchName);
            if (report.savedBranchName.isEmpty() && !activeBefore->lastBranchId.empty())
              report.savedBranchName = branchNameOf(activeBefore->lastBranchId);
            const bool originalExists =
                (!activeBefore->lastBranchId.empty() ||
                 !activeBefore->lastVersionId.empty() ||
                 !activeBefore->savedBranchName.empty()) &&
                (activeBefore->lastBranchId != liveTarget->branchId ||
                 activeBefore->lastVersionId != liveTarget->versionId) &&
                versionStore_
                    ->resolveProjectRestoreTarget(activeBefore->lastBranchId,
                                                  activeBefore->lastVersionId,
                                                  activeBefore->savedBranchName)
                    .has_value();
            if (originalExists) {
              preReassignmentRequest_ = DoricoProjectRequest{
                  activeBefore->savedBranchName, activeBefore->lastBranchId,
                  activeBefore->lastVersionId, activeDoricoProjectId_};
              report.canRevertReassignment = true;
            }
            if (!activeBefore->lastVersionId.empty())
              savedTemplate = templateLinesForVersion(activeBefore->lastVersionId);
          }
          projectTemplate_ = savedTemplate;
          broadcastTemplateDirty();
          report.branchName = branchNameOf(liveTarget->branchId);
          report.changes = environmentChangesSince(liveTarget->versionId);
          if (savedTemplate && *savedTemplate != chairTemplateLines()) {
            report.changes.push_back(
                "Chairs or bridge maps changed from this project's saved setup — "
                "reapply Fiddle's playback template in Dorico.");
          }
          setRestoreReport(buildRestoreReport(report));
        } else {
          liveSwitchFailed = true;
        }
      }

      pushDoricoProjects();
      const auto targetLabel = branchNameOf(resolvedTarget->branchId);
      const auto count = static_cast<int>(projectIds.size());
      juce::String msg =
          count == 1 ? "Queued move for 1 Dorico project to \"" + targetLabel + "\""
                     : "Queued move for " + juce::String(count) +
                           " Dorico projects to \"" + targetLabel + "\"";
      if (switchedLive && count == 1)
        msg = "Switched connected project to \"" + targetLabel +
              "\" (save in Dorico to persist)";
      else if (switchedLive)
        msg += " (switched connected project immediately)";
      else if (liveSwitchFailed)
        msg += " (connected project will switch on next open)";
      sendResult(true, msg);
    });
  });
  jsRouter_.registerHandler("cancelDoricoProjectMove", [this](const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();
    const std::string projectId =
        args.size() >= 1 ? args[0].toString().toStdString() : std::string();
    safeCallAsync([this, projectId]() {
      if (auto *repo = db_.getDoricoProjectRepository(); repo && !projectId.empty()) {
        if (doricoConnected_ && projectId == activeDoricoProjectId_) {
          if (preReassignmentRequest_) {
            revertProjectReassignment();
            return;
          }
          repo->clearPendingMove(projectId);
          if (restoreReport_["kind"].toString() == "reassigned")
            setRestoreReport({});
          pushDoricoProjects();
          auto *res = new juce::DynamicObject();
          res->setProperty("ok", true);
          res->setProperty("message",
                           "Cancelled queued move (the currently loaded setup stays active until you switch)");
          broadcastMessage("doricoProjectsActionResult", juce::var(res));
          return;
        }
        repo->clearPendingMove(projectId);
        pushDoricoProjects();
      }
    });
  });
  jsRouter_.registerHandler("renameDoricoProject", [this](const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();
    const std::string projectId =
        args.size() >= 1 ? args[0].toString().toStdString() : std::string();
    const std::string newName =
        args.size() >= 2 ? args[1].toString().trim().toStdString() : std::string();
    safeCallAsync([this, projectId, newName]() {
      if (auto *repo = db_.getDoricoProjectRepository();
          repo && !projectId.empty() && !newName.empty()) {
        repo->rename(projectId, newName);
        pushDoricoProjects();
      }
    });
  });
  jsRouter_.registerHandler("forgetDoricoProject", [this](const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();
    const std::string projectId =
        args.size() >= 1 ? args[0].toString().toStdString() : std::string();
    safeCallAsync([this, projectId]() {
      auto *res = new juce::DynamicObject();
      if (doricoConnected_ && projectId == activeDoricoProjectId_) {
        res->setProperty("ok", false);
        res->setProperty("message", "Close the project in Dorico before forgetting it");
        broadcastMessage("doricoProjectsActionResult", juce::var(res));
        return;
      }
      if (auto *repo = db_.getDoricoProjectRepository(); repo && !projectId.empty()) {
        const bool ok = repo->remove(projectId);
        pushDoricoProjects();
        res->setProperty("ok", ok);
        res->setProperty("message", ok ? "Project removed from list" : "Could not remove project");
        broadcastMessage("doricoProjectsActionResult", juce::var(res));
      }
    });
  });
  jsRouter_.registerHandler("dismissConnectionWarning", [this](
                                                          const juce::var &) {
    safeCallAsync([this]() {
      connectionWarning_.clear();
      broadcastMessage("setConnectionWarning", juce::String());
    });
    return;
  });
  jsRouter_.registerHandler("dismissMetronomeWarning", [this](
                                                         const juce::var &) {
    safeCallAsync([this]() {
      if (metronomeHealth_.dismiss())
        pushMetronomeStatus();
    });
    return;
  });
  jsRouter_.registerHandler("requestDagHistory",
                            [this](const juce::var &payload) {
                              safeCallAsync([this]() { pushDagHistory(); });
                              return;
                            });
  jsRouter_.registerHandler("createBranch", [this](const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();
    if (args.size() > 0 && versionStore_) {
      std::string branchName = args[0].toString().toStdString();
      // Optional second arg: a specific version UUID to branch from.
      // If omitted, save the working state on a named branch rooted at the
      // loaded version, without first changing the old branch's head.
      std::string fromVersionId =
          (args.size() > 1) ? args[1].toString().toStdString() : "";
      safeCallAsync([this, branchName, fromVersionId]() {
        if (fromVersionId.empty()) {
          if (saveConfig(branchName))
            bindUnresolvedProject();
          return;
        }
        if (branchName.empty() ||
            versionStore_->getStorage().branchNameExists(branchName)) {
          pushLogMessage("<b>[Branch]</b> Name is empty or already in use", true);
          return;
        }
        auto newBranchId =
            versionStore_->createBranch(branchName, fromVersionId);
        if (newBranchId.empty()) {
          std::cerr << "[createBranch] Failed to create branch from version: "
                    << fromVersionId << std::endl;
          return;
        }
        if (!checkoutBranchById(newBranchId))
          std::cerr << "[createBranch] Failed to check out new branch: "
                    << newBranchId << std::endl;
        else
          bindUnresolvedProject();
      });
    }
    return;
  });
  jsRouter_.registerHandler("checkoutBranch", [this](const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();
    if (args.size() > 0 && versionStore_) {
      std::string branchId = args[0].toString().toStdString();
      safeCallAsync([this, branchId]() {
        if (!checkoutBranchById(branchId)) {
          std::cerr << "[checkoutBranch] Failed to find branch id: " << branchId
                    << std::endl;
        } else {
          std::cerr << "[checkoutBranch] Checked out branch id: " << branchId
                    << std::endl;
          bindUnresolvedProject();
        }
      });
    }
    return;
  });
  jsRouter_.registerHandler("switchProjectToBranch", [this](const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();
    const std::string branchId = args.size() > 0 ? args[0].toString().toStdString() : std::string();
    safeCallAsync([this, branchId]() {
      const auto sendResult = [this, &branchId](bool ok, const juce::String &name,
                                                const juce::String &error) {
        auto *res = new juce::DynamicObject();
        res->setProperty("ok", ok);
        res->setProperty("branchId", juce::String(branchId));
        if (name.isNotEmpty())
          res->setProperty("branchName", name);
        if (error.isNotEmpty())
          res->setProperty("error", error);
        broadcastMessage("projectBranchSwitchResult", juce::var(res));
      };

      if (!versionStore_ || branchId.empty()) {
        sendResult(false, {}, "No target branch selected.");
        return;
      }
      if (stateManager_.isDirty() && !saveConfig()) {
        sendResult(false, {}, "Could not save your current edits before switching setups.");
        return;
      }
      const auto targetName = branchNameOf(branchId);
      if (!checkoutBranchById(branchId)) {
        sendResult(false, targetName, "Could not switch to that branch.");
        return;
      }
      bindUnresolvedProject();
      sendResult(true, targetName.isNotEmpty() ? targetName : juce::String(branchId), {});
    });
    return;
  });
  jsRouter_.registerHandler("checkoutVersion", [this](
                                                   const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();
    if (args.size() > 0 && versionStore_) {
      std::string versionHash = args[0].toString().toStdString();
      safeCallAsync([this, versionHash]() {
        auto verOpt = versionStore_->getVersion(versionHash);
        if (!verOpt) {
          std::cerr << "[checkoutVersion] Version not found: " << versionHash
                    << std::endl;
          return;
        }
        if (!loadStoredVersion(versionHash, verOpt->branchId, true)) {
          std::cerr << "[checkoutVersion] State not found for: " << versionHash
                    << std::endl;
        } else {
          bindUnresolvedProject();
        }
      });
    }
    return;
  });
  jsRouter_.registerHandler("mergeBranch", [this](const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();
    if (args.size() >= 2 && versionStore_) {
      std::string sourceBranchId = args[0].toString().toStdString();
      std::string targetBranchId = args[1].toString().toStdString();
      safeCallAsync([this, sourceBranchId, targetBranchId]() {
        using MR = fiddle::versioning::MergeResult;
        auto result = versionStore_->merge(sourceBranchId, targetBranchId);

        auto *obj = new juce::DynamicObject();
        obj->setProperty("ok", result.kind != MR::Error);
        obj->setProperty("kind", result.kind == MR::FastForward ? "fast-forward"
                                 : result.kind == MR::ThreeWay  ? "three-way"
                                                                : "error");
        obj->setProperty("error", juce::String(result.error));

        if (result.kind != MR::Error) {
          // If the current branch was the merge target, reload the mixer with
          // the merged state.
          if (targetBranchId == currentBranchId_)
            loadStoredVersion(result.newHeadId, targetBranchId, true);
          pushBranches();
          pushDagHistory();
          pushDoricoProjects();
        }
        broadcastMessage("mergeResult", juce::var(obj));
      });
    }
    return;
  });
  jsRouter_.registerHandler("deleteVersion", [this](const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();
    std::cerr << "[IPC] deleteVersion: args.size=" << args.size()
              << " versionStore=" << (versionStore_ ? "ok" : "null")
              << std::endl;
    if (args.size() > 0 && versionStore_) {
      std::string versionHash = args[0].toString().toStdString();
      std::cerr << "[IPC] deleteVersion hash=" << versionHash << std::endl;
      safeCallAsync([this, versionHash]() {
        auto result = versionStore_->deleteVersion(versionHash);
        auto *obj = new juce::DynamicObject();
        obj->setProperty("ok", result.success);
        obj->setProperty("error", juce::String(result.error));
        if (result.success) {
          // If the deletion caused the owning branch to be auto-deleted and
          // that branch was the one we're currently on, switch to a survivor.
          if (!result.deletedBranchId.empty() &&
              result.deletedBranchId == currentBranchId_) {
            auto allBranches = versionStore_->getStorage().listBranches();
            if (!allBranches.empty()) {
              const auto survivor = std::get<0>(allBranches[0]);
              std::cerr << "[IPC] deleteVersion: branch auto-deleted; "
                           "switched to "
                        << survivor << std::endl;
              checkoutBranchById(survivor);
            }
          }
          if (auto *repo = db_.getDoricoProjectRepository())
            repo->handleVersionDeleted(versionHash, result.deletedBranchId);
          pushBranches();
          pushDagHistory();
          pushDoricoProjects();
        }
        broadcastMessage("deleteResult", juce::var(obj));
      });
    }
    return;
  });
  jsRouter_.registerHandler("saveConfig", [this](const juce::var &payload) {
    juce::Array<juce::var> args;
    if (payload.isArray())
      args = *payload.getArray();

    safeCallAsync([this]() { saveConfig(); });
    return;
  });
}

std::vector<LayerRow> MainComponent::kitLinkedLayers(const LayerRow &layer) {
  std::vector<LayerRow> result{layer};
  auto *repository = db_.getLibraryRoutingRepository();
  const auto chair = repository ? repository->getChair(layer.chairId) : std::nullopt;
  if (!chair || chair->kitId.empty() || layer.patchId.empty())
    return result;
  for (const auto &other : repository->listChairs()) {
    if (other.kitId != chair->kitId) continue;
    for (const auto &row : repository->listLayers(other.id))
      if (row.id != layer.id && row.patchId == layer.patchId)
        result.push_back(row);
  }
  return result;
}

// One Undo step. Messages go to the UI as before; the result is for the
// agent tools (AgentControl.cpp).
MainComponent::LayerEditResult
MainComponent::addChairLayers(const std::string &chairId,
                              const std::string &patchId, bool wholeKit) {
  LayerEditResult result;
  auto *repository = db_.getLibraryRoutingRepository();
  const auto chair = repository ? repository->getChair(chairId) : std::nullopt;
  const auto patch = repository ? repository->getPatch(patchId) : std::nullopt;
  if (!chair || !patch) {
    result.error = "Could not find the chair or patch";
    broadcastMessage("layerOperationResult", juce::var(result.error));
    return result;
  }
  const auto instantiate = [this, repository](const LayerRow &layer) {
    const auto layerChair = repository->getChair(layer.chairId);
    const auto layerPatch = repository->getPatch(layer.patchId);
    return layerChair && layerPatch &&
           instantiateLayer(layer, *layerChair, &*layerPatch,
                            juce::String(layer.libraryName));
  };
  const auto changed = [this](bool success) {
    if (!success) {
      broadcastMessage("layerOperationResult",
                       juce::var("Could not change the layer"));
      return;
    }
    saveAllStripsToDB();
    pushChairState();
    pushMixerState();
    scheduleStateRebuild();
  };
  const auto nextPosition = [repository](const std::string &id) {
    int position = 0;
    for (const auto &existing : repository->listLayers(id))
      position = std::max(position, existing.position + 1);
    return position;
  };
  std::vector<std::string> targets{chairId};
  if (wholeKit && !chair->kitId.empty())
    for (const auto &other : repository->listChairs()) {
      if (other.id == chairId || other.kitId != chair->kitId) continue;
      const auto layers = repository->listLayers(other.id);
      if (std::none_of(layers.begin(), layers.end(),
                       [&](const LayerRow &layer) { return layer.patchId == patchId; }))
        targets.push_back(other.id);
    }
  std::vector<std::string> layerIds;
  const auto add = [&](const std::string &target, AddChairLayerAction::Changed onChange) {
    auto action = std::make_unique<AddChairLayerAction>(
        *repository, mixer_, target, patchId, nextPosition(target), instantiate, std::move(onChange));
    layerIds.push_back(action->layerId());
    return action;
  };
  if (targets.size() == 1) {
    result.ok = undoManager_.perform(add(chairId, changed));
  } else {
    std::vector<std::unique_ptr<UndoableAction>> members;
    for (const auto &target : targets)
      members.push_back(add(target, [](bool) {}));
    result.ok = undoManager_.perform(std::make_unique<GroupedLayerAction>(
        "Add layer '" + juce::String(patch->name) + "' to kit '" + juce::String(chair->kitName) + "'",
        std::move(members), changed));
  }
  if (result.ok)
    result.layerIds = std::move(layerIds);
  else
    result.error = "Could not add the layer. Its plug-in may be unavailable.";
  return result;
}

MainComponent::LayerEditResult
MainComponent::removeChairLayers(const std::string &layerId, bool wholeKit) {
  LayerEditResult result;
  auto *repository = db_.getLibraryRoutingRepository();
  const auto layer = repository ? repository->getLayer(layerId) : std::nullopt;
  if (!layer || !mixer_.getStrip(juce::String(layerId))) {
    result.error = "Could not remove the layer";
    broadcastMessage("layerOperationResult", juce::var(result.error));
    return result;
  }
  const auto changed = [this](bool success) {
    if (!success) {
      broadcastMessage("layerOperationResult",
                       juce::var("Could not change the layer"));
      return;
    }
    // Also run on undo/redo: persist the retained live setup and
    // refresh chair membership, not just the visible strip list.
    saveAllStripsToDB();
    pushChairState();
    pushMixerState();
    scheduleStateRebuild();
  };
  const auto linked = wholeKit ? kitLinkedLayers(*layer) : std::vector<LayerRow>{*layer};
  if (linked.size() == 1) {
    result.ok = undoManager_.perform(std::make_unique<RemoveChairLayerAction>(
        *repository, mixer_, *layer, changed));
  } else {
    std::vector<std::unique_ptr<UndoableAction>> members;
    for (const auto &row : linked)
      members.push_back(std::make_unique<RemoveChairLayerAction>(*repository, mixer_, row, [](bool) {}));
    const auto chair = repository->getChair(layer->chairId);
    result.ok = undoManager_.perform(std::make_unique<GroupedLayerAction>(
        "Remove layer '" + juce::String(layer->patchName) + "' from kit '" +
            juce::String(chair ? chair->kitName : std::string()) + "'",
        std::move(members), changed));
  }
  if (result.ok)
    for (const auto &row : linked) result.layerIds.push_back(row.id);
  else
    result.error = "Could not remove the layer";
  return result;
}

void MainComponent::chairEditChanged(bool success) {
  if (!success) {
    broadcastMessage("chairOperationResult", juce::var("Could not change the chair; no edit was applied"));
    return;
  }
  // Also run on Undo/Redo. Preserve live layer settings rather than reloading
  // possibly stale catalog/session rows after a metadata-only chair edit.
  saveAllStripsToDB(false);
  pushChairState();
  pushMixerState();
  broadcastTemplateDirty();
  scheduleStateRebuild();
}

void MainComponent::pushChairState() {
  juce::Array<juce::var> result;
  if (auto *repository = db_.getLibraryRoutingRepository()) {
    const auto &scoreOrder = instrumentBrowser_.getScoreOrder();
    for (const auto &chair : repository->listChairs()) {
      auto *obj = new juce::DynamicObject();
      obj->setProperty("id", juce::String(chair.id));
      obj->setProperty("entityID", juce::String(chair.instrumentEntityId));
      obj->setProperty("name", juce::String(chair.name));
      obj->setProperty("family", juce::String(chair.family));
      obj->setProperty("role",
                       chair.role == DoricoRole::solo ? "solo" : "section");
      obj->setProperty("ordinal", chair.ordinal);
      obj->setProperty("displayOrder", chair.displayOrder);
      const auto order =
          scoreOrder.find(juce::String(chair.instrumentEntityId));
      obj->setProperty("scoreOrder",
                       order != scoreOrder.end() ? order->second : 99999);
      obj->setProperty("flatIndex", chair.flatIndex);
      obj->setProperty("kitId", juce::String(chair.kitId));
      obj->setProperty("kitName", juce::String(chair.kitName));
      obj->setProperty("port", chair.flatIndex / 16);
      obj->setProperty("channel", chair.flatIndex % 16);
      obj->setProperty(
          "layerCount",
          static_cast<int>(repository->listLayers(chair.id).size()));
      result.add(juce::var(obj));
    }
  }
  broadcastMessage("setChairState", juce::var(result));
  pushBridgeMapState();
}

void MainComponent::pushLayerCatalog() {
  juce::Array<juce::var> result;
  auto *repository = db_.getLibraryRoutingRepository();
  if (!repository) {
    broadcastMessage("setLayerCatalog", juce::var(result));
    return;
  }

  std::map<std::string, juce::String> libraryNames;
  for (const auto &library : db_.listLibraries())
    libraryNames[library.id.toStdString()] = library.name;

  for (const auto &patch : repository->listPatches()) {
    auto *obj = new juce::DynamicObject();
    obj->setProperty("id", juce::String(patch.id));
    obj->setProperty("libraryId", juce::String(patch.libraryId));
    obj->setProperty("libraryName", libraryNames[patch.libraryId]);
    obj->setProperty("name", juce::String(patch.name));
    obj->setProperty("entityID", juce::String(patch.instrumentEntityId));
    obj->setProperty("family", juce::String(patch.family));
    obj->setProperty("character", juce::String(patch.character));
    obj->setProperty("pluginUid", patch.pluginUid);
    obj->setProperty("expressionMapId",
                     juce::String(patch.expressionMapId));
    obj->setProperty("percussionMapId",
                     juce::String(patch.percussionMapId));
    result.add(juce::var(obj));
  }
  broadcastMessage("setLayerCatalog", juce::var(result));
}

bool MainComponent::refreshLayersFromPatch(const LibraryPatchRow &patch,
                                          const std::vector<LayerRow> &layers) {
  auto *repository = db_.getLibraryRoutingRepository();
  if (!repository || layers.empty()) return false;
  LayerLibrarySetup setup;
  setup.row.patchName = patch.name;
  setup.row.libraryId = patch.libraryId;
  for (const auto &library : db_.listLibraries())
    if (library.id.toStdString() == patch.libraryId)
      setup.row.libraryName = library.name.toStdString();
  setup.row.pluginUid = patch.pluginUid;
  setup.row.pluginState = patch.pluginState;
  setup.row.expressionMapId = patch.expressionMapId;
  setup.row.percussionMapId = patch.percussionMapId;
  setup.percussionMap = loadPercussionMap(patch.percussionMapId);
  setup.row.sourcePatchRevision = patch.revision;
  // Keep a missing player's identity/state even if it isn't in today's scan.
  setup.instrument.description.uniqueId = patch.pluginUid;
  for (const auto &desc : pluginScanner_.getKnownPluginList().getTypes())
    if (desc.uniqueId == patch.pluginUid) setup.instrument.description = desc;
  if (!patch.pluginState.empty())
    setup.instrument.state.append(patch.pluginState.data(), patch.pluginState.size());
  if (!patch.expressionMapId.empty()) {
    auto map = loadStoredExpressionMap(patch.expressionMapId);
    setup.expressionMap = std::move(map.data);
    setup.expressionMapPath = std::move(map.sourcePath);
    setup.expressionMapSourceXml = std::move(map.sourceXml);
  }
  std::vector<LayerLibrarySetup> targets;
  for (const auto &layer : layers) {
    auto target = setup;
    target.row.id = layer.id;
    target.row.chairId = layer.chairId;
    target.row.patchId = layer.patchId;
    // Bypass is a layer control, not a library default.
    if (auto *strip = mixer_.getStrip(juce::String(layer.id))) {
      target.instrument.bypassed = strip->isPluginBypassed();
      // Play as comes from the patch's default for this chair's instrument.
      const auto preset = patch.percussionPlayAs.find(strip->instrumentEntityId.toStdString());
      target.percussionMap = keepingPlayAs(std::move(target.percussionMap),
                                           preset == patch.percussionPlayAs.end() ? std::string{} : preset->second);
      target.row.percussionPlayAs = target.percussionMap.playAs;
    }
    targets.push_back(std::move(target));
  }
  const auto description = layers.size() == 1
      ? "Update layer '" + juce::String(patch.name) + "' from library"
      : "Update " + juce::String((int)layers.size()) + " layers from '" + juce::String(patch.name) + "'";
  return undoManager_.perform(std::make_unique<LayerLibrarySetupAction>(
      *repository, mixer_, std::move(targets), description,
      [safeThis = juce::Component::SafePointer<MainComponent>(this)](const juce::String &id) {
        if (safeThis) safeThis->layerLibrarySetupSettled(id);
      }));
}

void MainComponent::layerLibrarySetupSettled(const juce::String &stripId) {
  if (auto *strip = mixer_.getStrip(stripId)) {
    (void)strip->consumePluginChangeNotification();
    (void)strip->consumePluginExplicitEditNotification();
    (void)strip->consumePluginNonParameterStateChangeNotification();
    pluginFingerprints_[stripId] = {strip->pluginUid, strip->pluginParameterFingerprint()};
    pluginStateSettleUntilMs_[stripId] = juce::Time::getMillisecondCounter() + kPluginStateSettleMs;
  }
  // UndoManager advances its saved identity after the action returns. Defer
  // persistence/UI so an async completion cannot dirty a restored save point.
  safeCallAsync([this] {
    saveAllStripsToDB(false);
    const bool dirty = !undoManager_.isAtSavePoint();
    pushMixerState(dirty);
    if (!dirty) {
      stateManager_.clearDirty();
      broadcastMessage("setDirtyState", false);
      pushConfigStatus();
    }
    scheduleStateRebuild();
  });
}

bool MainComponent::instantiateLayer(const LayerRow &layer,
                                     const ChairRow &chair,
                                     const LibraryPatchRow *patch,
                                     const juce::String &libraryName,
                                     LayerMapCache *cache) {
  MixerStrip *strip = mixer_.getStrip(juce::String(layer.id));
  const bool isNew = strip == nullptr;
  if (isNew) {
    auto newStrip = std::make_unique<MixerStrip>();
    newStrip->id = juce::String(layer.id);
    strip = newStrip.get();
    mixer_.insertStripAt(std::move(newStrip), mixer_.size());
  }
  if (!strip)
    return false;

  if (isNew)
    setupStripPluginSlot(*strip);

  strip->chairId = juce::String(chair.id);
  strip->patchId = juce::String(layer.patchId);
  strip->libraryId = juce::String(layer.libraryId);
  strip->layerName = juce::String(
      !layer.patchName.empty()
          ? layer.patchName
          : (patch ? patch->name : std::string{"Missing catalog patch"}));
  strip->library = libraryName;
  strip->missingPatchReference = patch == nullptr;
  strip->family = juce::String(chair.family);
  strip->isSolo = chair.role == DoricoRole::solo;
  strip->setInputAssignment(chair.flatIndex / 16, chair.flatIndex % 16);
  strip->setActive(layer.active);
  strip->setMuted(layer.muted);
  strip->setSoloed(layer.soloed);
  strip->setGainDb(layer.gainDb);
  strip->setInstrumentEntityId(juce::String(chair.instrumentEntityId));

  strip->setPluginMidiChannel(layer.pluginMidiChannel);

  const auto currentPercussionMapId =
      strip->percussionMap ? strip->percussionMap->entityId : std::string{};
  if (currentPercussionMapId != layer.percussionMapId || strip->percussionPlayAs != layer.percussionPlayAs) {
    PercussionMapAssignment assignment;
    if (cache) {
      auto it = cache->percussionMaps.find(layer.percussionMapId);
      if (it == cache->percussionMaps.end())
        it = cache->percussionMaps
                 .emplace(layer.percussionMapId,
                          loadPercussionMap(layer.percussionMapId))
                 .first;
      assignment = it->second;
    } else {
      assignment = loadPercussionMap(layer.percussionMapId);
    }
    strip->setPercussionMapAssignment(
        keepingPlayAs(std::move(assignment), layer.percussionPlayAs));
  }

  const auto currentMapId =
      strip->expressionMap ? strip->expressionMap->entityID : std::string{};
  if (currentMapId != layer.expressionMapId) {
    ExpressionMapAssignment assignment;
    if (cache) {
      auto it = cache->expressionMaps.find(layer.expressionMapId);
      if (it == cache->expressionMaps.end())
        it = cache->expressionMaps
                 .emplace(layer.expressionMapId,
                          loadStoredExpressionMap(layer.expressionMapId))
                 .first;
      assignment = it->second;
    } else {
      assignment = loadStoredExpressionMap(layer.expressionMapId);
    }
    strip->setExpressionMapAssignment(std::move(assignment));
  }

  if (isNew || strip->pluginUid != layer.pluginUid) {
    if (layer.pluginUid == 0) {
      strip->unloadPlugin();
      strip->pluginUid = 0;
    } else {
      juce::MemoryBlock pluginState;
      if (!layer.pluginState.empty())
        pluginState.append(layer.pluginState.data(), layer.pluginState.size());
      const juce::PluginDescription *knownDesc = nullptr;
      if (cache) {
        if (const auto it = cache->pluginsByUid.find(layer.pluginUid);
            it != cache->pluginsByUid.end())
          knownDesc = &it->second;
      }
      restoreStripPlugin(*strip, layer.pluginUid, pluginState, knownDesc);
    }
  }
  return true;
}

void MainComponent::syncMixerToLayers() {
  auto *repository = db_.getLibraryRoutingRepository();
  if (!repository)
    return;
  const auto chairs = repository->listChairs();

  std::map<std::string, juce::String> libraryNames;
  for (const auto &library : db_.listLibraries())
    libraryNames[library.id.toStdString()] = library.name;

  // Fetch all layers once and group by chairId instead of issuing N+1 queries.
  const auto allLayers = repository->listLayers();
  std::set<std::string> desiredLayerIds;
  std::map<std::string, std::vector<const LayerRow *>> layersByChair;
  for (const auto &layer : allLayers) {
    desiredLayerIds.insert(layer.id);
    layersByChair[layer.chairId].push_back(&layer);
  }

  std::vector<juce::String> obsoleteStripIds;
  for (auto *strip : mixer_.getAllStrips()) {
    if (desiredLayerIds.count(strip->id.toStdString()) == 0)
      obsoleteStripIds.push_back(strip->id);
  }
  for (const auto &stripId : obsoleteStripIds)
    mixer_.removeStrip(stripId);

  LayerMapCache cache;
  for (const auto &description :
       pluginScanner_.getKnownPluginList().getTypes())
    cache.pluginsByUid.emplace(description.uniqueId, description);
  std::map<std::string, std::optional<LibraryPatchRow>> patchCache;

  for (const auto &chair : chairs) {
    const auto chairLayersIt = layersByChair.find(chair.id);
    if (chairLayersIt == layersByChair.end())
      continue;
    for (const LayerRow *layer : chairLayersIt->second) {
      auto patchIt = patchCache.find(layer->patchId);
      if (patchIt == patchCache.end())
        patchIt = patchCache
                      .emplace(layer->patchId,
                               repository->getPatch(layer->patchId))
                      .first;
      const auto &patch = patchIt->second;
      const auto libraryName = !layer->libraryName.empty()
                                   ? juce::String(layer->libraryName)
                                   : patch ? libraryNames[patch->libraryId]
                                           : juce::String("Missing library");
      instantiateLayer(*layer, chair, patch ? &*patch : nullptr, libraryName,
                       &cache);
    }
  }
}

void MainComponent::installChairPlaybackTemplate() {
  broadcastMessage("chairTemplateResult",
                   juce::var(installChairPlaybackTemplateNow().message));
}

// Installs the playback template for the current chairs. The message is what
// the Chairs window shows; it starts with "Error:" or explains a refusal when
// ok is false.
MainComponent::TemplateInstallResult MainComponent::installChairPlaybackTemplateNow() {
  ensureInstrumentBrowserLoaded();
  ensureBridgeDataLoaded();
  if (isTransportStarted_.load(std::memory_order_acquire) || noteTracker.hasActiveNotes()) {
    return {false, "Error: Stop playback and release notes before installing a playback template"};
  }
  auto *repository = db_.getLibraryRoutingRepository();
  const auto chairs = repository ? repository->listChairs()
                                  : std::vector<ChairRow>{};
  if (chairs.empty()) {
    return {false, "Add at least one chair before installing"};
  }
  if (const auto status = templateStatus(); !status.downgradedMaps.empty()) {
    juce::StringArray parts;
    for (const auto &d : status.downgradedMaps)
      parts.add(d.label + " (r" + juce::String(d.currentRevision) + " vs installed r" + juce::String(d.installedRevision) + ")");
    return {false, "Error: Installing now would downgrade Dorico's bridge maps: " + parts.joinIntoString(", ") +
                       ". Update this project's bridge maps first."};
  }

  const auto &browserInstruments = instrumentBrowser_.getInstruments();
  std::map<juce::String, const BrowsableInstrument *> browserByEntity;
  for (const auto &instrument : browserInstruments)
    browserByEntity[instrument.entityID] = &instrument;

  std::vector<InstrumentAssignment> assignments;
  assignments.reserve(chairs.size());
  int program = 1;
  int bankMSB = 0;
  int bankLSB = 0;
  int maxFlatIndex = 0;
  for (const auto &chair : chairs) {
    const auto browserIt =
        browserByEntity.find(juce::String(chair.instrumentEntityId));
    if (browserIt == browserByEntity.end()) {
      return {false, "Dorico instrument data is unavailable for " +
                         juce::String(chair.name)};
    }

    InstrumentAssignment assignment;
    assignment.entityID = juce::String(chair.instrumentEntityId);
    assignment.name = juce::String(chair.name);
    assignment.musicXMLSoundID = browserIt->second->musicXMLSoundID;
    assignment.category = chair.family.empty()
                              ? browserIt->second->family
                              : juce::String(chair.family);
    assignment.program = program;
    assignment.bankMSB = bankMSB;
    assignment.bankLSB = bankLSB;
    assignment.isSolo = chair.role == DoricoRole::solo;
    assignment.flatIndex = chair.flatIndex;
    assignment.ordinal = chair.ordinal;
    assignments.push_back(std::move(assignment));
    maxFlatIndex = std::max(maxFlatIndex, chair.flatIndex);

    if (++program > 128) {
      program = 1;
      if (++bankLSB > 127) {
        bankLSB = 0;
        ++bankMSB;
      }
    }
  }

  // Each orchestral-section chair gets its section's bridge map; the rest
  // keep the universal map. Pins are recorded with this branch/version.
  std::vector<BridgeMapCommands::ChairInput> bridgeChairs;
  for (const auto &chair : chairs)
    bridgeChairs.push_back({chair.flatIndex, juce::String(chair.instrumentEntityId)});
  const auto templates = juce::File::getSpecialLocation(juce::File::currentExecutableFile)
      .getParentDirectory().getSiblingFile("Resources").getChildFile("BridgeMaps");
  if (!bridgeMapCommands_->applyChairSections(bridgeChairs, [&templates](const BridgeSectionInfo &info) {
        const auto file = templates.getChildFile(info.templateFile);
        return file.existsAsFile() ? file.loadFileAsString() : juce::String{};
      })) {
    pushBridgeMapState();
    return {false, "Error: " + bridgeMapCommands_->status()["error"].toString()};
  }

  DoricoConfigGenerator generator;
  const auto result = generator.generateAndInstallFiles(
      assignments, maxFlatIndex + 1, browserInstruments,
      juce::String(mixer_.projectSettings().bridgeMapsJson));
  if (result.failed()) {
    return {false, "Error: " + result.getErrorMessage()};
  }

  // Keep the channel-map infrastructure synchronized as a derived view of
  // chairs for Timeline labels and Dorico compatibility metadata.
  std::vector<MasterInstrumentList::EnsembleSlot> slots;
  std::map<juce::String, std::size_t> slotByEntity;
  for (const auto &chair : chairs) {
    const auto entityId = juce::String(chair.instrumentEntityId);
    auto slotIt = slotByEntity.find(entityId);
    if (slotIt == slotByEntity.end()) {
      const auto *browserInstrument = browserByEntity[entityId];
      MasterInstrumentList::EnsembleSlot slot;
      slot.entityID = entityId;
      slot.name = browserInstrument->name;
      slot.musicXMLSoundID = browserInstrument->musicXMLSoundID;
      slot.family = chair.family.empty() ? browserInstrument->family
                                         : juce::String(chair.family);
      slots.push_back(std::move(slot));
      slotIt = slotByEntity.emplace(entityId, slots.size() - 1).first;
    }
    auto &slot = slots[slotIt->second];
    if (chair.role == DoricoRole::solo)
      ++slot.soloCount;
    else
      ++slot.sectionCount;
  }
  masterList_.setSlots(std::move(slots));
  masterList_.saveToDB(db_);

  std::vector<ChannelAssignmentRow> channelRows;
  // Same player numbering as the endpoint config (assignments follow chairs).
  const auto playerIndex = DoricoConfigGenerator::playerIndices(assignments);
  for (size_t i = 0; i < chairs.size(); ++i) {
    const auto &chair = chairs[i];
    channelRows.push_back({chair.flatIndex, juce::String(chair.instrumentEntityId),
                           chair.role == DoricoRole::solo, playerIndex[i] + 1});
  }
  db_.saveChannelAssignments(channelRows);
  masterList_.reconcileAssignments(db_);
  syncMixerToLayers();
  saveAllStripsToDB();

  broadcastMessage(
      "setInstrumentMap",
      juce::JSON::fromString(masterList_.getChannelMapAsJson()));
  broadcastMessage(
      "setSelectedInstruments",
      juce::JSON::fromString(masterList_.getSlotsAsJson()));
  pushMixerState();

  auto &record = installedTemplate();
  record.recordInstall(chairTemplateLines(),
                       bridgeMapCommands_ ? bridgeMapCommands_->assignedSectionRevisions()
                                          : PlaybackTemplateRecord::SectionRevisions{});
  refreshBridgeArchive(); // the revisions just installed
  if (!record.save(FiddleConfig::getAppDataDir().getChildFile("installed-playback-template.json")))
    juce::Logger::writeToLog("Could not save the installed playback template record");
  broadcastTemplateDirty();
  return {true, "Installed playback template with " +
                    juce::String((int)chairs.size()) + " chairs. Restart Dorico and reapply the Fiddle playback template in open projects."};
}

PlaybackTemplateRecord &MainComponent::installedTemplate() {
  if (!installedTemplateLoaded_) {
    installedTemplate_ = PlaybackTemplateRecord::load(
        FiddleConfig::getAppDataDir().getChildFile("installed-playback-template.json"));
    installedTemplateLoaded_ = true;
  }
  return installedTemplate_;
}

PlaybackTemplateRecord::Lines MainComponent::chairTemplateLines() {
  auto *repository = db_.getLibraryRoutingRepository();
  std::vector<PlaybackTemplateRecord::Chair> chairs;
  if (repository)
    for (const auto &chair : repository->listChairs())
      chairs.push_back({juce::String(chair.id), juce::String(chair.instrumentEntityId),
                        juce::String(chair.name), juce::String(chair.family),
                        chair.role == DoricoRole::solo, chair.ordinal, chair.displayOrder,
                        chair.flatIndex});
  return PlaybackTemplateRecord::linesFor(chairs, juce::String(mixer_.projectSettings().bridgeMapsJson));
}

std::optional<PlaybackTemplateRecord::Lines>
MainComponent::templateLinesForVersion(const versioning::VersionId &versionId) {
  const auto version = versionStore_ ? versionStore_->getVersion(versionId) : std::nullopt;
  const auto state = version ? versionStore_->getState(version->stateHash) : std::nullopt;
  // A version from before chairs has no template of its own to compare.
  if (!state || state->routingState.schemaVersion == 0)
    return std::nullopt;
  std::vector<PlaybackTemplateRecord::Chair> chairs;
  for (const auto &chair : state->routingState.chairs)
    chairs.push_back({juce::String(chair.id), juce::String(chair.instrumentEntityId),
                      juce::String(chair.name), juce::String(chair.family), chair.isSolo,
                      chair.ordinal, chair.displayOrder, chair.flatIndex});
  return PlaybackTemplateRecord::linesFor(
      chairs, juce::String(state->globalState.projectSettings.bridgeMapsJson));
}

PlaybackTemplateRecord::Status MainComponent::templateStatus() {
  auto &record = installedTemplate();
  auto status = record.compare(chairTemplateLines(),
                               projectTemplate_ ? &*projectTemplate_ : nullptr);
  if (status.known && bridgeMapCommands_) {
    const auto installedRevs = record.installedSectionRevisions(
        [this](const juce::String &entityId, const juce::String &mapHash) -> std::pair<juce::String, int> {
          const auto *info = bridgeSectionInfo(bridgeSectionForInstrument(entityId));
          if (!info) return {{}, 0};
          return {info->key, bridgeMapCommands_->revisionForHash(mapHash)};
        });
    PlaybackTemplateRecord::SectionRevisions plannedRevs;
    std::map<juce::String, juce::String> labels;
    if (auto *repository = db_.getLibraryRoutingRepository()) {
      for (const auto &chair : repository->listChairs()) {
        if (chair.flatIndex <= 0) continue; // matches applyChairSections(): unassigned or metronome (port 0, ch 1)
        const auto *info = bridgeSectionInfo(bridgeSectionForInstrument(juce::String(chair.instrumentEntityId)));
        if (!info || plannedRevs.count(info->key)) continue;
        plannedRevs[info->key] = bridgeMapCommands_->plannedSectionRevision(info->key);
        labels[info->key] = info->label;
      }
    }
    status.downgradedMaps = PlaybackTemplateRecord::findDowngradedMaps(installedRevs, plannedRevs, labels);
  }
  if (status.known && (status.projectCopy || !status.downgradedMaps.empty()) && versionStore_) {
    std::vector<PlaybackTemplateRecord::BranchHead> branchHeads;
    for (const auto &[id, name, headVersionId] : versionStore_->getStorage().listBranches())
      branchHeads.push_back({juce::String(id), juce::String(name), juce::String(headVersionId)});
    status.matchingBranches = PlaybackTemplateRecord::findMatchingBranches(
        record, branchHeads,
        [this](const juce::String &headVersionId) {
          return templateLinesForVersion(headVersionId.toStdString());
        },
        juce::String(currentBranchId_), isDetached_);
  }
  return status;
}

void MainComponent::broadcastTemplateDirty() {
  broadcastMessage("setTemplateDirty", templateStatus().toJson());
}

void MainComponent::pushMetronomeStatus() {
  const auto snap = metronomeHealth_.snapshot();
  auto *obj = new juce::DynamicObject();
  obj->setProperty("status", juce::String(snap.statusString()));
  obj->setProperty("dismissed", snap.dismissed);
  broadcastMessage("setMetronomeStatus", juce::var(obj));
}

} // namespace fiddle
