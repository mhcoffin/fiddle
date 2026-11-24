import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import test from "node:test";

test("bridge maps offer built-in updates without jargon or manual refresh button", () => {
    const pane = readFileSync(new URL("../src/lib/BridgeMaps.svelte", import.meta.url), "utf8");
    const manager = readFileSync(new URL("../src/lib/ChairManager.svelte", import.meta.url), "utf8");
    assert.match(pane, /dispatchCpp\("useBuiltInBridgeMaps"/);
    assert.match(pane, /section\.updateAvailable/);
    assert.match(pane, /Update to r\{section\.builtInRevision\}/);
    assert.doesNotMatch(pane, /Refresh live status/);
    assert.doesNotMatch(pane, /wire schema/);
    assert.match(manager, /Update Bridge Maps/);
    assert.match(manager, /Install Playback Template/);
    const handlers = readFileSync(new URL("../../BridgeMapUi.cpp", import.meta.url), "utf8");
    assert.match(handlers, /registerHandler\("useBuiltInBridgeMaps"/);
    assert.match(handlers, /setBuiltIns\(/);
    const commands = readFileSync(new URL("../../BridgeMapCommands.h", import.meta.url), "utf8");
    assert.match(commands, /setProperty\("updateAvailable"/);
    assert.match(commands, /setProperty\("builtInOlder"/);
});
