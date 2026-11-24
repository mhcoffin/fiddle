import test from "node:test";
import assert from "node:assert/strict";
import { bridgeForChair, counterText, isPlaying, mapName, statusTitle, statusTone, verificationText, withheldText } from "../src/lib/bridgeStatus.js";

const state = {
    documents: [{ hash: "s", name: "Strings r4" }],
    sections: [{ key: "strings", label: "Orchestral strings", hash: "s" }],
    assignments: [{ port: 1, channel: 3, hash: "s", verified: false, beacon: "absent", receivedBeacon: [-1, -1], expectedBeacon: [9, 8] }],
};

test("bridge assignments use 1-based channels; chairs use 0-based", () => {
    assert.equal(bridgeForChair(state, { port: 1, channel: 2 }).label, "Orchestral strings");
    assert.equal(bridgeForChair(state, { port: 1, channel: 3 }), null);
    assert.equal(bridgeForChair({}, { port: 0, channel: 0 }), null);
});

test("the map is named once", () => {
    assert.equal(mapName({ label: "Orchestral strings" }), "Orchestral strings map");
    assert.equal(mapName({ label: "Bridge map" }), "Bridge map");
});

test("status text and tones distinguish idle waiting, verified, and mismatch cleanly", () => {
    const a = state.assignments[0];
    assert.equal(verificationText(a), "Checks on playback");
    assert.equal(statusTone(a), "idle");
    assert.equal(isPlaying(a), false);
    const matched = { ...a, beacon: "matched" };
    assert.equal(verificationText(matched), "✓ Verified");
    assert.equal(statusTone(matched), "ok");
    assert.equal(isPlaying(matched), true);
    const attested = { ...a, beacon: "unsupported", verified: true };
    assert.equal(verificationText(attested), "✓ Verified from export");
    assert.equal(statusTone(attested), "ok");
    const attestedAbsent = { ...a, beacon: "absent", verified: true, othersReported: true };
    assert.equal(verificationText(attestedAbsent), "✓ Verified from export");
    assert.equal(statusTone(attestedAbsent), "ok");
    const unverified = { ...a, beacon: "unsupported" };
    assert.equal(verificationText(unverified), "Unverified · muted");
    assert.equal(statusTone(unverified), "error");
    assert.equal(isPlaying({ ...a, beacon: "mismatched", verified: true }), false);
    const mismatched = { ...a, beacon: "mismatched", receivedBeacon: [1, 2] };
    assert.equal(verificationText(mismatched), "Wrong map version in Dorico · muted");
    assert.equal(statusTone(mismatched), "error");
    // The numbers and the fix are in the tooltip, not the row.
    assert.match(statusTitle(mismatched), /version ID 1\/2, but Fiddle installed 9\/8/);
    assert.match(statusTitle(mismatched), /Install Playback Template/);
    assert.match(statusTitle(matched), /keyswitches 126\/127/);
    for (const text of [verificationText(a), verificationText(mismatched), statusTitle(mismatched)])
        assert.doesNotMatch(text, /beacon|withheld/i, "no internal jargon");
});

test("another revision the project has plays with info tone, and says so", () => {
    const a = state.assignments[0];
    const older = { ...a, beacon: "matched", otherRevision: true, playingRevision: 3, assignedRevision: 4 };
    assert.equal(verificationText(older), "✓ Playing Dorico's r3 map");
    assert.equal(statusTone(older), "info");
    assert.equal(verificationText({ ...older, playingRevision: 5 }), "✓ Playing Dorico's r5 map");
    assert.equal(isPlaying(older), true);
    assert.match(statusTitle(older), /revision 3 of this map/);
    assert.match(statusTitle(older), /nothing needs doing/);
    // A beacon that matches several old revisions is muted, and says why.
    const ambiguous = { ...a, beacon: "mismatched", receivedBeacon: [1, 2], ambiguousRevision: true };
    assert.equal(isPlaying(ambiguous), false);
    assert.equal(statusTone(ambiguous), "error");
    assert.match(statusTitle(ambiguous), /more than one revision/);
    for (const text of [verificationText(older), statusTitle(older), statusTitle(ambiguous)])
        assert.doesNotMatch(text, /beacon|withheld/i, "no internal jargon");
});

test("a chair Dorico skips while others report warns and asks to reapply the template", () => {
    const twoChairs = { ...state, assignments: [
        { port: 1, channel: 3, hash: "s", beacon: "absent", receivedBeacon: [-1, -1], expectedBeacon: [9, 8] },
        { port: 1, channel: 4, hash: "s", beacon: "absent", receivedBeacon: [-1, -1], expectedBeacon: [9, 8] },
    ] };
    // Nothing has played: both wait quietly (idle, not warn).
    const idleChair = bridgeForChair(twoChairs, { port: 1, channel: 2 });
    assert.equal(verificationText(idleChair), "Checks on playback");
    assert.equal(statusTone(idleChair), "idle");
    // The other chair reported; this one got nothing.
    twoChairs.assignments[1] = { ...twoChairs.assignments[1], beacon: "matched", receivedBeacon: [9, 8] };
    const skipped = bridgeForChair(twoChairs, { port: 1, channel: 2 });
    assert.equal(verificationText(skipped), "Not receiving from Dorico · reapply template");
    assert.equal(statusTone(skipped), "warn");
    assert.match(statusTitle(skipped), /restart it; then reapply the Fiddle playback template/);
    assert.equal(isPlaying(skipped), false);
    assert.equal(verificationText(bridgeForChair(twoChairs, { port: 1, channel: 3 })), "✓ Verified");
});

test("notes not played say why and elevate playing tone to warn", () => {
    const playing = { ...state.assignments[0], beacon: "matched" };
    assert.equal(withheldText(playing), "");
    const outOfRange = { ...playing, withheldNotes: 2, withheldByReason: { outsideRange: 2 } };
    assert.equal(withheldText(outOfRange), " · 2 notes not played (outside the instrument's range)");
    assert.equal(statusTone(outOfRange), "warn");
    assert.equal(withheldText({ ...playing, withheldNotes: 1, lastWithheldReason: "baseUnknown" }),
        " · 1 note not played (arrived before the starting articulation)");
    const mixed = { ...playing, withheldNotes: 4, withheldByReason: { baseUnknown: 1, outsideRange: 3 } };
    assert.equal(withheldText(mixed), " · 4 notes not played");
    assert.match(statusTitle(mixed), /Notes not played since the maps loaded: 3 outside the instrument's range; 1 arrived before/);
    // A muted map's status already says why.
    const muted = { ...playing, beacon: "mismatched", receivedBeacon: [1, 2], withheldNotes: 2, withheldByReason: { beaconMismatch: 2 } };
    assert.equal(withheldText(muted), " · 2 notes not played");
    assert.equal(counterText({ withheldNotes: 2, debouncedOffs: 1 }), "1 early Offs suppressed");
});
