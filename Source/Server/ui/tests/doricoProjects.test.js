import test from "node:test";
import assert from "node:assert/strict";

import {
    deleteImpactSummary,
    formatProjectLabel,
    projectsByVersion,
} from "../src/lib/doricoProjects.js";
import { restoreBannerLook, showRestoreReport } from "../src/lib/restoreReport.js";

test("formatProjectLabel prefers displayName, falls back to file stem and default", () => {
    assert.equal(formatProjectLabel({ displayName: "Act I", filePath: "/a/b.dorico" }), "Act I");
    assert.equal(formatProjectLabel({ displayName: "", filePath: "/Users/mhc/clarinet-trio.dorico" }), "clarinet-trio");
    assert.equal(formatProjectLabel({ displayName: "", filePath: "" }), "Untitled Dorico Project");
    assert.equal(formatProjectLabel(null), "Untitled Dorico Project");
});

test("projectsByVersion maps saved projects and both exact-version and branch-HEAD pending moves", () => {
    const branches = [
        { id: "b-main", name: "Main", headHash: "v2" },
        { id: "b-new", name: "New Branch", headHash: "v5" },
    ];
    const projects = [
        {
            projectId: "p1",
            displayName: "Cue 1",
            lastBranchId: "b-main",
            lastVersionId: "v1",
            pendingBranchId: "b-new",
            pendingVersionId: "", // targets b-new HEAD (v5)
        },
        {
            projectId: "p2",
            displayName: "Cue 2",
            lastBranchId: "b-main",
            lastVersionId: "v2",
            pendingBranchId: "b-main",
            pendingVersionId: "v1", // targets exact version v1
        },
    ];

    const byVer = projectsByVersion(projects, branches);
    assert.deepEqual(byVer.get("v1").current.map((p) => p.projectId), ["p1"]);
    assert.deepEqual(byVer.get("v1").pending.map((p) => p.projectId), ["p2"]);
    assert.deepEqual(byVer.get("v2").current.map((p) => p.projectId), ["p2"]);
    assert.deepEqual(byVer.get("v5").pending.map((p) => p.projectId), ["p1"]);
});

test("deleteImpactSummary counts distinct current and pending projects referencing a version", () => {
    const branches = [{ id: "b-new", name: "New", headHash: "v5" }];
    const projects = [
        { projectId: "p1", displayName: "A", lastVersionId: "v5", pendingBranchId: "b-new", pendingVersionId: "" },
        { projectId: "p2", displayName: "B", lastVersionId: "v1", pendingBranchId: "b-new", pendingVersionId: "" },
    ];
    const impact = deleteImpactSummary("v5", projects, branches);
    assert.equal(impact.savedHere.length, 1);
    assert.equal(impact.pendingHere.length, 2);
    assert.equal(impact.totalAffected, 2);
});

test("reassigned restore report is always shown with its title and severity", () => {
    const report = {
        kind: "reassigned",
        severity: "info",
        title: 'Project moved to branch "New"',
        message: 'Moved from Main to New.',
        action: "revertReassignment",
    };
    assert.equal(showRestoreReport(report, []), true);
    assert.deepEqual(restoreBannerLook(report, []), {
        warning: false,
        title: 'Project moved to branch "New"',
    });
});
