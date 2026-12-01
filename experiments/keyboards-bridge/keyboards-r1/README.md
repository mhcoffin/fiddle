# Keyboards r1

[Importable map](Fiddle-Keyboards-r1.doricolib), generated
[allocation](allocation.md) and full [built-in disposition](inventory.md).
Scope, vocabulary and open questions: [the section README](../README.md).

Wire schema 2 (typed Offs, revision beacon on KS126/127), with all 25 base rows
using note-velocity dynamics (`kNoteVelocity`) and all 19 playback-option
overrides pinned from the first revision (100% written note durations, linear
dynamics over −8..8 with zero articulation deltas, and zero beat stress so
Fiddle applies durations, dynamics curves, articulation deltas and beat stress
per layer).

Not yet host-verified. Regenerate from the repository root with
`python3 experiments/keyboards-bridge/generate_keyboards.py` (add `--check` to verify).
