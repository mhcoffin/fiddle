// Pure-function model helpers for associating Dorico projects with Fiddle's
// version DAG (used by VersionHistory.svelte and unit-tested with node --test).

/**
 * Derive a clean user-facing label for a Dorico project record.
 * @param {any} project
 * @returns {string}
 */
export function formatProjectLabel(project) {
    if (!project) return "Untitled Dorico Project";
    const explicit = typeof project.displayName === "string" ? project.displayName.trim() : "";
    if (explicit) return explicit;
    const path = typeof project.filePath === "string" ? project.filePath.trim() : "";
    if (path) {
        const base = path.split(/[\\/]/).pop() || "";
        const stem = base.replace(/\.[^.]+$/, "").trim();
        if (stem) return stem;
    }
    return "Untitled Dorico Project";
}

/**
 * Group Dorico projects by DAG version hash:
 * - `current`: projects whose last saved/reported version is `versionId`
 * - `pending`: projects with a queued move targeting `versionId` directly,
 *   or targeting a branch's HEAD whose `headHash === versionId`
 *
 * @param {any[]} projects
 * @param {any[]} branches
 * @returns {Map<string, { current: any[], pending: any[] }>}
 */
export function projectsByVersion(projects, branches) {
    const map = new Map();
    const branchHeadById = new Map();
    for (const b of Array.isArray(branches) ? branches : []) {
        if (b && b.id && b.headHash) branchHeadById.set(b.id, b.headHash);
    }

    const ensure = (hash) => {
        let entry = map.get(hash);
        if (!entry) {
            entry = { current: [], pending: [] };
            map.set(hash, entry);
        }
        return entry;
    };

    for (const p of Array.isArray(projects) ? projects : []) {
        if (!p || !p.projectId) continue;
        if (p.lastVersionId) {
            ensure(p.lastVersionId).current.push(p);
        }
        if (p.pendingBranchId) {
            const targetHash = p.pendingVersionId || branchHeadById.get(p.pendingBranchId) || "";
            if (targetHash) {
                ensure(targetHash).pending.push(p);
            }
        }
    }
    return map;
}

/**
 * Return Dorico projects impacted if `versionHash` is deleted:
 * - `savedHere`: projects whose `.dorico` file was last saved at `versionHash`
 * - `pendingHere`: projects queued to move specifically to `versionHash` (or
 *   to the HEAD of a branch currently at `versionHash`)
 *
 * @param {string} versionHash
 * @param {any[]} projects
 * @param {any[]} branches
 */
export function deleteImpactSummary(versionHash, projects, branches) {
    const byVer = projectsByVersion(projects, branches);
    const entry = byVer.get(versionHash) || { current: [], pending: [] };
    return {
        savedHere: entry.current,
        pendingHere: entry.pending,
        totalAffected: new Set([
            ...entry.current.map((p) => p.projectId),
            ...entry.pending.map((p) => p.projectId),
        ]).size,
    };
}
