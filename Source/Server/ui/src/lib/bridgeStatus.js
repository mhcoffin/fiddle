// Live bridge-map status for a chair, from the server's setBridgeMapState.
// Bridge assignments use 0-based ports and 1-based channels; chairs use
// 0-based ports and 0-based channels.
//
// The wording is for musicians: "version ID" is the map's revision beacon
// (keyswitches 126/127 in its Init), and "not played" is a withheld note.

export function bridgeForChair(state, chair) {
    const assignment = (state?.assignments || []).find(a => a.port === chair.port && a.channel === chair.channel + 1);
    if (!assignment) return null;
    const section = (state.sections || []).find(s => s.hash === assignment.hash);
    const doc = (state.documents || []).find(d => d.hash === assignment.hash);
    // Dorico sends every channel in its playback template its map's Init when
    // playback starts, used or not. So once other chairs have reported, a chair
    // that got nothing isn't in this project's template.
    const othersReported = (state.assignments || []).some(other => other !== assignment
        && (other.beacon === "matched" || other.beacon === "mismatched"));
    return { ...assignment, othersReported, label: section?.label || doc?.name || "Bridge map" };
}

/** "an older" or "a newer", comparing the revision playing with the assigned one. */
export const revisionAge = (a) => a.assignedRevision && a.playingRevision > a.assignedRevision ? "a newer" : "an older";

export function isPlaying(a) {
    return a.beacon !== "mismatched" && (a.verified || a.beacon === "matched");
}

/**
 * Visual severity for a chair's bridge-map status:
 * - "idle": playback hasn't started yet (calm neutral, NOT a warning)
 * - "ok": verified and playing cleanly
 * - "info": playing another known revision Dorico's project has
 * - "warn": skipped during playback, or playing with some notes not played
 * - "error": muted due to unknown/mismatched or unverified map
 */
export function statusTone(a) {
    if (a.beacon === "mismatched") return "error";
    if (a.beacon === "matched" && a.otherRevision) return a.withheldNotes > 0 ? "warn" : "info";
    if (a.beacon === "matched" || a.verified) return a.withheldNotes > 0 ? "warn" : "ok";
    if (a.beacon === "absent" && a.othersReported) return "warn";
    if (a.beacon === "absent") return "idle";
    return "error";
}

/** "Orchestral strings map", without doubling a trailing "map". */
export const mapName = (a) => /\bmap$/i.test(a.label || "") ? a.label : `${a.label} map`;

export function verificationText(a) {
    if (a.beacon === "mismatched") return "Wrong map version in Dorico · muted";
    if (a.beacon === "matched" && a.otherRevision) return `✓ Playing Dorico's r${a.playingRevision} map`;
    if (a.beacon === "matched") return "✓ Verified";
    if (a.verified) return "✓ Verified from export";
    if (a.beacon === "absent" && a.othersReported) return "Not receiving from Dorico · reapply template";
    if (a.beacon === "absent") return "Checks on playback";
    return "Unverified · muted";
}

/** Why a note wasn't played, by the server's reason key. */
export const WITHHELD_REASONS = Object.freeze({
    unverified: "map not checked",
    beaconMismatch: "Dorico has a different version",
    baseUnknown: "arrived before the starting articulation",
    invalidCommand: "unknown articulation command",
    outsideRange: "outside the instrument's range",
    unmappedPitch: "pitch not in the percussion map",
});
const reasonText = (key) => WITHHELD_REASONS[key] || "unknown reason";
const plural = (count, word) => `${count} ${word}${count === 1 ? "" : "s"}`;

function withheldCounts(a) {
    const byReason = Object.entries(a.withheldByReason || {}).filter(([, count]) => count > 0);
    if (byReason.length) return byReason.sort((x, y) => y[1] - x[1]);
    return a.withheldNotes && a.lastWithheldReason ? [[a.lastWithheldReason, a.withheldNotes]] : [];
}

/**
 * " · 2 notes not played (outside the instrument's range)", or "" when every
 * note played. A reason the status already gives (a different or unchecked
 * map) isn't repeated; several reasons are listed in the tooltip.
 */
export function withheldText(a) {
    if (!a.withheldNotes) return "";
    const reasons = withheldCounts(a);
    const statusSaysWhy = !isPlaying(a) && reasons.every(([key]) => key === "beaconMismatch" || key === "unverified");
    const why = reasons.length === 1 && !statusSaysWhy ? ` (${reasonText(reasons[0][0])})` : "";
    return ` · ${plural(a.withheldNotes, "note")} not played${why}`;
}

function explanation(a) {
    if (a.beacon === "mismatched")
        return `Dorico sent version ID ${a.receivedBeacon.join("/")}, but Fiddle installed ${a.expectedBeacon.join("/")}, `
            + (a.ambiguousRevision
                ? "and more than one revision Fiddle installed before has that version ID, so Fiddle can't tell which one Dorico has and mutes its notes. "
                : "and no revision Fiddle installed before matches it, so Dorico is playing an edited or unknown copy of this map and Fiddle mutes its notes. ")
            + "With Dorico closed, click Install Playback Template, then reapply the Fiddle template in open projects.";
    if (a.beacon === "matched" && a.otherRevision)
        return `When playback started, Dorico sent the version ID of revision ${a.playingRevision} of this map, `
            + `${revisionAge(a)} one Fiddle installed before and this project has, so Fiddle plays the chair with that revision. `
            + "Reapplying the Fiddle playback template in the project moves it to the assigned revision; nothing needs doing otherwise.";
    if (a.beacon === "matched")
        return "When playback started, Dorico sent this map's version ID (keyswitches 126/127), "
            + "and it matches the version Fiddle installed.";
    if (a.verified)
        return "You confirmed that the map Dorico exported is the one Fiddle installed. "
            + "Playback also checks Dorico's version ID.";
    if (a.beacon === "absent" && a.othersReported)
        return "When playback started, Dorico sent other chairs their map's version ID but sent nothing to this one, "
            + "so this project's playback template doesn't include it. If you haven't restarted Dorico since installing "
            + "the template, restart it; then reapply the Fiddle playback template in this project.";
    if (a.beacon === "absent")
        return "When you press Play in Dorico, Dorico sends this map's version ID (keyswitches 126/127), "
            + "and Fiddle automatically checks that it matches the version installed. Stopping playback clears the check.";
    return "This older map doesn't send a version ID during playback, so Fiddle can't verify it automatically and mutes its notes. "
        + "Update to the built-in bridge map and reinstall the playback template.";
}

/** Diagnostic counts that aren't withheld notes. */
export function counterText(a) {
    const parts = [];
    if (a.invalidCommands) parts.push(`${a.invalidCommands} invalid commands`);
    if (a.ignoredOffs) parts.push(`${a.ignoredOffs} stale Offs ignored`);
    if (a.debouncedOffs) parts.push(`${a.debouncedOffs} early Offs suppressed`);
    return parts.join(" · ");
}

/** The status tooltip: what the check means, why notes weren't played, diagnostics. */
export function statusTitle(a) {
    const reasons = withheldCounts(a);
    const notPlayed = reasons.length
        ? `Notes not played since the maps loaded: ${reasons.map(([key, count]) => `${count} ${reasonText(key)}`).join("; ")}.`
        : "";
    const counters = counterText(a);
    return [explanation(a), notPlayed, counters ? `Diagnostics: ${counters}.` : ""].filter(Boolean).join("\n\n");
}
