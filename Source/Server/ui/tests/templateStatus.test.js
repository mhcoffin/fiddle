import test from "node:test";
import assert from "node:assert/strict";
import {
    canInstallTemplate,
    chairTemplateNote,
    isOlderSetup,
    parseTemplateStatus,
    templateSummary,
    toolbarTemplateNotice,
} from "../src/lib/templateStatus.js";

test("a current template shows ok state, disabled install, no per-chair notes, and no toolbar notice", () => {
    const status = parseTemplateStatus({ known: true, dirty: false });
    const summary = templateSummary(status, {}, 3);
    assert.equal(summary.tone, "ok");
    assert.equal(summary.badge, "Up to date");
    assert.equal(summary.canInstall, false);
    assert.equal(summary.olderSetup, false);
    assert.equal(canInstallTemplate(status, 3), false);
    assert.equal(chairTemplateNote(status, "fl"), "");
    assert.equal(isOlderSetup(status), false);
    assert.equal(toolbarTemplateNotice(status, 3), null);
});

test("an out-of-date template names what changed, enables install, notes each chair, and shows a toolbar notice", () => {
    const status = parseTemplateStatus({ known: true, dirty: true, newChairIds: ["fl", "ob"], changedChairIds: ["cl"], removedCount: 1 });
    const summary = templateSummary(status, {}, 4);
    assert.equal(summary.tone, "warn");
    assert.equal(summary.title, "Playback template out of date: 2 new chairs, 1 chair changed, 1 chair removed");
    assert.match(summary.detail, /Close Dorico, click Install Playback Template/);
    assert.equal(summary.canInstall, true);
    assert.equal(chairTemplateNote(status, "fl"), "New chair · reinstall template");
    assert.equal(chairTemplateNote(status, "cl"), "Changed · reinstall template");
    assert.equal(chairTemplateNote(status, "bn"), "");
    const notice = toolbarTemplateNotice(status, 4);
    assert.equal(notice.kind, "outOfDate");
    assert.equal(notice.pillLabel, "Template out of date");
    assert.match(notice.title, /2 new chairs, 1 chair changed, 1 chair removed/);
    assert.equal(toolbarTemplateNotice(status, 0), null);
});

test("without a record Fiddle says so and doesn't guess per chair", () => {
    const status = parseTemplateStatus({ known: false, dirty: true });
    const summary = templateSummary(status, {}, 2);
    assert.equal(summary.tone, "warn");
    assert.match(summary.detail, /no record/);
    assert.equal(summary.canInstall, true);
    assert.equal(chairTemplateNote(status, "fl"), "");
    assert.equal(toolbarTemplateNotice(status, 2).kind, "unrecorded");
    assert.equal(toolbarTemplateNotice(null, 2), null);
    // Older senders sent a bare boolean.
    assert.equal(parseTemplateStatus(false).dirty, false);
    assert.equal(templateSummary(parseTemplateStatus(true), {}, 2).title, "Playback template not recorded yet");
});

test("an older project with its own copy stays calm, disables Install, hides top-level Update Bridge Maps, and surfaces matching branches", () => {
    const status = parseTemplateStatus({
        known: true,
        dirty: false,
        projectCopy: true,
        matchingBranches: [
            { id: "b-main", name: "Main Orchestra", chairCount: 40, sameBranch: true },
            { id: "", name: "ignored" },
        ],
    });
    assert.equal(isOlderSetup(status), true);
    assert.equal(status.matchingBranches.length, 1);
    const summary = templateSummary(status, {
        sections: [{ key: "strings", label: "Orchestral strings", updateAvailable: true, builtInRevision: 6 }],
    }, 2);
    assert.equal(summary.tone, "info");
    assert.equal(summary.badge, "Older setup");
    assert.equal(summary.olderSetup, true);
    assert.match(summary.title, /saved setup/);
    assert.match(summary.detail, /no action is needed/);
    assert.match(summary.detail, /overwrite Dorico’s newer global template/);
    assert.equal(chairTemplateNote(status, "fl"), "");
    assert.equal(summary.canInstall, false);
    assert.equal(summary.canUpdateMaps, false);
    assert.equal(summary.matchingBranches.length, 1);
    assert.equal(canInstallTemplate(status, 2), false);
    assert.equal(canInstallTemplate(parseTemplateStatus({ known: true, dirty: true }), 2), true);
    assert.equal(canInstallTemplate(parseTemplateStatus({ known: true, dirty: true }), 0), false);

    const notice = toolbarTemplateNotice(status, 2);
    assert.equal(notice.kind, "older");
    assert.equal(notice.pillLabel, "Older template");
    assert.equal(notice.matchingBranches.length, 1);
    assert.equal(notice.matchingBranches[0].name, "Main Orchestra");
});

test("older bridge maps disable Install calmly without pushing Update Bridge Maps or per-chair reinstall notes", () => {
    const status = parseTemplateStatus({
        known: true,
        dirty: true,
        newChairIds: ["fl"],
        downgradedMaps: [{ key: "woodwinds", label: "Orchestral woodwinds", currentRevision: 3, installedRevision: 4 }],
        matchingBranches: [{ id: "b-main", name: "Current Template", chairCount: 38, sameBranch: true }],
    });
    assert.equal(isOlderSetup(status), true);
    assert.equal(canInstallTemplate(status, 2), false);
    assert.equal(chairTemplateNote(status, "fl"), "");

    const withUpdates = templateSummary(status, {
        sections: [{ key: "woodwinds", label: "Orchestral woodwinds", updateAvailable: true, builtInRevision: 4 }],
    }, 2);
    assert.equal(withUpdates.tone, "info");
    assert.equal(withUpdates.badge, "Older setup");
    assert.equal(withUpdates.title, "Using an older setup");
    assert.equal(withUpdates.olderSetup, true);
    assert.equal(withUpdates.canInstall, false);
    assert.equal(withUpdates.canUpdateMaps, false);
    assert.match(withUpdates.detail, /Orchestral woodwinds \(r3 vs installed r4\)/);
    assert.equal(withUpdates.matchingBranches[0].id, "b-main");

    // When this Fiddle build has no newer map to offer, explain why installing is blocked.
    const olderBuild = templateSummary(status, { sections: [] }, 2);
    assert.equal(olderBuild.tone, "info");
    assert.equal(olderBuild.canInstall, false);
    assert.equal(olderBuild.canUpdateMaps, false);
    assert.match(olderBuild.detail, /than this build of Fiddle includes/);

    // Toolbar still surfaces the quiet "Older template" notice with the matching branch,
    // without falsely asserting Dorico's project copy matches.
    const notice = toolbarTemplateNotice(status, 2);
    assert.equal(notice.kind, "older");
    assert.equal(notice.projectCopy, false);
    assert.equal(notice.pillLabel, "Older template");
    assert.equal(notice.matchingBranches.length, 1);
});

test("newer built-in bridge maps surface an update offer on current setups only for active sections", () => {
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

    // A brand-new built-in section (unpinned hash "") covering an existing chair surfaces Update Bridge Maps.
    const newSection = templateSummary(status, {
        sections: [
            { key: "strings", label: "Orchestral strings", hash: "h-str", updateAvailable: false, builtInRevision: 6 },
            { key: "keyboards", label: "Keyboards", hash: "", updateAvailable: true, builtInRevision: 1 },
        ],
        assignments: [{ port: 0, channel: 2, hash: "h-str" }],
    }, 2);
    assert.equal(newSection.tone, "info");
    assert.equal(newSection.badge, "Updates available");
    assert.equal(newSection.canUpdateMaps, true);
    assert.equal(newSection.canInstall, false);
    assert.match(newSection.detail, /keyboards/i);
});
