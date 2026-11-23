"""Bowed orchestral strings, revision 6: r5 with beat stress pinned to 0.

Allocation, values, grouping, wire schema and pinned duration/dynamics options
are unchanged from r5. The map additionally pins Dorico's four beat-stress
playback options to 0 so Fiddle owns beat emphasis per layer (from each layer's
expression map overrides, project Settings, and Lua MIDI FX).
"""
from profile_r5 import (ALIASES, BASE_IDS, DIMENSIONS, EXCLUSIONS,  # noqa: F401
                        FAMILY_EXCLUSIONS, DEFERRED_DIMENSIONS, DEFERRED_VALUES)

REVISION = 6
WIRE_SCHEMA = 2
WRITTEN_DURATIONS = True
PINNED_BEAT_STRESS = True
NAME = f"Fiddle Bridge - Orchestral Strings r{REVISION} (host test)"
ENTITY_ID = f"xmap.user.Fiddle.OrchestralStrings.r{REVISION}"
