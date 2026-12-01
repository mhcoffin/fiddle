#pragma once

#include "AnnotationRecord.h"
#include "DoricoPlaybackOptions.h"
#include "NoteInspection.h"
#include "PinnedDynamics.h"
#include "TonalContext.h"
#include "midi_event.pb.h"
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace fiddle {

/// Note-off shift (ms) that makes the received duration `factor` times as long.
inline double scaledDurationAdjustMs(const fiddle::Note &note, double factor,
                                     double sampleRate) {
  if (factor == 1.0 || note.duration_samples() == 0 || sampleRate <= 0)
    return 0.0;
  return (factor - 1.0) * static_cast<double>(note.duration_samples()) / sampleRate * 1000.0;
}

/// Read-only context passed to Annotator methods.
struct AnnotatorContext {
  int stripChannel = 1; // 1-based output channel of the strip
  double sampleRate = 44100.0;
  double currentTimeMs = 0.0;
  double tempoBpm = 120.0; // live Dorico tempo, for tick-based timing
  /// The project's copy of Dorico's note-duration Playback Options.
  DurationPercents doricoDurationPercents = kDoricoDefaultDurationPercents;
  /// The project's Dorico "Expression map switches before notes" (ticks).
  int doricoSwitchLeadTicks = kDoricoDefaultSwitchLeadTicks;
  /// The project's Dorico dynamics options.
  DoricoDynamics doricoDynamics;
  /// Resolved dynamics for this layer (expression map overrides over
  /// doricoDynamics), when known. Falls back to doricoDynamics when unset.
  std::optional<DoricoDynamics> layerDynamics;
  /// True when this layer plays an unpitched percussion instrument.
  bool isUnpitched = false;

  /// Currently active notes across all strips (read-only snapshot).
  const std::vector<fiddle::Note> *activeNotes = nullptr;

  /// Current CC state: currentCCs[channel_0based][ccNumber] → value (0-127).
  const std::array<std::array<uint8_t, 128>, 16> *currentCCs = nullptr;

  /// Tonal context computed by TonalCenterClassifier for the current note.
  /// key-level fields are populated first, then annotateNote() fills
  /// is_diatonic and scale_degree before the annotator chain runs.
  TonalContext tonalContext;
};

/**
 * Abstract Annotator interface.
 *
 * An Annotator translates a Note's semantic annotations (articulation,
 * technique, dynamics mode) into concrete MIDI instructions that drive
 * a specific VST. Two implementations are planned:
 *   - ExpressionMapAnnotator (Phase 2): uses ExpressionMapData
 *   - LuaAnnotator (Phase 3): runs user-supplied Lua scripts
 *
 * Each MixerStrip owns one Annotator instance, so annotators may hold
 * per-strip state (e.g., current keyswitch, round-robin counter).
 */
class Annotator {
public:
  virtual ~Annotator() = default;

  /// Called before the noteOn is routed to the VST.
  /// Populate note.pre_note() with setup MIDI (keyswitches, CCs, etc.).
  /// May also modify note fields (velocity, channel).
  virtual void onNoteStart(fiddle::Note &note,
                           const AnnotatorContext &ctx) = 0;

  /// Called after noteOff.
  /// Populate note.post_note() with cleanup MIDI if needed.
  virtual void onNoteEnd(fiddle::Note &note, const AnnotatorContext &ctx) = 0;

  /// Change or drop a live controller before onCC() and the rest of the
  /// chain see it (a layer's scripts, docs/lua-scripts.md). channel is the
  /// 1-based output channel. Return false to drop the controller.
  virtual bool transformCC(int &number, int &value, int &channel,
                           const AnnotatorContext &ctx) {
    (void)number;
    (void)value;
    (void)channel;
    (void)ctx;
    return true;
  }

  /// Called when a CC event arrives on this strip's input.
  /// Return true to forward the CC to the VST as-is.
  /// Return false to suppress it (annotator consumed/transformed it).
  /// The annotator may also schedule replacement MIDI via the note's
  /// pre_note/post_note, or via a side-channel in a future phase.
  virtual bool onCC(const fiddle::MidiEvent &event,
                    const AnnotatorContext &ctx) {
    (void)event;
    (void)ctx;
    return true; // default: forward
  }

  /// Replacement MIDI for a CC that onCC() suppressed, sent at the CC's own
  /// time (e.g. CC1 dynamics re-expressed on the instrument's controller).
  virtual void translateCC(const fiddle::MidiEvent &event,
                           const AnnotatorContext &ctx,
                           std::vector<fiddle::MidiInstruction> &out) {
    (void)event;
    (void)ctx;
    (void)out;
  }

  /// Human-readable name for UI display.
  virtual std::string name() const = 0;

  /// Timing delta (ms) computed by the last onNoteEnd() call.
  /// Negative = early noteOff, positive = late noteOff (overlap).
  virtual double durationAdjustMs() const { return 0.0; }

  /// Shift (ms) of the last onNoteStart()'s note-on and its pre/during-note
  /// MIDI relative to Dorico's time. Negative = earlier.
  virtual double noteStartOffsetMs() const { return 0.0; }

  /// Shift (ms) for live controllers routed through this annotator.
  virtual double controllerOffsetMs() const { return 0.0; }

  /// Called when Dorico's transport starts. Append MIDI the instrument
  /// needs before the first note (e.g. an expression map's init actions).
  virtual void onTransportStart(const AnnotatorContext &ctx,
                                std::vector<fiddle::MidiInstruction> &out) {
    (void)ctx;
    (void)out;
  }

  /// If > 0, the longest the last onNoteStart()'s note may sound (ms from
  /// its note-on). routeAnnotatedNoteOn schedules the note-off then; Dorico's
  /// note-off only moves it earlier (MixerStrip::scheduleCappedNoteOff).
  virtual double scheduledNoteOffMs() const { return -1.0; }

  /// True when the last onNoteStart()/onNoteEnd() withheld the note: it is
  /// not played, and later annotators never see it.
  virtual bool noteSuppressed() const { return false; }

  /// Reset cached state (match cache, current match, etc.).
  /// Called when the user clears the Note Inspector so subsequent
  /// notes are resolved fresh.
  virtual void resetState() {}

  /// Access the most recent annotation decision record.
  /// Returns nullptr for annotators that don't produce records.
  virtual const AnnotationRecord *lastAnnotationRecord() const {
    return nullptr;
  }
};

/**
 * No-op annotator that preserves current behavior: all MIDI passes through
 * unchanged. This is the default when no expression map or Lua script is
 * assigned to a strip.
 */
class PassthroughAnnotator : public Annotator {
public:
  /// A pinned bridge's dynamics are re-expressed on the project's curve:
  /// velocity for velocity-dynamics notes, CC1 for controller-dynamics ones.
  void onNoteStart(fiddle::Note &note, const AnnotatorContext &ctx) override {
    pinned_ = hasPinnedPlayback(note);
    controllerDynamics_ = note.dynamics_mode() == fiddle::Note::CC;
    dynamics_ = ctx.doricoDynamics;
    if (!pinned_)
      return;
    const bool unpitched = ctx.isUnpitched || isUnpitchedBridgeNote(note);
    PinnedDynamics::apply(note, dynamics_, collectInputTechniqueIds(note), !controllerDynamics_,
                          controllerDynamics_ ? std::vector<int>{1} : std::vector<int>{}, 1.0f,
                          ctx.sampleRate, unpitched);
  }
  /// A note sent at written length still gets the project's Dorico duration
  /// option, as Dorico would have applied it.
  void onNoteEnd(fiddle::Note &note, const AnnotatorContext &ctx) override {
    durationAdjustMs_ = 0.0;
    if (!hasPinnedPlayback(note))
      return;
    const auto category = durationCategory(collectInputTechniqueIds(note));
    durationAdjustMs_ = scaledDurationAdjustMs(
        note, ctx.doricoDurationPercents[size_t(category)] / 100.0, ctx.sampleRate);
  }
  double durationAdjustMs() const override { return durationAdjustMs_; }
  bool onCC(const fiddle::MidiEvent &event, const AnnotatorContext &) override {
    if (!event.has_cc())
      return true;
    const int cc = static_cast<int>(event.cc().controller_number());
    // CC102–CC119 are Dorico bridge dimension encoding — never forward to the VST
    // even when a chair uses the legacy universal Fiddle map without a layer map.
    if (cc >= 102 && cc <= 119)
      return false;
    return !(pinned_ && controllerDynamics_ && cc == 1);
  }
  void translateCC(const fiddle::MidiEvent &event, const AnnotatorContext &,
                   std::vector<fiddle::MidiInstruction> &out) override {
    if (!pinned_ || !controllerDynamics_ || !event.has_cc() ||
        event.cc().controller_number() != 1)
      return;
    fiddle::MidiInstruction inst;
    inst.set_type(fiddle::MidiInstruction::CC);
    inst.set_param1(1);
    inst.set_param2(PinnedDynamics::layerValue(dynamics_, static_cast<int>(event.cc().controller_value())));
    out.push_back(inst);
  }
  void resetState() override {
    pinned_ = false;
    controllerDynamics_ = false;
  }
  std::string name() const override { return "Passthrough"; }

private:
  double durationAdjustMs_ = 0.0;
  bool pinned_ = false;             // the last note came from a pinned bridge
  bool controllerDynamics_ = false; // the last note carried dynamics on CC1
  DoricoDynamics dynamics_;         // the project's dynamics for live CC1
};

} // namespace fiddle
