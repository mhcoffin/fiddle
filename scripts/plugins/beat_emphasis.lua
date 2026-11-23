-- beat_emphasis.lua — Per-layer beat emphasis control
--
-- Scales or reshapes Fiddle's beat stress for a layer (works identically on
-- CC1 sustained instruments, velocity instruments, and dual-dynamics patches).
--
-- At defaults (Amount 100%, offsets 0), every note keeps the layer's resolved
-- beat stress (from its expression map overrides or Fiddle Settings). Set
-- Amount to 0% to flatten beat stress completely, increase it to exaggerate
-- metric pulse, or dial per-beat offsets in Dorico dynamic levels (1.0 = one
-- dynamic marking, e.g. mf -> f).
--
-- Requires Dorico's metronome click to be routed to Fiddle (docs/clicks.md)
-- and a bridge map revision that pins Dorico's beat-stress options to 0.

local plugin = {
  name        = "Beat Emphasis",
  version     = "1.0",
  author      = "Fiddle",
  description = "Scales or reshapes beat emphasis in Dorico dynamic levels for this layer.",

  params = {
    { name = "amount", label = "Amount", type = "float", min = 0, max = 300, step = 5,
      default = 100, unit = "%",
      description = "Scale the layer's default beat stress (0% = flat, 100% = default, 200% = double)" },
    { name = "downbeat", label = "Downbeat", type = "float", min = -2, max = 2, step = 0.05,
      default = 0,
      description = "Extra dynamic levels added on bar downbeats (beat 0)" },
    { name = "beat", label = "Other beats", type = "float", min = -2, max = 2, step = 0.05,
      default = 0,
      description = "Extra dynamic levels added on other main beats (beat 1)" },
    { name = "subdivision", label = "Subdivisions", type = "float", min = -2, max = 2, step = 0.05,
      default = 0,
      description = "Extra dynamic levels added on compound-meter subdivisions (beat 2)" },
    { name = "offbeat", label = "Off-beats", type = "float", min = -2, max = 2, step = 0.05,
      default = 0,
      description = "Extra dynamic levels added on off-beats (beat 3)" },
  },
}

function plugin.on_note(note, ctx)
  local p = ctx.params
  local stress = note.beat_stress * (p.amount / 100.0)
  if note.beat == 0 then
    stress = stress + p.downbeat
  elseif note.beat == 1 then
    stress = stress + p.beat
  elseif note.beat == 2 then
    stress = stress + p.subdivision
  else
    stress = stress + p.offbeat
  end
  note.beat_stress = stress
end

return plugin
