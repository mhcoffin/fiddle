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
});

/** Accepts the status object, or a bare boolean from older senders. */
export function parseTemplateStatus(data) {
    if (data && typeof data === "object") {
        return {
            ...EMPTY,
            ...data,
            newChairIds: Array.isArray(data.newChairIds) ? data.newChairIds : [],
            changedChairIds: Array.isArray(data.changedChairIds) ? data.changedChairIds : [],
            downgradedMaps: Array.isArray(data.downgradedMaps) ? data.downgradedMaps : [],
        };
    }
    return { ...EMPTY, known: !data, dirty: !!data };
}

const count = (n, word) => `${n} ${word}${n === 1 ? "" : "s"}`;
const formatDowngrades = (downgrades) =>
    downgrades.map((d) => `${d.label} (r${d.currentRevision} vs installed r${d.installedRevision})`).join(", ");

/**
 * Whether Install Playback Template is safe and has something to install.
 * Disabled when up to date, when the project uses its own saved copy of an
 * older template, or when installing would downgrade Dorico's bridge maps.
 */
export function canInstallTemplate(status, chairCount = 1) {
    if (chairCount <= 0) return false;
    if (status.projectCopy) return false;
    if ((status.downgradedMaps || []).length > 0) return false;
    return !!status.dirty;
}

/**
 * Unified top-of-panel status for Dorico's playback template and bridge maps.
 * Combines template sync, downgrade protection, and built-in map updates into
 * one clear status card.
 */
export function templateSummary(status, bridgeState = {}, chairCount = 1) {
    const downgrades = status.downgradedMaps || [];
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
            outdated,
            downgrades,
        };
    }

    if (status.projectCopy) {
        return {
            tone: "info",
            badge: "Saved with project",
            title: "Using this project’s saved playback template",
            detail: "Dorico keeps this project’s earlier template inside the project file, so no reinstall is needed. "
                + "Installing here is disabled so it won’t overwrite Dorico’s newer global template."
                + (canUpdateMaps ? " You can still update this project’s bridge maps to move it to the latest version." : ""),
            canInstall: false,
            installTooltip: "Disabled: this older project already has its own saved template in Dorico, and installing would overwrite Dorico’s newer global template.",
            canUpdateMaps,
            outdated,
            downgrades,
        };
    }

    if (downgrades.length > 0) {
        const list = formatDowngrades(downgrades);
        const updatesResolveDowngrades = downgrades.every((d) =>
            outdated.some((s) => s.key === d.key && (s.builtInRevision || 0) >= d.installedRevision));
        if (updatesResolveDowngrades) {
            return {
                tone: "warn",
                badge: "Downgrade prevented",
                title: "Update bridge maps before installing",
                detail: `Installing now would downgrade Dorico’s bridge maps: ${list}. Update this project’s bridge maps first.`,
                canInstall: false,
                installTooltip: "Disabled until this project’s bridge maps are updated (installing now would downgrade Dorico’s installed maps).",
                canUpdateMaps: true,
                outdated,
                downgrades,
            };
        }
        return {
            tone: "warn",
            badge: "Downgrade prevented",
            title: "Installing blocked to avoid downgrading Dorico",
            detail: `Dorico already has newer bridge maps installed (${list}) than this build of Fiddle includes. Open a newer build of Fiddle to install.`,
            canInstall: false,
            installTooltip: "Disabled: Dorico already has newer bridge maps installed than this build of Fiddle includes.",
            canUpdateMaps,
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
                outdated,
                downgrades,
            };
        }
        const parts = [];
        if (status.newChairIds.length) parts.push(count(status.newChairIds.length, "new chair"));
        if (status.changedChairIds.length) parts.push(`${count(status.changedChairIds.length, "chair")} changed`);
        if (status.removedCount) parts.push(`${count(status.removedCount, "chair")} removed`);
        return {
            tone: "warn",
            badge: "Reinstall needed",
            title: parts.length ? `Playback template out of date: ${parts.join(", ")}` : "Playback template needs reinstalling",
            detail: "Close Dorico, click Install Playback Template, then reopen Dorico and reapply the Fiddle template in open projects."
                + (canUpdateMaps ? " Newer built-in bridge maps are also available — click Update Bridge Maps first to include them." : ""),
            canInstall,
            installTooltip: "Install these chairs and bridge maps into Dorico’s global playback template",
            canUpdateMaps,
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
        outdated,
        downgrades,
    };
}

/** A chair's note in its row: why it needs a reinstall, or "" when it's installed. */
export function chairTemplateNote(status, chairId) {
    if (!status.known || status.projectCopy) return "";
    if (status.newChairIds.includes(chairId)) return "New chair · reinstall template";
    if (status.changedChairIds.includes(chairId)) return "Changed · reinstall template";
    return "";
}
