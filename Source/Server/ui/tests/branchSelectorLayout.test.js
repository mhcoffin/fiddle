import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import test from "node:test";

const mixerSource = readFileSync(
    new URL("../src/lib/MixerPanel.svelte", import.meta.url),
    "utf8",
);
const branchSource = readFileSync(
    new URL("../src/lib/BranchSelector.svelte", import.meta.url),
    "utf8",
);

test("the mixer toolbar does not clip branch popovers", () => {
    const toolbarRule = mixerSource.match(/\.mixer-toolbar\s*\{[\s\S]*?\n\s*\}/)?.[0];
    assert.ok(toolbarRule, "mixer toolbar CSS rule should exist");
    assert.match(toolbarRule, /overflow:\s*visible/);
    assert.doesNotMatch(toolbarRule, /overflow-x:\s*auto/);
});

test("the active branch compares stable branch IDs", () => {
    assert.match(branchSource, /class:active=\{branch\.id === currentBranch\}/);
});

test("selecting or creating a branch closes the dropdown before dispatching", () => {
    for (const [name, callback] of [
        ["handleCheckout", "onCheckout("],
        ["handleCreateBranch", "onCreateBranch("],
    ]) {
        const fn = branchSource.match(new RegExp(`function ${name}\\([\\s\\S]*?\\n\\s*\\}`))?.[0];
        assert.ok(fn, `${name} should exist`);
        const closeIdx = fn.indexOf("isDropdownOpen = false");
        const callIdx = fn.indexOf(callback);
        assert.ok(closeIdx >= 0 && callIdx > closeIdx, `${name} closes dropdown before ${callback}`);
        assert.match(fn, /afterPaint\(/);
    }
    assert.match(branchSource, /requestAnimationFrame\([\s\S]*requestAnimationFrame\(/);
    assert.match(branchSource, /setTimeout\(run,\s*100\)/);
});
