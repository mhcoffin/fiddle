"""Beat-stress-pinned revisions: previous revisions plus all four Dorico beat-stress options pinned to 0."""
import importlib.util
import json
import sys
import unittest
import xml.etree.ElementTree as ET
from pathlib import Path

import generate as g
import profile_r5 as r5
import profile_r6 as r6

EXPERIMENTS = Path(__file__).resolve().parents[1]


def load(directory, module):
    spec = importlib.util.spec_from_file_location(
        f"{directory}_{module}", EXPERIMENTS / directory / f"{module}.py")
    loaded = importlib.util.module_from_spec(spec)
    sys.path.insert(0, str(EXPERIMENTS / directory))
    spec.loader.exec_module(loaded)
    return loaded


def overrides(xml):
    definition = ET.fromstring(xml).find(".//ExpressionMapDefinition")
    return {row.findtext("option"): row.findtext("value")
            for row in definition.find("playbackOptionsOverrides")}


def map_xml(outputs):
    return next(data for name, data in outputs.items() if name.endswith(".doricolib"))


class PinnedBeatStress(unittest.TestCase):
    def pairs(self):
        """(current beat-stress-pinned spec, frozen predecessor, artifact directory)."""
        winds = load("orchestral-winds-bridge", "profiles")
        percussion = load("orchestral-percussion-bridge", "profiles")
        unpitched = load("unpitched-percussion-bridge", "profiles")
        fretted = load("fretted-bridge", "profiles")
        result = [(r6, r5, g.HERE / "r6")]
        for key in ("woodwinds", "brass"):
            result.append((winds.CURRENT[key], winds.REVISIONS[3][key],
                           EXPERIMENTS / "orchestral-winds-bridge" / f"{key}-r4"))
        result.append((percussion.PITCHED_PERCUSSION_R3, percussion.PITCHED_PERCUSSION_R2,
                       EXPERIMENTS / "orchestral-percussion-bridge" / "pitched-percussion-r3"))
        result.append((unpitched.UNPITCHED_R5, unpitched.UNPITCHED_R4,
                       EXPERIMENTS / "unpitched-percussion-bridge" / "unpitched-percussion-r5"))
        result.append((fretted.FRETTED_R2, fretted.FRETTED,
                       EXPERIMENTS / "fretted-bridge" / "fretted-r2"))
        return result

    def test_artifacts_are_current(self):
        for spec, _, directory in self.pairs():
            for name, data in g.build(spec).items():
                self.assertEqual((directory / name).read_bytes(), data, f"{directory.name}/{name}")

    def test_pinned_beat_stress_options(self):
        expected_prev = dict(g.PINNED_OPTIONS)
        expected_curr = dict(g.PINNED_OPTIONS + g.BEAT_STRESS_OPTIONS)
        self.assertEqual(len(expected_prev), 15)
        self.assertEqual(len(expected_curr), 19)
        for spec, previous, _ in self.pairs():
            self.assertEqual(overrides(map_xml(g.build(spec))), expected_curr, spec.NAME)
            self.assertEqual(overrides(map_xml(g.build(previous))), expected_prev, previous.NAME)

    def test_only_identity_and_beat_stress_overrides_change(self):
        for spec, previous, _ in self.pairs():
            self.assertEqual(spec.REVISION, previous.REVISION + 1)
            self.assertNotEqual(spec.ENTITY_ID, previous.ENTITY_ID)
            self.assertEqual(g.dimensions(spec), g.dimensions(previous))
            self.assertEqual(g.wire_schema(spec), 2)
            manifest = json.loads(g.build(spec)["allocation.json"])
            self.assertTrue(manifest.get("written_durations"))
            self.assertTrue(manifest.get("pinned_beat_stress"))


if __name__ == "__main__":
    unittest.main()
