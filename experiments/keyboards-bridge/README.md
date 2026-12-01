# Keyboards bridge — r1 (wire schema 2)

Created 2026-11-30 as the seventh section profile, covering struck and plucked
keyboards (piano, celesta, harpsichord and clavichord).
**Current: [r1](keyboards-r1/README.md)**,
[importable map](keyboards-r1/Fiddle-Keyboards-r1.doricolib), generated
[allocation](keyboards-r1/allocation.md) and full
[298-ID disposition](keyboards-r1/inventory.md).

**Not yet host-verified.** The map is generated, compiled by Fiddle's
bridge compiler in the C++ tests, and bundled as the Keyboards template, but
has not yet been played in Dorico.

## Instruments

Struck and plucked keyboards covered by four stems in `BridgeSections.h`
(kept in step with `profiles.py` by a Python test):

- `instrument.keyboard.piano` (piano, pianoforte, electric piano, honky-tonk piano);
- `instrument.keyboard.celesta` (celesta, celeste);
- `instrument.keyboard.harpsichord` (harpsichord);
- `instrument.keyboard.clavichord` (clavichord).

Sustained wind and electronic keyboards (`organ`, `accordion`, `bandoneon`,
`harmonium`, `melodica`, `synthesizer`, generic `instrument.keyboard`) stay
outside this velocity-dynamics profile so they keep CC1 dynamics for hairpins
on held notes.

## Dynamics policy

Every base articulation (`pt.natural`, `pt.staccatissimo`, `pt.staccato`,
`pt.staccato+pt.tenuto`, `pt.tenuto` across all five note-length buckets) uses
**MIDI note velocity (`kNoteVelocity`)** rather than `CC1`:

- Piano and struck/plucked keyboard VSTs (such as Vienna Synchron Pianos)
  respond to strike velocity, not CC1. Even a layer with no expression map
  assigned (`PassthroughAnnotator`) receives Fiddle's curved velocity dynamics,
  articulation deltas, and beat stress directly.
- Simultaneous polyphonic notes on the same channel (e.g. voicing a melody over
  an accompaniment) preserve independent per-note dynamics, which single-channel
  CC1 cannot represent.
- Velocity arrives on the `NoteOn` itself, avoiding Dorico's post-`NoteOn` CC1
  offset at sudden dynamic changes.
- Layers whose instrument expression map uses CC1/CC11 dynamics still receive
  their starting dynamic re-expressed onto that controller through `PinnedDynamics`.

## Pedals and vocabulary

Keyboard pedal playing techniques (`pt.sustainPedal`, `pt.sostenutoPedal`,
`pt.unaCorda`) are **intentionally excluded** so Dorico continues sending native
pedal MIDI controllers (`CC64`, `CC66`, `CC67`) with exact retake and half-pedal
timing, which Fiddle forwards directly to the VST.

Techniques shared with bowed strings keep the strings r3–r6 conduit and values
exactly: legato/non legato, accent/marcato, vibrato, tremolo, trills, arpeggio,
dynamics, soft, ghost note, tremblement, muffled strings (prepared/muted piano),
glissando, portamento, damp, l.v. and simile.

Keyboard-only dimensions take six of the nine CC conduits freed by bowing/mute/harmonics
(`CC106–111`):

| Dimension | Conduit | Values | Notes |
| --- | --- | --- | --- |
| muffled | CC106 | Muffled/Damped | Distinct from `pt.muffledStrings` and `pt.damp` |
| drive | CC107 | Overdrive, Distortion | Electric piano / clavinet |
| modulation | CC108 | Chorus, Flange, Phaser | Electric piano |
| delay | CC109 | Delay | Electric piano |
| wah_pedal | CC110 | Wah-wah | Direction |
| wah_position | CC111 | Wah-wah open, Wah-wah stopped | Per-note o / + |

27 of 50 conduits (15 CCs, 12 keyswitch pitches), 23 spare; 25 velocity-dynamics
base rows and 56 add-ons; 60 encoded technique IDs, all present in Dorico 6's
catalog. All 19 playback option overrides (100% durations, linear dynamics over
−8..8, zero articulation deltas, zero beat stress) are pinned from r1.

## Reproduce

From the repository root:

```sh
python3 experiments/keyboards-bridge/generate_keyboards.py          # --check to verify
python3 -m unittest discover -s experiments/keyboards-bridge -p 'test_*.py'
```
