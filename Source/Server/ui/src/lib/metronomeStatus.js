// Live metronome click health reported by the server's setMetronomeStatus:
// "idle" (unchecked), "receiving" (beats arriving), or "missing" (Dorico
// playback ran without any click on Port 1, Channel 1).

const VALID_STATUSES = new Set(["idle", "receiving", "missing"]);

export const EMPTY_METRONOME_STATUS = Object.freeze({
    status: "idle",
    dismissed: false,
});

/** Normalize a setMetronomeStatus payload from C++. */
export function parseMetronomeStatus(data) {
    if (!data || typeof data !== "object") return { ...EMPTY_METRONOME_STATUS };
    const status = VALID_STATUSES.has(data.status) ? data.status : "idle";
    return { status, dismissed: Boolean(data.dismissed) };
}

/** True when the toolbar pill should warn the user about missing clicks. */
export function shouldWarnNoMetronome(state) {
    return state?.status === "missing" && !state?.dismissed;
}
