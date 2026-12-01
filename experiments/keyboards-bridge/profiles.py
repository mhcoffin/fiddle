"""Keyboards r1: exact built-in Dorico IDs, wire schema 2, velocity dynamics.

Struck and plucked keyboards: piano (including pianoforte, electric piano and
honky-tonk piano), celesta (celeste), harpsichord and clavichord. Sustained
wind/electronic keyboards (organ, accordion, bandoneon, harmonium, melodica,
synthesizer) stay outside this velocity-only profile so they keep CC1 dynamics
for hairpins on held notes.

Every base articulation (including Natural, Tenuto and Staccato + Tenuto)
carries dynamics on MIDI note velocity rather than CC1. Keyboard VSTs
(especially pianos) expect strike velocity; velocity dynamics also preserve
per-note voicing on simultaneous chords and avoid Dorico's post-note-on CC1
timing offset at sudden dynamic changes.

Keyboard pedal playing techniques (family K: sustain, sostenuto, una corda)
are deliberately omitted so Dorico continues sending native pedal controllers
(CC64, CC66, CC67) with exact retake and half-pedal timing, which Fiddle passes
through directly to the VST.

Techniques shared with strings keep the strings r3-r6 conduit, reset and On
values; keyboard-only dimensions (muffled/damped, electric-piano effects) take
six of the nine CC conduits freed by bowing/mute/harmonics (CC106-111).
Note durations (100%) and beat stress (0) are pinned from r1.
"""
from pathlib import Path
from types import SimpleNamespace
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "orchestral-strings-bridge"))
import generate as engine  # noqa: E402
import profile_r3 as strings  # noqa: E402

# All five articulation bases take note-velocity dynamics (no CC1 volumeType).
BASE_TECHNIQUES = [
    "pt.natural",
    "pt.staccatissimo",
    "pt.staccato",
    "pt.staccato+pt.tenuto",
    "pt.tenuto",
]
BASES = [(ids, "velocity") for ids in BASE_TECHNIQUES]

# Strings dimensions a keyboard player shares, unchanged.
COMMON_IDS = (
    "connection", "accent", "vibrato", "tremolo", "trill", "arpeggio",
    "dynamic_level", "dynamic_attack", "dynamic_shape", "fade_in", "fade_out",
    "soft", "ghost_note", "tremblement", "muffled_strings", "glissando",
    "portamento", "damp", "laissez_vibrer", "simile",
)
STRING_DIMENSIONS = {d[0]: d for d in strings.DIMENSIONS}

# Keyboard-specific dimensions (6 dimensions -> fit in freed CC106..CC111).
# Family K (sustain/sostenuto/una corda PTs) is intentionally excluded so Dorico
# continues sending native CC64/CC66/CC67 pedal controllers directly.
KEYBOARDS_ONLY = [
    ("muffled", "muffledDamped", False,
     "Muffled/damped timbre (e.g. felt piano, buff/lute stop), kept separate from "
     "pt.muffledStrings and the pt.damp action."),
    ("drive", "overdrive distortion", False,
     "Amp/pedal gain (overdrive or distortion) for electric piano or clavinet."),
    ("modulation", "chorus flange phaser", False,
     "Modulation effect (chorus, flanger or phaser) for electric piano."),
    ("delay", "delay", False,
     "Delay/echo effect for electric piano, independent of drive and modulation."),
    ("wah_pedal", "wahWahGuitar", False,
     "Wah-wah pedal engaged (electric piano / clavinet), independent of per-note open/stopped."),
    ("wah_position", "wahWahOpen wahWahStopped", False,
     "Wah-wah open (o) or stopped (+) on one note."),
]

EXCLUSIONS = {
    "pt.bowed": "Bowed aliases pt.natural in the built-in catalog; keyboards are not bowed.",
    "pt.strumUp": "Fretted/harp strumming gesture outside keyboard instruments.",
    "pt.strumDown": "Fretted/harp strumming gesture outside keyboard instruments.",
    "pt.sonsXylophoniques": "Harp technique; not a keyboard technique.",
    "pt.pince": "Harp technique; not a keyboard technique.",
    "pt.smear": "Jazz wind pitch effect outside keyboard instruments.",
    "pt.scoop": "Jazz wind entry gesture outside keyboard instruments.",
    "pt.plop": "Jazz wind entry gesture outside keyboard instruments.",
    "pt.fallDrop": "Jazz wind exit gesture outside keyboard instruments.",
    "pt.doit": "Jazz wind exit gesture outside keyboard instruments.",
    "pt.flip": "Jazz wind ornament outside keyboard instruments.",
    "pt.jazzTurn": "Jazz wind ornament outside keyboard instruments.",
    "pt.rip": "Jazz wind gesture outside keyboard instruments.",
    "pt.squeeze": "Jazz wind gesture outside keyboard instruments.",
    "pt.shake": "Jazz wind/brass shake; keyboard players use Trill or Tremolo.",
}
FAMILY_EXCLUSIONS = {
    "A06": "Percussion roll variant; keyboard tremolos use pt.tremolo.",
    "A": "Articulation or ornament without a distinct keyboard realization in this profile.",
    "S": "Bowed/plucked-string technique outside keyboards (pt.muffledStrings is included explicitly).",
    "W": "Wind/brass/vocal technique outside keyboards.",
    "G": "Guitar/fretted gesture outside keyboards (explicit Glissando and Portamento are retained).",
    "P": "Percussion mechanism or gesture; Damp, l.v. and Muffled/Damped are included explicitly.",
    "R": "Unpitched-percussion event outside keyboards.",
    "K": "Keyboard pedal PT omitted so Dorico keeps sending native CC64/CC66/CC67 pedal controllers directly.",
}

DIMENSIONS = [STRING_DIMENSIONS[key] for key in COMMON_IDS] + KEYBOARDS_ONLY

reference = {d["id"]: d for d in engine.dimensions(strings)}
POOL = engine.conduit_pool(SimpleNamespace(WIRE_SCHEMA=2))
wire = {key: (reference[key]["kind"], reference[key]["number"]) for key in COMMON_IDS}
free = iter(pair for pair in POOL if pair not in wire.values())
for key, *_ in KEYBOARDS_ONLY:
    wire[key] = next(free)
values = {key: reference[key]["values"] for key in COMMON_IDS}

KEYBOARDS = SimpleNamespace(
    REVISION=1, WIRE_SCHEMA=2, WRITTEN_DURATIONS=True, PINNED_BEAT_STRESS=True,
    PREFIX="", SECTION="Keyboards",
    LABEL="Keyboards", TITLE="Keyboards",
    NAME="Fiddle Bridge - Keyboards r1 (host test)",
    ENTITY_ID="xmap.user.Fiddle.Keyboards.r1",
    BASE_IDS=strings.BASE_IDS, BASES=BASES, ALIASES={}, DIMENSIONS=DIMENSIONS,
    CONDUITS=wire, VALUES=values,
    INSTRUMENTS=[
        "Piano, pianoforte, electric piano, honky-tonk piano",
        "Celesta (celeste)",
        "Harpsichord",
        "Clavichord",
    ],
    EXTRA_MUTEX_GROUPS=[], EXCLUSIONS=EXCLUSIONS, FAMILY_EXCLUSIONS=FAMILY_EXCLUSIONS,
)
REVISIONS = [KEYBOARDS]

# The Dorico instruments the section covers, as BridgeSections.h stems:
# struck and plucked keyboards only (sustained wind/electronic keyboards stay
# outside this velocity-dynamics profile so they keep CC1 sustained hairpins).
# A test keeps BridgeSections.h in step.
STEMS = [
    "instrument.keyboard.piano",
    "instrument.keyboard.celesta",
    "instrument.keyboard.harpsichord",
    "instrument.keyboard.clavichord",
]
