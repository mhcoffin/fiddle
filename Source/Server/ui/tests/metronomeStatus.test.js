import test from "node:test";
import assert from "node:assert/strict";
import { parseMetronomeStatus, shouldWarnNoMetronome } from "../src/lib/metronomeStatus.js";

test("parseMetronomeStatus normalizes valid and malformed payloads", () => {
    assert.deepEqual(parseMetronomeStatus(null), { status: "idle", dismissed: false });
    assert.deepEqual(parseMetronomeStatus({ status: "bogus", dismissed: 1 }), { status: "idle", dismissed: true });
    assert.deepEqual(parseMetronomeStatus({ status: "receiving", dismissed: false }), { status: "receiving", dismissed: false });
    assert.deepEqual(parseMetronomeStatus({ status: "missing", dismissed: false }), { status: "missing", dismissed: false });
});

test("shouldWarnNoMetronome only warns when status is missing and not dismissed", () => {
    assert.equal(shouldWarnNoMetronome(parseMetronomeStatus({ status: "idle" })), false);
    assert.equal(shouldWarnNoMetronome(parseMetronomeStatus({ status: "receiving" })), false);
    assert.equal(shouldWarnNoMetronome(parseMetronomeStatus({ status: "missing", dismissed: false })), true);
    assert.equal(shouldWarnNoMetronome(parseMetronomeStatus({ status: "missing", dismissed: true })), false);
});
