import test from "node:test";
import assert from "node:assert/strict";
import { canInstallTemplate, chairTemplateNote, parseTemplateStatus, templateSummary } from "../src/lib/templateStatus.js";

test("a current template shows ok state, disabled install, and no per-chair notes", () => {
    const status = parseTemplateStatus({ known: true, dirty: false });
    const summary = templateSummary(status, {}, 3);
    assert.equal(summary.tone, "ok");
    assert.equal(summary.badge, "Up to date");
    assert.equal(summary.canInstall, false);
    assert.equal(canInstallTemplate(status, 3), false);
    assert.equal(chairTemplateNote(status, "fl"), "");
});

test("an out-of-date template names what changed, enables install, and notes each chair", () => {
    const status = parseTemplateStatus({ known: true, dirty: true, newChairIds: ["fl", "ob"], changedChairIds: ["cl"], removedCount: 1 });
    const summary = templateSummary(status, {}, 4);
    assert.equal(summary.tone, "warn");
    assert.equal(summary.title, "Playback template out of date: 2 new chairs, 1 chair changed, 1 chair removed");
    assert.match(summary.detail, /Close Dorico, click Install Playback Template/);
    assert.equal(summary.canInstall, true);
    assert.equal(chairTemplateNote(status, "fl"), "New chair · reinstall template");
    assert.equal(chairTemplateNote(status, "cl"), "Changed · reinstall template");
    assert.equal(chairTemplateNote(status, "bn"), "");
});

test("without a record Fiddle says so and doesn't guess per chair", () => {
    const status = parseTemplateStatus({ known: false, dirty: true });
    const summary = templateSummary(status, {}, 2);
    assert.equal(summary.tone, "warn");
    assert.match(summary.detail, /no record/);
    assert.equal(summary.canInstall, true);
    assert.equal(chairTemplateNote(status, "fl"), "");
    // Older senders sent a bare boolean.
    assert.equal(parseTemplateStatus(false).dirty, false);
    assert.equal(templateSummary(parseTemplateStatus(true), {}, 2).title, "Playback template not recorded yet");
});

test("an older project with its own copy disables Install so it won't downgrade Dorico", () => {
    const status = parseTemplateStatus({ known: true, dirty: false, projectCopy: true });
    const summary = templateSummary(status, {}, 2);
    assert.equal(summary.tone, "info");
    assert.match(summary.title, /saved playback template/);
    assert.match(summary.detail, /overwrite Dorico’s newer global template/);
    assert.equal(chairTemplateNote(status, "fl"), "");
    assert.equal(summary.canInstall, false);
    assert.equal(canInstallTemplate(status, 2), false);
    assert.equal(canInstallTemplate(parseTemplateStatus({ known: true, dirty: true }), 2), true);
    assert.equal(canInstallTemplate(parseTemplateStatus({ known: true, dirty: true }), 0), false);
});

test("installing is blocked when pinned bridge maps are older than Dorico's installed maps", () => {
    const status = parseTemplateStatus({
        known: true,
        dirty: true,
        newChairIds: ["fl"],
        downgradedMaps: [{ key: "woodwinds", label: "Orchestral woodwinds", currentRevision: 3, installedRevision: 4 }],
    });
    assert.equal(canInstallTemplate(status, 2), false);
    // When newer built-in maps are available, prompt to update them first.
    const withUpdates = templateSummary(status, {
        sections: [{ key: "woodwinds", label: "Orchestral woodwinds", updateAvailable: true, builtInRevision: 4 }],
    }, 2);
    assert.equal(withUpdates.tone, "warn");
    assert.equal(withUpdates.badge, "Downgrade prevented");
    assert.equal(withUpdates.canInstall, false);
    assert.equal(withUpdates.canUpdateMaps, true);
    assert.match(withUpdates.title, /Update bridge maps before installing/);
    assert.match(withUpdates.detail, /Orchestral woodwinds \(r3 vs installed r4\)/);
    // When this Fiddle build has no newer map to offer, explain why installing is blocked.
    const olderBuild = templateSummary(status, { sections: [] }, 2);
    assert.equal(olderBuild.canInstall, false);
    assert.equal(olderBuild.canUpdateMaps, false);
    assert.match(olderBuild.title, /avoid downgrading Dorico/);
    // An unrelated section update, or a built-in still older than installed, must not promise updating unblocks install.
    const unrelatedUpdate = templateSummary(status, {
        sections: [{ key: "strings", label: "Orchestral strings", updateAvailable: true, builtInRevision: 6 }],
    }, 2);
    assert.equal(unrelatedUpdate.canInstall, false);
    assert.equal(unrelatedUpdate.canUpdateMaps, true);
    assert.match(unrelatedUpdate.title, /avoid downgrading Dorico/);
    const insufficientUpdate = templateSummary(status, {
        sections: [{ key: "woodwinds", label: "Orchestral woodwinds", updateAvailable: true, builtInRevision: 3 }],
    }, 2);
    assert.equal(insufficientUpdate.canInstall, false);
    assert.equal(insufficientUpdate.canUpdateMaps, true);
    assert.match(insufficientUpdate.title, /avoid downgrading Dorico/);
});

test("newer built-in bridge maps surface an update offer only for active or downgraded sections", () => {
    const status = parseTemplateStatus({ known: true, dirty: false });
    const summary = templateSummary(status, {
        sections: [
            { key: "woodwinds", label: "Orchestral woodwinds", hash: "h-ww", updateAvailable: true, builtInRevision: 4 },
            { key: "fretted", label: "Fretted instruments", hash: "h-fr", updateAvailable: true, builtInRevision: 2 },
        ],
        assignments: [{ port: 0, channel: 2, hash: "h-ww" }],
    }, 2);
    assert.equal(summary.tone, "info");
    assert.equal(summary.badge, "Updates available");
    assert.equal(summary.canUpdateMaps, true);
    assert.equal(summary.canInstall, false);
    assert.match(summary.detail, /orchestral woodwinds/);
    assert.doesNotMatch(summary.detail, /fretted/i);

    // An unused pinned section with an available update leaves an up-to-date project clean.
    const unusedOnly = templateSummary(status, {
        sections: [{ key: "fretted", label: "Fretted instruments", hash: "h-fr", updateAvailable: true, builtInRevision: 2 }],
        assignments: [{ port: 0, channel: 2, hash: "h-str" }],
    }, 1);
    assert.equal(unusedOnly.tone, "ok");
    assert.equal(unusedOnly.canUpdateMaps, false);

    // A newly added chair whose section isn't assigned yet still surfaces its update when it resolves a downgrade.
    const newChairDowngrade = templateSummary(parseTemplateStatus({
        known: true,
        dirty: true,
        newChairIds: ["gtr"],
        downgradedMaps: [{ key: "fretted", label: "Fretted instruments", currentRevision: 1, installedRevision: 2 }],
    }), {
        sections: [{ key: "fretted", label: "Fretted instruments", hash: "h-fr", updateAvailable: true, builtInRevision: 2 }],
        assignments: [{ port: 0, channel: 2, hash: "h-str" }],
    }, 2);
    assert.equal(newChairDowngrade.canUpdateMaps, true);
    assert.match(newChairDowngrade.title, /Update bridge maps before installing/);
});
