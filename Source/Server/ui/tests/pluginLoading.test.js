import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import test from "node:test";
import { isStripPluginLoading, pluginLoadingSummary } from "../src/lib/pluginLoading.js";

test("isStripPluginLoading identifies queued/loading strips without an active plugin", () => {
    assert.equal(isStripPluginLoading({ hasPlugin: false, pluginStatus: "loading", pluginUid: 101 }), true);
    assert.equal(isStripPluginLoading({ hasPlugin: true, pluginStatus: "loading", pluginUid: 101 }), false);
    assert.equal(isStripPluginLoading({ hasPlugin: true, pluginStatus: "loaded", pluginUid: 101 }), false);
    assert.equal(isStripPluginLoading({ hasPlugin: false, pluginStatus: "missing", pluginUid: 101 }), false);
    assert.equal(isStripPluginLoading({ hasPlugin: false, pluginStatus: "empty", pluginUid: 0 }), false);
    assert.equal(isStripPluginLoading(null), false);
});

test("pluginLoadingSummary tracks progress across loading, loaded, failed, and unassigned strips", () => {
    assert.deepEqual(pluginLoadingSummary([]), { active: false, loading: 0, loaded: 0, total: 0 });
    assert.deepEqual(pluginLoadingSummary([
        { hasPlugin: false, pluginStatus: "loading", pluginUid: 1 },
        { hasPlugin: false, pluginStatus: "loading", pluginUid: 2 },
        { hasPlugin: true, pluginStatus: "loaded", pluginUid: 3 },
        { hasPlugin: false, pluginStatus: "failed", pluginUid: 4 },
        { hasPlugin: false, pluginStatus: "empty", pluginUid: 0 },
    ]), { active: true, loading: 2, loaded: 1, total: 3 });

    assert.deepEqual(pluginLoadingSummary([
        { hasPlugin: true, pluginStatus: "loaded", pluginUid: 1 },
        { hasPlugin: false, pluginStatus: "missing", pluginUid: 2 },
        { hasPlugin: false, pluginStatus: "empty", pluginUid: 0 },
    ]), { active: false, loading: 0, loaded: 1, total: 1 });
});

test("startup skips JUCE splash screen and mixer shows dimmed strips with VSTi spinner and toolbar pill", () => {
    const main = readFileSync(new URL("../../MainComponent.cpp", import.meta.url), "utf8");
    assert.doesNotMatch(main, /"Initializing"/);
    assert.doesNotMatch(main, /setBounds\(0, 0, 0, 0\)/);
    assert.match(main, /webViewBridge_\.getMainWebComponent\(\)\.setBounds\(getLocalBounds\(\)\);/);

    const mixer = readFileSync(new URL("../src/lib/MixerPanel.svelte", import.meta.url), "utf8");
    assert.match(mixer, /class:plugin-loading=\{isStripPluginLoading\(strip\)\}/);
    assert.match(mixer, /class="vsti-loading-btn"/);
    assert.match(mixer, /class="loading-plugins-pill"/);

    const details = readFileSync(new URL("../src/lib/LayerDetailsPanel.svelte", import.meta.url), "utf8");
    assert.match(details, /isStripPluginLoading\(strip\)/);
});
