# Keyboards r1 — generated allocation

Wire schema 2 candidate: compiled by Fiddle, **not yet host-verified**. See [README](README.md) for scope, cancellation policy and caveats.

**27/50 conduits: 15 CCs + 12 KS pitches; 23 spare.** 25 bases + 56 add-ons = 81 switch rows, plus one Init switch (29 actions, including the two beacon keyswitches). 60 distinct encoded IDs + 0 built-in alias; 14 explicit mutex groups.

All pitch numbers are MIDI integers, not octave labels. CC value 0 means unspecified except CC102 (base code 0); KS velocity 1 means unspecified. Physical KS releases are not dimension resets. Every add-on Off writes its typed value On+64: it clears the dimension only while that technique is current. Init writes the unspecified value. Init also sends the revision beacon KS126 velocity 29 and KS127 velocity 120; those pitches are reserved and carry no technique.

## Base (CC102)

Copied articulation/length codes; the old CC103 reset is removed.
Dynamics: cc1 = the level arrives on CC1 just after the note-on; velocity = in the note-on.

| Value | PTs | Condition | Dynamics |
| --- | --- | --- | --- |
| 0 | pt.natural | `NoteLength == kVeryShort` | velocity |
| 1 | pt.natural | `NoteLength == kShort` | velocity |
| 2 | pt.natural | `NoteLength == kMedium` | velocity |
| 3 | pt.natural | `NoteLength == kLong` | velocity |
| 4 | pt.natural | `NoteLength > kLong` | velocity |
| 5 | pt.staccatissimo | `NoteLength == kVeryShort` | velocity |
| 6 | pt.staccatissimo | `NoteLength == kShort` | velocity |
| 7 | pt.staccatissimo | `NoteLength == kMedium` | velocity |
| 8 | pt.staccatissimo | `NoteLength == kLong` | velocity |
| 9 | pt.staccatissimo | `NoteLength > kLong` | velocity |
| 10 | pt.staccato | `NoteLength == kVeryShort` | velocity |
| 11 | pt.staccato | `NoteLength == kShort` | velocity |
| 12 | pt.staccato | `NoteLength == kMedium` | velocity |
| 13 | pt.staccato | `NoteLength == kLong` | velocity |
| 14 | pt.staccato | `NoteLength > kLong` | velocity |
| 15 | pt.staccato + pt.tenuto | `NoteLength == kVeryShort` | velocity |
| 16 | pt.staccato + pt.tenuto | `NoteLength == kShort` | velocity |
| 17 | pt.staccato + pt.tenuto | `NoteLength == kMedium` | velocity |
| 18 | pt.staccato + pt.tenuto | `NoteLength == kLong` | velocity |
| 19 | pt.staccato + pt.tenuto | `NoteLength > kLong` | velocity |
| 20 | pt.tenuto | `NoteLength == kVeryShort` | velocity |
| 21 | pt.tenuto | `NoteLength == kShort` | velocity |
| 22 | pt.tenuto | `NoteLength == kMedium` | velocity |
| 23 | pt.tenuto | `NoteLength == kLong` | velocity |
| 24 | pt.tenuto | `NoteLength > kLong` | velocity |

## Add-on dimensions

Each multi-value row is one mutex group. Singletons are independent; those marked nat. also have a two-member cancellation group with Natural. Tenuto is deliberately not in the shortening mutex group.

| Dimension | Conduit | Init | Named On values | Explicit nat. cancels? |
| --- | --- | --- | --- | --- |
| connection | CC103 | 0 | 1: Legato (`pt.legato`); 2: Non legato (`pt.nonLegato`) | No |
| accent | CC104 | 0 | 1: Accent (`pt.accent`); 2: Marcato (`pt.marcato`) | No |
| vibrato | CC105 | 0 | 1: Non vibrato (`pt.nonVibrato`); 2: Con vibrato (`pt.conVibrato`); 3: Vibrato (`pt.vibrato`); 4: Wide vibrato (`pt.wideVibrato`) | No |
| tremolo | CC115 | 0 | 1: Tremolo (`pt.tremolo`) | No |
| trill | CC116 | 0 | 1: Trill (`pt.trill`); 2: Trill (half-step) (`pt.trill.half`); 3: Trill (whole step) (`pt.trill.whole`) | No |
| arpeggio | CC117 | 0 | 1: Arpeggio up (`pt.arpeggioUp`); 2: Arpeggio down (`pt.arpeggioDown`) | No |
| dynamic_level | CC118 | 0 | 1: ppp (`pt.ppp`); 2: pp (`pt.pp`); 3: p (`pt.p`); 4: mp (`pt.mp`); 5: mf (`pt.mf`); 6: f (`pt.f`); 7: ff (`pt.ff`); 8: fff (`pt.fff`) | No |
| dynamic_attack | CC119 | 0 | 1: ffp (`pt.ffp`); 2: fp (`pt.fp`); 3: pf (`pt.pf`); 4: sf (`pt.sf`); 5: sfp (`pt.sfp`); 6: sfz (`pt.sfz`) | No |
| dynamic_shape | KS0 | 1 | 2: Crescendo (`pt.crescendo`); 3: Diminuendo (`pt.diminuendo`); 4: Crescendo-diminuendo (`pt.crescendoDiminuendo`); 5: Diminuendo-crescendo (`pt.diminuendoCrescendo`); 6: Volume swell (`pt.volumeSwell`) | No |
| fade_in | KS1 | 1 | 2: Fade in (`pt.fadeIn`) | No |
| fade_out | KS2 | 1 | 2: Fade out (`pt.fadeOut`) | No |
| soft | KS3 | 1 | 2: Soft (`pt.soft`) | No |
| ghost_note | KS4 | 1 | 2: Ghost note (`pt.ghostNote`) | No |
| tremblement | KS5 | 1 | 2: Tremblement (`pt.tremblement`) | No |
| muffled_strings | KS6 | 1 | 2: Muffled strings (`pt.muffledStrings`) | No |
| glissando | KS9 | 1 | 2: Glissando up (`pt.glissandoUp`); 3: Glissando down (`pt.glissandoDown`) | No |
| portamento | KS10 | 1 | 2: Portamento up (`pt.portamentoUp`); 3: Portamento down (`pt.portamentoDown`) | No |
| damp | KS12 | 1 | 2: Damp (`pt.damp`) | No |
| laissez_vibrer | KS13 | 1 | 2: Laissez vibrer (`pt.laissezVibrer`) | No |
| simile | KS14 | 1 | 2: Simile (`pt.simile`) | No |
| muffled | CC106 | 0 | 1: Muffled/Damped (`pt.muffledDamped`) | No |
| drive | CC107 | 0 | 1: Overdrive (`pt.overdrive`); 2: Distortion (`pt.distortion`) | No |
| modulation | CC108 | 0 | 1: Chorus (`pt.chorus`); 2: Flange (`pt.flange`); 3: Phaser (`pt.phaser`) | No |
| delay | CC109 | 0 | 1: Delay (`pt.delay`) | No |
| wah_pedal | CC110 | 0 | 1: Wah-wah (`pt.wahWahGuitar`) | No |
| wah_position | CC111 | 0 | 1: Wah-wah open (`pt.wahWahOpen`); 2: Wah-wah stopped (`pt.wahWahStopped`) | No |

## Grouping rationale

- **connection**: Connected versus detached phrasing; independent of stroke and articulation.
- **accent**: Accent strengths; keep separate from staccato and tenuto bases.
- **vibrato**: Four distinct canonical vibrato choices; unspecified is not vibrato.
- **tremolo**: Independent repetition, including tremolo plus sul ponticello.
- **trill**: Generic or specified interval; independent of vibrato and tremolo.
- **arpeggio**: Direction of chord spreading.
- **dynamic_level**: Steady named levels; not a replacement for continuous CC1/7/11.
- **dynamic_attack**: Alternative named compound/attack dynamics, separate from steady level.
- **dynamic_shape**: Alternative complete envelopes; not a quantized loudness curve.
- **fade_in**: Independent onset fade; may coexist with fade out.
- **fade_out**: Independent release fade.
- **soft**: Independent soft colour; not equated with a written dynamic level.
- **ghost_note**: Independent ghosting.
- **tremblement**: Preserved independently; not presumed identical to tremolo.
- **muffled_strings**: String-specific muffling; not collapsed with generic damping.
- **glissando**: Direction of a glissando; retained independently of portamento.
- **portamento**: Direction of portamento.
- **damp**: Independent damping request for ringing strings.
- **laissez_vibrer**: Independent ringing request; no guessed relationship to note length.
- **simile**: Transmit the explicit PT if emitted; does not itself encode previous state or restore a stack.
- **muffled**: Muffled/damped timbre (e.g. felt piano, buff/lute stop), kept separate from pt.muffledStrings and the pt.damp action.
- **drive**: Amp/pedal gain (overdrive or distortion) for electric piano or clavinet.
- **modulation**: Modulation effect (chorus, flanger or phaser) for electric piano.
- **delay**: Delay/echo effect for electric piano, independent of drive and modulation.
- **wah_pedal**: Wah-wah pedal engaged (electric piano / clavinet), independent of per-note open/stopped.
- **wah_position**: Wah-wah open (o) or stopped (+) on one note.
