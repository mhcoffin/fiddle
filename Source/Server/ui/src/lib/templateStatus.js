// The playback template's status, from the server's setTemplateDirty:
// whether Dorico's installed template matches the chairs, which chairs are
// new or changed since it was installed, and whether installing now would
// downgrade Dorico's global template (PlaybackTemplateRecord.h).

const EMPTY = Object.freeze({
    known: false,
    dirty: true,
    newChairIds: [],
    changedChairIds: [],
    removedCount: 0,
    projectCopy: false,
    downgradedMaps: [],
    matchingBranches: [],
});

function normalizeMatchingBranches(list) {
    if (!Array.isArray(list)) return [];
    return list
        .filter((item) => item && typeof item === "object" && item.id)
        .map((item) => ({
            id: String(item.id),
            name: String(item.name || item.id),
            chairCount: Number(item.chairCount) || 0,
            sameBranch: Boolean(item.sameBranch),
        }));
}

/** Accepts the status object, or a bare boolean from older senders. */
export function parseTemplateStatus(data) {
    if (data && typeof data === "object") {
        return {
            ...EMPTY,
            ...data,
            newChairIds: Array.isArray(data.newChairIds) ? data.newChairIds : [],
            changedChairIds: Array.isArray(data.changedChairIds) ? data.changedChairIds : [],
            downgradedMaps: Array.isArray(data.downgradedMaps) ? data.downgradedMaps : [],
            matchingBranches: normalizeMatchingBranches(data.matchingBranches),
        };
    }
    return { ...EMPTY, known: !data, dirty: !!data };
}

const count = (n, word) => `${n} ${word}${n === 1 ? "" : "s"}`;
const formatDowngrades = (downgrades) =>
    downgrades.map((d) => `${d.label} (r${d.currentRevision} vs installed r${d.installedRevision})`).join(", ");

function chairDiffParts(status) {
    const parts = [];
    if (status.newChairIds.length) parts.push(count(status.newChairIds.length, "new chair"));
    if (status.changedChairIds.length) parts.push(`${count(status.changedChairIds.length, "chair")} changed`);
    if (status.removedCount) parts.push(`${count(status.removedCount, "chair")} removed`);
    return parts;
}

/**
 * True when the open setup uses an older playback template or older bridge-map
 * revisions than Dorico's currently installed global template.
 */
export function isOlderSetup(status) {
    return Boolean(status && (status.projectCopy || (status.downgradedMaps || []).length > 0));
}

/**
 * Whether Install Playback Template is safe and has something to install.
 * Disabled when up to date, when the project uses its own saved copy of an
 * older template, or when installing would downgrade Dorico's bridge maps.
 */
export function canInstallTemplate(status, chairCount = 1) {
    if (!status || chairCount <= 0) return false;
    if (isOlderSetup(status)) return false;
    return !!status.dirty;
}

/**
 * Quiet main-toolbar indicator state, or null when the open setup already
 * matches Dorico's currently installed playback template (or has no chairs).
 */
export function toolbarTemplateNotice(status, chairCount = 1) {
    if (!status || chairCount <= 0) return null;
    const downgrades = status.downgradedMaps || [];
    const matchingBranches = status.matchingBranches || [];

    if (isOlderSetup(status)) {
        return {
            kind: "older",
            projectCopy: Boolean(status.projectCopy),
            pillLabel: "Older template",
            tooltip: "This setup uses an older playback template than the one installed in Dorico. Click for details and options.",
            title: "Using an older playback template",
            summary: status.projectCopy
                ? "This Dorico project uses the playback template it was saved with rather than the newer global template installed in Dorico."
                : "This Fiddle setup uses an older playback template than the one currently installed in Dorico.",
            matchingBranches,
            downgrades,
        };
    }

    if (!status.dirty) return null;

    if (!status.known) {
        return {
            kind: "unrecorded",
            projectCopy: false,
            pillLabel: "Template not installed",
            tooltip: "Fiddle has no record of a playback template installed in Dorico yet. Click for details.",
            title: "Playback template not installed yet",
            summary: "Fiddle has no record of what’s installed in Dorico yet. Open Chair Manager to install the Fiddle playback template.",
            matchingBranches,
            downgrades: [],
        };
    }

    const parts = chairDiffParts(status);
    return {
        kind: "outOfDate",
        projectCopy: false,
        pillLabel: "Template out of date",
        tooltip: "Your chairs or bridge maps changed since the playback template was last installed in Dorico. Click for details.",
        title: parts.length ? `Playback template out of date: ${parts.join(", ")}` : "Playback template out of date",
        summary: "Your current Fiddle setup differs from the playback template last installed in Dorico. Reinstall from Chair Manager when you want Dorico to pick up these changes.",
        matchingBranches,
        downgrades: [],
    };
}

/**
 * Unified top-of-panel status for Dorico's playback template and bridge maps.
 * Combines template sync, older-project guidance, and built-in map updates
 * into one clear status card.
 */
export function templateSummary(status, bridgeState = {}, chairCount = 1) {
    const downgrades = status.downgradedMaps || [];
    const matchingBranches = status.matchingBranches || [];
    const downgradeKeys = new Set(downgrades.map((d) => d.key));
    const assignments = Array.isArray(bridgeState?.assignments) ? bridgeState.assignments : null;
    const assignedHashes = assignments ? new Set(assignments.map((a) => a.hash).filter(Boolean)) : null;
    const outdated = (bridgeState?.sections || []).filter((s) =>
        s.updateAvailable && (!assignedHashes || !s.hash || assignedHashes.has(s.hash) || downgradeKeys.has(s.key)));
    const canInstall = canInstallTemplate(status, chairCount);
    const canUpdateMaps = outdated.length > 0;

    if (chairCount <= 0) {
        return {
            tone: "neutral",
            badge: "Setup",
            title: "Dorico playback template",
            detail: "Add your chairs below, then install the playback template into Dorico.",
            canInstall: false,
            installTooltip: "Add a chair first",
            canUpdateMaps: false,
            olderSetup: false,
            matchingBranches: [],
            outdated,
            downgrades,
        };
    }

    if (isOlderSetup(status)) {
        const list = downgrades.length > 0 ? formatDowngrades(downgrades) : "";
        const updatesResolveDowngrades = downgrades.every((d) =>
            outdated.some((s) => s.key === d.key && (s.builtInRevision || 0) >= d.installedRevision));
        const base = status.projectCopy
            ? "Dorico keeps this project’s earlier playback template inside the project file, so playback already works as saved — no action is needed for quick tweaks or stem exports."
            : "This setup uses an earlier playback template than Dorico’s installed global template. No action is needed if this Dorico project was saved with this setup.";
        const protection = downgrades.length > 0
            ? (updatesResolveDowngrades
                ? ` Installing here is disabled so it won’t overwrite Dorico’s newer global template (${list}).`
                : ` Installing here is disabled because Dorico already has newer bridge maps (${list}) than this build of Fiddle includes.`)
            : " Installing here is disabled so it won’t overwrite Dorico’s newer global template.";
        return {
            tone: "info",
            badge: "Older setup",
            title: status.projectCopy ? "Using this project’s saved setup" : "Using an older setup",
            detail: base + protection,
            canInstall: false,
            installTooltip: downgrades.length > 0 && !updatesResolveDowngrades
                ? "Disabled: Dorico already has newer bridge maps installed than this build of Fiddle includes."
                : "Disabled: this setup is older than Dorico’s installed global template. Leave it as-is, or switch to a newer Fiddle branch below.",
            canUpdateMaps: false,
            olderSetup: true,
            matchingBranches,
            outdated,
            downgrades,
        };
    }

    if (status.dirty) {
        if (!status.known) {
            return {
                tone: "warn",
                badge: "Not recorded",
                title: "Playback template not recorded yet",
                detail: "Fiddle has no record of what’s installed in Dorico yet. Close Dorico, click Install Playback Template, then reopen Dorico and apply the Fiddle template."
                    + (canUpdateMaps ? " Newer built-in bridge maps are also available — click Update Bridge Maps first to include them." : ""),
                canInstall,
                installTooltip: "Install these chairs and bridge maps into Dorico’s global playback template",
                canUpdateMaps,
                olderSetup: false,
                matchingBranches,
                outdated,
                downgrades,
            };
        }
        const parts = chairDiffParts(status);
        return {
            tone: "warn",
            badge: "Reinstall needed",
            title: parts.length ? `Playback template out of date: ${parts.join(", ")}` : "Playback template needs reinstalling",
            detail: "Close Dorico, click Install Playback Template, then reopen Dorico and reapply the Fiddle template in open projects."
                + (canUpdateMaps ? " Newer built-in bridge maps are also available — click Update Bridge Maps first to include them." : ""),
            canInstall,
            installTooltip: "Install these chairs and bridge maps into Dorico’s global playback template",
            canUpdateMaps,
            olderSetup: false,
            matchingBranches,
            outdated,
            downgrades,
        };
    }

    if (canUpdateMaps) {
        const names = outdated.map((s) => s.label.toLowerCase()).join(", ");
        return {
            tone: "info",
            badge: "Updates available",
            title: "Newer bridge maps available",
            detail: `Fiddle includes newer built-in bridge maps for ${names}. Your current template still works, or you can update the maps and reinstall.`,
            canInstall: false,
            installTooltip: "Click Update Bridge Maps first to switch this project to the newer maps before reinstalling.",
            canUpdateMaps: true,
            olderSetup: false,
            matchingBranches: [],
            outdated,
            downgrades,
        };
    }

    return {
        tone: "ok",
        badge: "Up to date",
        title: "Dorico playback template is up to date",
        detail: "Matches the template last installed in Dorico.",
        canInstall: false,
        installTooltip: "Dorico’s playback template already matches these chairs.",
        canUpdateMaps: false,
        olderSetup: false,
        matchingBranches: [],
        outdated,
        downgrades,
    };
}

/** A chair's note in its row: why it needs a reinstall, or "" when it's installed. */
export function chairTemplateNote(status, chairId) {
    if (!status.known || isOlderSetup(status)) return "";
    if (status.newChairIds.includes(chairId)) return "New chair · reinstall template";
    if (status.changedChairIds.includes(chairId)) return "Changed · reinstall template";
    return "";
}
