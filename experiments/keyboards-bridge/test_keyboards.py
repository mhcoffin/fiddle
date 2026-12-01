"""Keyboards profile contracts: velocity bases, shared strings wire, schema 2, coverage."""
import json
import re
import unittest
import xml.etree.ElementTree as ET
from pathlib import Path

import generate_keyboards as generator
from profiles import COMMON_IDS, KEYBOARDS as spec, STEMS, engine, reference

ROOT = Path(__file__).resolve().parents[2]
MAP = "Fiddle-Keyboards-r1.doricolib"


class Keyboards(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.outputs = engine.build(spec)
        cls.manifest = json.loads(cls.outputs["allocation.json"])
        cls.dims = {d["id"]: d for d in cls.manifest["dimensions"]}
        cls.root = ET.fromstring(cls.outputs[MAP])

    def test_artifacts_are_current(self):
        for name, data in self.outputs.items():
            self.assertEqual((generator.HERE / "keyboards-r1" / name).read_bytes(), data, name)

    def test_identity(self):
        self.assertEqual(self.root.findtext(".//ExpressionMapDefinition/entityID"), "xmap.user.Fiddle.Keyboards.r1")
        groups = [g.findtext("groupID") for g in self.root.iter("mutualExclusionGroup")]
        self.assertTrue(groups and all(g.startswith("ptmg.user.Fiddle.Keyboards.r1.") for g in groups))

    def test_all_bases_use_velocity_dynamics(self):
        combos = list(self.root.iter("playingTechniqueCombination"))
        self.assertEqual(len(combos), 25)
        for combo in combos:
            self.assertEqual(combo.findtext("volumeType/type"), "kNoteVelocity")
            self.assertEqual(combo.findtext("volumeType/param1"), "0")
        self.assertTrue(all(b["dynamics"] == "velocity" for b in self.manifest["bases"]))

    def test_shared_dimensions_keep_strings_wire(self):
        for key in COMMON_IDS:
            self.assertEqual((self.dims[key]["kind"], self.dims[key]["number"], self.dims[key]["values"]),
                             (reference[key]["kind"], reference[key]["number"], reference[key]["values"]))

    def test_keyboard_techniques(self):
        owned = {pt for d in self.dims.values() for pt in d["values"]}
        for pt in ("pt.muffledDamped", "pt.muffledStrings", "pt.legato", "pt.arpeggioUp",
                   "pt.trill", "pt.tremolo", "pt.glissandoUp", "pt.damp", "pt.laissezVibrer",
                   "pt.overdrive", "pt.chorus", "pt.delay", "pt.wahWahGuitar"):
            self.assertIn(pt, owned)
        # Pedal PTs (K01-K03) are deliberately excluded so Dorico keeps sending
        # native CC64/CC66/CC67 controllers directly.
        for pt in ("pt.sustainPedal", "pt.sostenutoPedal", "pt.unaCorda",
                   "pt.colLegnoBattuto", "pt.upbow", "pt.sulPonticello", "pt.lhPizzicato",
                   "pt.pince", "pt.strumUp", "pt.bend", "pt.palmMuting"):
            self.assertNotIn(pt, owned)

    def test_schema_two_and_pinned_options(self):
        self.assertEqual(self.manifest["wire_schema"], 2)
        self.assertTrue(self.manifest["written_durations"])
        self.assertTrue(self.manifest["pinned_beat_stress"])
        for addon in self.root.iter("techniqueAddOn"):
            on = int(addon.find("switchOnActions/switchOnAction/param2").text)
            off = int(addon.find("switchOffActions/switchOffAction/param2").text)
            self.assertEqual(off, on + engine.TYPED_OFF)
        pitches = {int(a.findtext("param1")) for a in self.root.iter("switchOnAction") if a.findtext("type") == "kKeySwitch"}
        self.assertFalse(pitches & set(range(21, 115)) - set(engine.BEACON_PITCHES))
        options = {o.findtext("option") for o in self.root.iter("optionsOverride")}
        self.assertTrue(set(engine.DURATION_OPTIONS) <= options)
        self.assertTrue({o for o, _ in engine.BEAT_STRESS_OPTIONS} <= options)
        self.assertEqual(len(options), 19)

    def test_full_inventory(self):
        inventory = (generator.HERE / "keyboards-r1" / "inventory.md").read_text()
        self.assertEqual(inventory.count("\n| `pt."), 298)

    def test_bridge_sections_stems(self):
        header = (ROOT / "Source/Server/BridgeSections.h").read_text()
        stems = re.findall(r'\{"(instrument\.[^"]+)", BridgeSection::Keyboards\}', header)
        self.assertEqual(stems, STEMS)
        self.assertIn('"Fiddle-Keyboards-r1.doricolib"', header)


if __name__ == "__main__":
    unittest.main()
