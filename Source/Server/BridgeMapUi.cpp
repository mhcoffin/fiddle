#include "MainComponent.h"
#include "BridgeMapCommands.h"
#include "DoricoConfigGenerator.h"
#include "FileChooserLaunch.h"
#include <chrono>
#include <iostream>

namespace fiddle {

struct MainComponent::BridgeLoadResult {
  std::map<juce::String, std::shared_ptr<const BridgeMapDocument>> builtIns;
  std::shared_ptr<BridgeRevisionArchive> archive;
  std::map<juce::String, int> hashRevisions;
  int64_t elapsedMs = 0;
  bool cancelled = false;
};

namespace {

std::map<juce::String, std::shared_ptr<const BridgeMapDocument>>
compileBuiltInBridgeMaps(const juce::File &templatesDir,
                         const std::atomic<bool> *cancel = nullptr) {
  std::map<juce::String, std::shared_ptr<const BridgeMapDocument>> builtIns;
  for (const auto &info : bridgeSections()) {
    if (cancel && cancel->load(std::memory_order_relaxed))
      return {};
    const auto file = templatesDir.getChildFile(info.templateFile);
    const auto xml = file.existsAsFile() ? file.loadFileAsString() : juce::String{};
    juce::String error;
    if (const auto doc = xml.isEmpty() ? nullptr : BridgeMapDocument::compile(xml, error))
      builtIns[info.key] = doc;
  }
  return builtIns;
}

std::pair<std::shared_ptr<BridgeRevisionArchive>, std::map<juce::String, int>>
compileBridgeArchive(const juce::File &libraryDir,
                     const std::atomic<bool> *cancel = nullptr) {
  auto archive = std::make_shared<BridgeRevisionArchive>();
  std::map<juce::String, int> hashRevisions;
  for (const auto &file : libraryDir.findChildFiles(
           juce::File::findFiles, false, "Fiddle-Bridge-*.doricolib")) {
    if (cancel && cancel->load(std::memory_order_relaxed))
      return {nullptr, {}};
    // The files don't record a musical range; every built-in map uses the
    // default 21..114 (a custom range isn't offered in the UI).
    juce::String error;
    if (const auto doc = BridgeMapDocument::compile(file.loadFileAsString(), error)) {
      archive->add(doc->compiled);
      hashRevisions[doc->contentHash] = doc->revision;
    }
  }
  return {std::move(archive), std::move(hashRevisions)};
}

} // namespace

void MainComponent::pushBridgeMapState() {
  if (bridgeMapCommands_) broadcastMessage("setBridgeMapState", bridgeMapCommands_->status());
}

void MainComponent::refreshBridgeArchive() {
  if (!bridgeMapCommands_) return;
  // Every revision Fiddle installed is still in Dorico's library: installs
  // never delete them, and they're the maps a project can hold.
  const auto library = DoricoConfigGenerator().getDoricoBasePath().getChildFile("DefaultLibraryAdditions");
  auto [archive, hashRevisions] = compileBridgeArchive(library);
  bridgeMapCommands_->setArchive(std::move(archive), std::move(hashRevisions));
  bridgeArchiveLoaded_ = true;
}

void MainComponent::startBackgroundBridgeLoad() {
  if (bridgeLoadFuture_.valid() || (bridgeBuiltInsLoaded_ && bridgeArchiveLoaded_))
    return;
  const auto templates = juce::File::getSpecialLocation(juce::File::currentExecutableFile)
      .getParentDirectory().getSiblingFile("Resources").getChildFile("BridgeMaps");
  const auto library = DoricoConfigGenerator().getDoricoBasePath().getChildFile("DefaultLibraryAdditions");
  auto cancel = startupBackgroundCancel_;
  auto promise = std::make_shared<std::promise<std::shared_ptr<BridgeLoadResult>>>();
  bridgeLoadFuture_ = promise->get_future().share();

  juce::Component::SafePointer<MainComponent> safeThis(this);
  startupBackgroundPool_.addJob([templates, library, cancel, promise, safeThis]() {
    const auto t0 = std::chrono::steady_clock::now();
    auto result = std::make_shared<BridgeLoadResult>();
    result->builtIns = compileBuiltInBridgeMaps(templates, cancel.get());
    if (cancel && cancel->load(std::memory_order_relaxed)) {
      result->cancelled = true;
      promise->set_value(std::move(result));
      return;
    }
    auto [archive, hashRevisions] = compileBridgeArchive(library, cancel.get());
    if (cancel && cancel->load(std::memory_order_relaxed)) {
      result->cancelled = true;
      promise->set_value(std::move(result));
      return;
    }
    result->archive = std::move(archive);
    result->hashRevisions = std::move(hashRevisions);
    result->elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
    promise->set_value(std::move(result));
    juce::MessageManager::callAsync([safeThis]() {
      if (safeThis != nullptr)
        safeThis->applyBridgeLoadResult();
    });
  });
}

void MainComponent::applyBridgeLoadResult() {
  if (!bridgeMapCommands_ || !bridgeLoadFuture_.valid())
    return;
  if (bridgeBuiltInsLoaded_ && bridgeArchiveLoaded_)
    return;
  const auto result = bridgeLoadFuture_.get();
  if (!result || result->cancelled)
    return;
  if (!bridgeBuiltInsLoaded_) {
    bridgeMapCommands_->setBuiltIns(result->builtIns);
    bridgeBuiltInsLoaded_ = true;
  }
  if (!bridgeArchiveLoaded_) {
    bridgeMapCommands_->setArchive(result->archive, result->hashRevisions);
    bridgeArchiveLoaded_ = true;
  }
  logStartupPhase("Background bridge maps ready (" +
                  juce::String((int)result->builtIns.size()) + " built-ins, " +
                  juce::String((int)result->hashRevisions.size()) +
                  " archived, worker " + juce::String(result->elapsedMs) + "ms)");
  if (webViewBridge_.isLoaded() || toolWindows_.count("chairs") > 0) {
    pushBridgeMapState();
    broadcastTemplateDirty();
  }
}

void MainComponent::ensureBridgeDataLoaded() {
  if (bridgeBuiltInsLoaded_ && bridgeArchiveLoaded_)
    return;
  if (bridgeLoadFuture_.valid()) {
    bridgeLoadFuture_.wait();
    applyBridgeLoadResult();
    return;
  }
  if (!bridgeMapCommands_)
    return;
  const auto templates = juce::File::getSpecialLocation(juce::File::currentExecutableFile)
      .getParentDirectory().getSiblingFile("Resources").getChildFile("BridgeMaps");
  if (!bridgeBuiltInsLoaded_) {
    bridgeMapCommands_->setBuiltIns(compileBuiltInBridgeMaps(templates));
    bridgeBuiltInsLoaded_ = true;
  }
  if (!bridgeArchiveLoaded_)
    refreshBridgeArchive();
}

void MainComponent::setupBridgeMapHandlers() {
  bridgeMapCommands_ = std::make_unique<BridgeMapCommands>(mixer_, noteTracker, undoManager_,
      [this] { stateManager_.markDirty(); scheduleStateRebuild(); pushConfigStatus(); pushBridgeMapState(); },
      [this] { return isTransportStarted_.load(std::memory_order_acquire); });
  bridgeMapCommands_->setChairProvider([this] {
    std::vector<BridgeMapCommands::ChairInput> result;
    if (auto *repository = db_.getLibraryRoutingRepository())
      for (const auto &chair : repository->listChairs())
        result.push_back({chair.flatIndex, juce::String(chair.instrumentEntityId)});
    return result;
  });
  mixer_.onBridgeMapsChanged = [this](const std::string &json) {
    bridgeMapCommands_->restore(json); pushBridgeMapState(); broadcastTemplateDirty();
  };
  const auto argument = [](const juce::var &payload) {
    return payload.isArray() && payload.size() > 0 ? payload[0] : juce::var{};
  };
  jsRouter_.registerHandler("requestBridgeMaps", [this](const juce::var &) {
    safeCallAsync([this] { ensureBridgeDataLoaded(); pushBridgeMapState(); });
  });
  // One section's key, or none for every section that differs.
  jsRouter_.registerHandler("useBuiltInBridgeMaps", [this, argument](const juce::var &payload) {
    const auto key = argument(payload).toString();
    safeCallAsync([this, key] {
      ensureBridgeDataLoaded();
      bridgeMapCommands_->useBuiltInSections(key.isEmpty() ? std::vector<juce::String>{} : std::vector<juce::String>{key});
      pushBridgeMapState();
    });
  });
  jsRouter_.registerHandler("exportBridgeMap", [this, argument](const juce::var &payload) {
    const auto hash = argument(payload).toString();
    safeCallAsync([this, hash] {
      ensureBridgeDataLoaded();
      const auto content = hash.isEmpty() ? bridgeMapCommands_->exportBundle() : bridgeMapCommands_->exportXml(hash);
      if (content.isEmpty()) return;
      const auto extension = hash.isEmpty() ? ".fiddlebridge" : ".doricolib";
      auto chooser = std::make_shared<juce::FileChooser>("Export bridge artifact",
          juce::File::getSpecialLocation(juce::File::userDocumentsDirectory).getChildFile("Fiddle-Bridge" + juce::String(extension)), "*" + juce::String(extension));
      juce::Component::SafePointer<MainComponent> safeThis(this);
      fiddle::launchFileChooser(*chooser, juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::canSelectFiles | juce::FileBrowserComponent::warnAboutOverwriting,
          [safeThis, chooser, content](const juce::FileChooser &fc) {
            if (!safeThis || fc.getResult() == juce::File{}) return;
            if (!fc.getResult().replaceWithText(content)) safeThis->bridgeMapCommands_->reportError("Could not write bridge artifact");
            safeThis->pushBridgeMapState();
          });
    });
  });
}
} // namespace fiddle
