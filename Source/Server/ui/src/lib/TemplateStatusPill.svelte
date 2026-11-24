<script>
    import { onMount } from "svelte";
    import { dispatchCpp, onFromCpp } from "./ipc.js";
    import { parseTemplateStatus, toolbarTemplateNotice } from "./templateStatus.js";

    let { chairCount = 0 } = $props();

    let status = $state(null);
    let open = $state(false);
    let selectedBranchId = $state("");
    let switching = $state(false);
    let switchError = $state("");
    let finishGuide = $state(null);
    let root = $state(null);
    let trigger = $state(null);

    let notice = $derived(toolbarTemplateNotice(status, chairCount));
    let visible = $derived(Boolean(notice || finishGuide));

    $effect(() => {
        const branches = notice?.matchingBranches || [];
        if (branches.length === 0) {
            selectedBranchId = "";
        } else if (!branches.some((b) => b.id === selectedBranchId)) {
            selectedBranchId = branches[0].id;
        }
    });

    const unsubscribers = [];
    unsubscribers.push(onFromCpp("setTemplateDirty", (data) => {
        status = parseTemplateStatus(data);
        if (!toolbarTemplateNotice(status, chairCount) && !finishGuide) {
            open = false;
            switchError = "";
        }
    }));
    unsubscribers.push(onFromCpp("projectBranchSwitchResult", (result) => {
        if (!switching) return;
        switching = false;
        if (result?.ok) {
            switchError = "";
            finishGuide = { branchName: result.branchName || "the newer setup" };
            open = true;
        } else {
            switchError = result?.error || "Could not switch to that setup.";
        }
    }));

    onMount(() => () => {
        for (const unsubscribe of unsubscribers) unsubscribe();
    });

    function close() {
        open = false;
    }

    function doneFinishGuide() {
        finishGuide = null;
        open = false;
    }

    function openView(view) {
        open = false;
        dispatchCpp("showView", view);
    }

    function switchToSelectedBranch(branchId) {
        const target = branchId || selectedBranchId;
        if (!target || switching) return;
        switching = true;
        switchError = "";
        dispatchCpp("switchProjectToBranch", target);
    }

    const branchMeta = (branch) => {
        const chairsLabel = `${branch.chairCount} ${branch.chairCount === 1 ? "chair" : "chairs"}`;
        return branch.sameBranch ? `latest · ${chairsLabel}` : chairsLabel;
    };
</script>

<svelte:window
    onclick={(event) => { if (open && !root?.contains(event.target)) close(); }}
    onkeydown={(event) => {
        if (open && event.key === "Escape") {
            event.preventDefault();
            close();
            trigger?.focus();
        }
    }}
/>

{#if visible}
    <div class="template-notice" bind:this={root}>
        <button
            bind:this={trigger}
            type="button"
            class="pill"
            class:finish={Boolean(finishGuide)}
            aria-expanded={open}
            aria-haspopup="dialog"
            title={finishGuide
                ? "Finish moving this Dorico project to the newer playback template."
                : notice.tooltip}
            onclick={() => { open = !open; }}
        >
            <span class="dot" class:ok={Boolean(finishGuide)} aria-hidden="true"></span>
            <span>{finishGuide ? "Finish in Dorico" : notice.pillLabel}</span>
            <span class="caret" aria-hidden="true">▾</span>
        </button>

        {#if open}
            <div class="popover" role="dialog" aria-label={finishGuide ? "Finish switching in Dorico" : notice.title}>
                {#if finishGuide}
                    <div class="popover-head">
                        <h3>Finish in Dorico</h3>
                        <button type="button" class="close-btn" aria-label="Close" onclick={close}>×</button>
                    </div>
                    <p class="summary">
                        Fiddle is now on <strong>{finishGuide.branchName}</strong>, which matches
                        Dorico’s installed playback template. Any unsaved edits were saved first.
                    </p>
                    <ol class="steps">
                        <li>
                            In Dorico, open <strong>Play → Playback Template…</strong>, select
                            <strong>Fiddle</strong>, and click <strong>Apply and Close</strong>.
                            No restart is needed.
                        </li>
                        <li>
                            If you use Dorico’s click for beat stress or Lua FX, confirm
                            <strong>Set Click Routing</strong> on the Tempo track points to
                            <strong>Fiddle, Port 1, Channel 1</strong>.
                        </li>
                        <li>
                            Play a bar to verify sound, then <strong>Save</strong> in Dorico so the
                            project remembers <strong>{finishGuide.branchName}</strong>.
                        </li>
                    </ol>
                    <p class="tip">
                        Tip: duplicate the <code>.dorico</code> file before saving if you want to keep
                        an archive of the previous mix.
                    </p>
                    <div class="footer">
                        <span class="hint">Safe to close and return here while you finish in Dorico.</span>
                        <button type="button" class="action-btn primary" onclick={doneFinishGuide}>Done</button>
                    </div>
                {:else if notice.kind === "older"}
                    <div class="popover-head">
                        <h3>{notice.title}</h3>
                        <button type="button" class="close-btn" aria-label="Close" onclick={close}>×</button>
                    </div>
                    <p class="summary">{notice.summary}</p>

                    <div class="paths">
                        <div class="path-card">
                            <div class="path-title">Just tweaking or exporting stems?</div>
                            <p class="path-body">
                                {#if notice.projectCopy}
                                    No action needed. Dorico and Fiddle are already matched to the setup
                                    this project was saved with.
                                {:else}
                                    If this Dorico project was saved with this setup, no action is
                                    needed — Dorico keeps the project’s saved template copy.
                                {/if}
                            </p>
                        </div>

                        <div class="path-card">
                            <div class="path-title">Want to move this project to your newer template?</div>
                            {#if notice.matchingBranches.length > 0}
                                <p class="path-body">
                                    Switch Fiddle to a setup matching Dorico’s installed template
                                    (any unsaved edits are saved first), then reapply the Fiddle
                                    template in Dorico.
                                </p>
                                {#if notice.matchingBranches.length === 1}
                                    {@const target = notice.matchingBranches[0]}
                                    <div class="switch-row">
                                        <div class="single-target">
                                            <strong>{target.name}</strong>
                                            <span>{branchMeta(target)}</span>
                                        </div>
                                        <button
                                            type="button"
                                            class="action-btn primary"
                                            disabled={switching}
                                            onclick={() => switchToSelectedBranch(target.id)}
                                        >{switching ? "Switching…" : `Switch to ${target.name}`}</button>
                                    </div>
                                {:else}
                                    <div class="switch-row">
                                        <select
                                            class="branch-select"
                                            aria-label="Choose a setup matching Dorico’s installed template"
                                            bind:value={selectedBranchId}
                                            disabled={switching}
                                        >
                                            {#each notice.matchingBranches as branch (branch.id)}
                                                <option value={branch.id}>{branch.name} ({branchMeta(branch)})</option>
                                            {/each}
                                        </select>
                                        <button
                                            type="button"
                                            class="action-btn primary"
                                            disabled={switching || !selectedBranchId}
                                            onclick={() => switchToSelectedBranch(selectedBranchId)}
                                        >{switching ? "Switching…" : "Switch Setup"}</button>
                                    </div>
                                {/if}
                                {#if switchError}
                                    <p class="switch-error" role="alert">{switchError}</p>
                                {/if}
                            {:else}
                                <p class="path-body">
                                    No saved Fiddle branch currently matches Dorico’s installed
                                    template. Open Project History to pick another version, or open
                                    Chair Manager to inspect the setup.
                                </p>
                            {/if}
                        </div>
                    </div>

                    <div class="footer">
                        <div class="footer-links">
                            <button type="button" class="link-btn" onclick={() => openView("chairs")}>Chair Manager…</button>
                            <button type="button" class="link-btn" onclick={() => openView("project-history")}>Project History…</button>
                        </div>
                    </div>
                {:else}
                    <div class="popover-head">
                        <h3>{notice.title}</h3>
                        <button type="button" class="close-btn" aria-label="Close" onclick={close}>×</button>
                    </div>
                    <p class="summary">{notice.summary}</p>
                    <div class="footer">
                        <span class="hint">Close Dorico before reinstalling the global template.</span>
                        <button type="button" class="action-btn primary" onclick={() => openView("chairs")}>Chair Manager…</button>
                    </div>
                {/if}
            </div>
        {/if}
    </div>
{/if}

<style>
    .template-notice {
        position: relative;
        flex-shrink: 0;
    }

    .pill {
        height: 30px;
        padding: 4px 9px;
        display: inline-flex;
        align-items: center;
        gap: 6px;
        border: 1px solid rgba(148, 163, 184, 0.22);
        border-radius: 5px;
        background: rgba(15, 23, 42, 0.45);
        color: #cbd5e1;
        font: inherit;
        font-size: 0.74rem;
        font-weight: 500;
        cursor: pointer;
        white-space: nowrap;
        transition: background 0.12s ease, border-color 0.12s ease, color 0.12s ease;
    }

    .pill:hover,
    .pill[aria-expanded="true"] {
        background: rgba(30, 41, 59, 0.9);
        border-color: rgba(148, 163, 184, 0.45);
        color: #f1f5f9;
    }

    .pill.finish {
        border-color: rgba(74, 222, 128, 0.35);
        color: #dcfce7;
    }

    .pill:focus-visible {
        outline: 2px solid #7dd3fc;
        outline-offset: 2px;
    }

    .dot {
        width: 7px;
        height: 7px;
        border-radius: 50%;
        background: #f59e0b;
        box-shadow: 0 0 6px rgba(245, 158, 11, 0.45);
        flex-shrink: 0;
    }

    .dot.ok {
        background: #4ade80;
        box-shadow: 0 0 6px rgba(74, 222, 128, 0.45);
    }

    .caret {
        color: #94a3b8;
        font-size: 0.68rem;
    }

    .popover {
        position: absolute;
        right: 0;
        top: calc(100% + 6px);
        z-index: 35;
        width: 380px;
        max-width: calc(100vw - 24px);
        padding: 13px 14px;
        display: flex;
        flex-direction: column;
        gap: 10px;
        background: #0f172a;
        border: 1px solid #475569;
        border-radius: 8px;
        box-shadow: 0 12px 30px rgba(0, 0, 0, 0.55);
        color: #cbd5e1;
        font-size: 0.76rem;
        line-height: 1.45;
        text-align: left;
    }

    .popover-head {
        display: flex;
        align-items: center;
        justify-content: space-between;
        gap: 8px;
    }

    .popover-head h3 {
        margin: 0;
        font-size: 0.85rem;
        font-weight: 650;
        color: #f1f5f9;
    }

    .close-btn {
        background: transparent;
        border: 1px solid transparent;
        border-radius: 4px;
        color: #94a3b8;
        font-size: 1rem;
        line-height: 1;
        padding: 2px 6px;
        cursor: pointer;
    }

    .close-btn:hover {
        color: #f8fafc;
        background: rgba(148, 163, 184, 0.14);
    }

    .summary,
    .tip,
    .path-body {
        margin: 0;
    }

    .summary strong,
    .steps strong {
        color: #f1f5f9;
        font-weight: 600;
    }

    .paths {
        display: flex;
        flex-direction: column;
        gap: 8px;
    }

    .path-card {
        padding: 9px 11px;
        border: 1px solid #26364d;
        border-radius: 6px;
        background: #131f33;
        display: flex;
        flex-direction: column;
        gap: 5px;
    }

    .path-title {
        font-size: 0.78rem;
        font-weight: 650;
        color: #e2e8f0;
    }

    .path-body {
        color: #94a3b8;
        font-size: 0.74rem;
    }

    .switch-row {
        margin-top: 4px;
        display: flex;
        align-items: center;
        justify-content: space-between;
        gap: 8px;
    }

    .single-target {
        min-width: 0;
        display: flex;
        flex-direction: column;
        gap: 1px;
    }

    .single-target strong {
        color: #f1f5f9;
        font-size: 0.77rem;
        overflow: hidden;
        text-overflow: ellipsis;
        white-space: nowrap;
    }

    .single-target span {
        color: #94a3b8;
        font-size: 0.7rem;
    }

    .branch-select {
        flex: 1;
        min-width: 0;
        height: 29px;
        padding: 3px 7px;
        border: 1px solid #3b4b61;
        border-radius: 5px;
        background: #0b1422;
        color: #e2e8f0;
        font: inherit;
        font-size: 0.73rem;
    }

    .branch-select:focus {
        outline: 2px solid rgba(56, 189, 248, 0.45);
        border-color: #38bdf8;
    }

    .switch-error {
        margin: 4px 0 0;
        color: #fca5a5;
        font-size: 0.72rem;
    }

    .steps {
        margin: 0;
        padding-left: 18px;
        display: flex;
        flex-direction: column;
        gap: 6px;
    }

    .tip {
        font-size: 0.72rem;
        color: #94a3b8;
        padding-top: 6px;
        border-top: 1px solid rgba(148, 163, 184, 0.16);
    }

    .tip code {
        font-family: ui-monospace, SFMono-Regular, Menlo, monospace;
        font-size: 0.7rem;
        padding: 1px 4px;
        border-radius: 3px;
        background: rgba(148, 163, 184, 0.16);
        color: #e2e8f0;
    }

    .footer {
        display: flex;
        align-items: center;
        justify-content: space-between;
        gap: 10px;
        padding-top: 4px;
        border-top: 1px solid rgba(148, 163, 184, 0.14);
    }

    .footer-links {
        display: flex;
        align-items: center;
        gap: 10px;
    }

    .hint {
        font-size: 0.7rem;
        color: #94a3b8;
    }

    .link-btn {
        padding: 3px 0;
        border: 0;
        background: transparent;
        color: #93c5fd;
        font: inherit;
        font-size: 0.73rem;
        font-weight: 500;
        cursor: pointer;
    }

    .link-btn:hover {
        color: #bfdbfe;
        text-decoration: underline;
    }

    .action-btn {
        padding: 5px 10px;
        border: 1px solid #475569;
        border-radius: 5px;
        background: #1e293b;
        color: #e2e8f0;
        font: inherit;
        font-size: 0.73rem;
        font-weight: 600;
        cursor: pointer;
        white-space: nowrap;
        flex-shrink: 0;
    }

    .action-btn.primary {
        background: #075985;
        border-color: #38bdf8;
        color: #f0f9ff;
    }

    .action-btn.primary:hover:not(:disabled) {
        background: #0369a1;
    }

    .action-btn:disabled {
        opacity: 0.5;
        cursor: default;
    }
</style>
