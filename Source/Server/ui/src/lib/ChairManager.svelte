<script>
    import { onMount } from "svelte";
    import { dispatchCpp, onFromCpp } from "./ipc.js";
    import { populateScoreOrder } from "./orchestralOrder.js";
    import { groupChairs, searchDoricoInstruments, suggestedChairName, suggestedChairRole } from "./chairModel.js";
    import { isKitInstrument, kitChairNames, kitPayload, suggestedKitName } from "./kitModel.js";
    import { bridgeForChair, mapName, statusTitle, statusTone, verificationText, withheldText } from "./bridgeStatus.js";
    import { chairTemplateNote, parseTemplateStatus, templateSummary } from "./templateStatus.js";
    import BridgeMaps from "./BridgeMaps.svelte";

    let { onClose = () => {} } = $props();
    let chairs = $state([]);
    let instruments = $state([]);
    let adding = $state(false);
    let query = $state("");
    let selectedInstrument = $state(null);
    let role = $state("section");
    let chairName = $state("");
    let pendingDeleteId = $state("");
    // Percussion kits (docs/percussion-kits.md). kitDraft is a kit being
    // composed in the Add dialog; kitTarget an existing kit gaining an
    // instrument.
    let kitDraft = $state(null);
    let kitTarget = $state(null);
    let kitQuery = $state("");
    let kitResults = $derived(searchDoricoInstruments(instruments, kitQuery)
        .filter((instrument) => !isKitInstrument(instrument)));
    let kitDraftNames = $derived(kitDraft ? kitChairNames(kitDraft.entityIds, instruments) : []);
    let templateStatus = $state(parseTemplateStatus(true));
    let installing = $state(false);
    let message = $state("");
    let selectedBranchId = $state("");
    let switchingBranch = $state(false);
    let switchError = $state("");
    let finishGuide = $state(null);
    let undoState = $state({ canUndo: false, canRedo: false, undoDescription: "", redoDescription: "" });
    let bridgeState = $state({ documents: [], assignments: [], sections: [], error: "" });
    let summary = $derived(templateSummary(templateStatus, bridgeState, chairs.length));
    let groups = $derived(groupChairs(chairs));
    let results = $derived(searchDoricoInstruments(instruments, query));

    $effect(() => {
        const branches = summary.matchingBranches || [];
        if (branches.length === 0) {
            selectedBranchId = "";
        } else if (!branches.some((b) => b.id === selectedBranchId)) {
            selectedBranchId = branches[0].id;
        }
    });

    const clearMessageLater = () => setTimeout(() => { message = ""; }, 5000);

    const unsubscribers = [];
    unsubscribers.push(onFromCpp("setUndoState", (data) => { undoState = data; }));
    unsubscribers.push(onFromCpp("setChairState", (data) => {
        chairs = Array.isArray(data) ? data : [];
    }));
    unsubscribers.push(onFromCpp("setDoricoInstruments", (data) => {
        instruments = Array.isArray(data) ? data : [];
        populateScoreOrder(instruments);
    }));
    unsubscribers.push(onFromCpp("setTemplateDirty", (data) => { templateStatus = parseTemplateStatus(data); }));
    unsubscribers.push(onFromCpp("setBridgeMapState", (data) => { bridgeState = data || bridgeState; }));
    unsubscribers.push(onFromCpp("chairOperationResult", (data) => {
        message = typeof data === "string" ? data : "The chair could not be changed";
        clearMessageLater();
    }));
    unsubscribers.push(onFromCpp("chairTemplateResult", (data) => {
        installing = false;
        message = typeof data === "string" ? data : "Playback template operation finished";
        clearMessageLater();
    }));
    unsubscribers.push(onFromCpp("projectBranchSwitchResult", (result) => {
        if (!switchingBranch) return;
        switchingBranch = false;
        if (result?.ok) {
            switchError = "";
            finishGuide = { branchName: result.branchName || "the newer setup" };
        } else {
            switchError = result?.error || "Could not switch to that setup.";
        }
    }));

    onMount(() => {
        dispatchCpp("requestChairs");
        dispatchCpp("requestDoricoInstruments");
        return () => unsubscribers.forEach((unsubscribe) => unsubscribe());
    });

    const openAdd = () => {
        query = "";
        selectedInstrument = null;
        role = "section";
        chairName = "";
        kitDraft = null;
        kitTarget = null;
        adding = true;
    };

    const instrumentName = (entityID) =>
        instruments.find((item) => item.entityID === entityID)?.name || entityID;

    const startKit = (instrument) => {
        kitQuery = "";
        kitDraft = {
            name: suggestedKitName(instrument?.name || "Kit", chairs),
            entityIds: instrument ? [...instrument.kitInstruments] : [],
            preset: instrument?.name || "",
        };
    };

    const createKit = () => {
        if (!kitDraft || !kitDraft.name.trim() || kitDraft.entityIds.length === 0) return;
        dispatchCpp("createKit", kitPayload(kitDraft.name, kitDraft.entityIds, instruments));
        kitDraft = null;
        adding = false;
    };

    const openAddToKit = (unit) => {
        openAdd();
        kitTarget = { kitId: unit.kitId, kitName: unit.kitName, family: unit.chairs[0]?.family || "",
            entityIds: unit.chairs.map((chair) => chair.entityID) };
    };

    const addToKit = (instrument) => {
        if (!kitTarget) return;
        const names = kitChairNames([...kitTarget.entityIds, instrument.entityID], instruments);
        dispatchCpp("createChair", {
            entityID: instrument.entityID,
            family: kitTarget.family || instrument.family,
            role: "solo",
            name: names[names.length - 1],
            kitId: kitTarget.kitId,
            kitName: kitTarget.kitName,
        });
        kitTarget = null;
        adding = false;
    };

    const renameKit = (unit, input) => {
        const name = input.value.trim();
        if (name && name !== unit.kitName) dispatchCpp("renameKit", { kitId: unit.kitId, name });
        else if (!name) input.value = unit.kitName;
    };

    const selectInstrument = (instrument) => {
        if (kitTarget) { addToKit(instrument); return; }
        if (isKitInstrument(instrument)) { startKit(instrument); return; }
        selectedInstrument = instrument;
        role = suggestedChairRole(instrument);
        chairName = suggestedChairName(instrument, role, chairs);
    };

    const changeRole = (value) => {
        role = value;
        if (selectedInstrument)
            chairName = suggestedChairName(selectedInstrument, role, chairs);
    };

    const createChair = () => {
        if (!selectedInstrument || !chairName.trim()) return;
        dispatchCpp("createChair", {
            entityID: selectedInstrument.entityID,
            family: selectedInstrument.family,
            role,
            name: chairName.trim(),
        });
        adding = false;
    };

    const renameChair = (chair, input) => {
        const name = input.value.trim();
        if (name && name !== chair.name)
            dispatchCpp("updateChair", { id: chair.id, name });
        else if (!name)
            input.value = chair.name;
    };

    const updateChairRole = (chair, nextRole) => {
        if (nextRole === chair.role) return;
        dispatchCpp("updateChair", { id: chair.id, name: chair.name, role: nextRole });
    };

    const installTemplate = () => {
        if (installing || !summary.canInstall) return;
        installing = true;
        message = "";
        dispatchCpp("installChairTemplate");
    };

    const updateAllBridgeMaps = () => {
        if (bridgeState.busy) return;
        dispatchCpp("useBuiltInBridgeMaps");
    };

    const switchToBranch = (branchId) => {
        const target = branchId || selectedBranchId;
        if (!target || switchingBranch) return;
        switchingBranch = true;
        switchError = "";
        dispatchCpp("switchProjectToBranch", target);
    };

    const branchMeta = (branch) => {
        const chairsLabel = `${branch.chairCount} ${branch.chairCount === 1 ? "chair" : "chairs"}`;
        return branch.sameBranch ? `latest · ${chairsLabel}` : chairsLabel;
    };

</script>

{#snippet chairRow(chair, inKit)}
<article class="chair-row" class:in-kit={inKit}>
    <input
        class="chair-name"
        value={chair.name}
        aria-label={`Name for ${chair.name}`}
        onblur={(event) => renameChair(chair, event.currentTarget)}
        onkeydown={(event) => {
            if (event.key === "Enter") event.currentTarget.blur();
            if (event.key === "Escape") {
                event.currentTarget.value = chair.name;
                event.currentTarget.blur();
            }
        }}
    />
    <div class="identity">
        <strong>{instruments.find((item) => item.entityID === chair.entityID)?.name || chair.entityID}</strong>
        <div class="role-row">
            {#if inKit}
                <span>Solo player · in kit</span>
            {:else}
            <select
                class="chair-role"
                aria-label={`Player type for ${chair.name}`}
                value={chair.role}
                onchange={(event) => updateChairRole(chair, event.currentTarget.value)}
            >
                <option value="solo">Solo player</option>
                <option value="section">Section player</option>
            </select>
            {/if}
            <span>instance {chair.ordinal}</span>
        </div>
    </div>
    <div class="midi">
        <span>MIDI destination</span>
        <strong>Port {chair.port + 1} · Channel {chair.channel + 1}</strong>
        {#if chairTemplateNote(templateStatus, chair.id)}
            <span class="bridge warn" title="This chair doesn’t match Dorico’s installed playback template yet. Close Dorico, click Install Playback Template, then reapply the Fiddle template in open projects.">{chairTemplateNote(templateStatus, chair.id)}</span>
        {:else if bridgeForChair(bridgeState, chair)}
            {@const bridge = bridgeForChair(bridgeState, chair)}
            <span class={`bridge ${statusTone(bridge)}`} title={statusTitle(bridge)}>{`${mapName(bridge)} · ${verificationText(bridge)}${withheldText(bridge)}`}</span>
        {/if}
    </div>
    <button
        class:confirm={pendingDeleteId === chair.id}
        class="delete"
        onclick={() => {
            if (pendingDeleteId === chair.id) {
                dispatchCpp("deleteChair", chair.id);
                pendingDeleteId = "";
            } else pendingDeleteId = chair.id;
        }}
    >{pendingDeleteId === chair.id
        ? (chair.layerCount > 0
            ? `Delete chair + ${chair.layerCount} ${chair.layerCount === 1 ? "layer" : "layers"}`
            : "Confirm delete")
        : "Delete"}</button>
</article>
{/snippet}

<dialog class="panel" aria-label="Chair Manager" open>
        <header>
            <div>
                <h2>Chair Manager</h2>
                <p>Define the instruments Dorico sends to Fiddle. Sound layers are assigned separately in the mixer.</p>
            </div>
            <div class="header-actions">
                <button disabled={!undoState.canUndo}
                    title={undoState.undoDescription ? `Undo: ${undoState.undoDescription}` : "Nothing to undo"}
                    onclick={() => dispatchCpp("undo")}>Undo</button>
                <button disabled={!undoState.canRedo}
                    title={undoState.redoDescription ? `Redo: ${undoState.redoDescription}` : "Nothing to redo"}
                    onclick={() => dispatchCpp("redo")}>Redo</button>
                <button onclick={onClose}>Close</button>
            </div>
        </header>

        <div class="content">
            <section class={`dorico-card ${summary.tone}`} aria-label="Dorico playback template">
                <div class="dorico-main">
                    <div class="dorico-copy" role="status">
                        <div class="dorico-title-row">
                            <span class={`status-badge ${summary.tone}`}>{summary.badge}</span>
                            <strong>{summary.title}</strong>
                        </div>
                        <p class="dorico-detail">{summary.detail}</p>
                    </div>
                    <div class="dorico-actions">
                        {#if summary.canUpdateMaps}
                            <button
                                class:primary={!summary.canInstall}
                                disabled={bridgeState.busy}
                                title={bridgeState.busy ? "Stop playback before updating bridge maps" : "Switch this project to Fiddle’s latest built-in bridge maps"}
                                onclick={updateAllBridgeMaps}
                            >Update Bridge Maps</button>
                        {/if}
                        <button
                            class="install"
                            onclick={installTemplate}
                            disabled={installing || !summary.canInstall}
                            title={summary.installTooltip}
                        >{installing ? "Installing…" : "Install Playback Template"}</button>
                    </div>
                </div>
                {#if bridgeState.error}
                    <div class="dorico-error" role="alert">{bridgeState.error}</div>
                {/if}
                {#if finishGuide}
                    <div class="dorico-guide finish" role="status">
                        <div class="guide-head">
                            <strong>Finish moving to {finishGuide.branchName} in Dorico</strong>
                            <button onclick={() => { finishGuide = null; }}>Done</button>
                        </div>
                        <p class="guide-copy">
                            Fiddle is now on <strong>{finishGuide.branchName}</strong> (any unsaved edits were saved first).
                            Because Dorico already has this template installed, no restart is needed:
                        </p>
                        <ol class="guide-steps">
                            <li>In Dorico, open <strong>Play → Playback Template…</strong>, select <strong>Fiddle</strong>, and click <strong>Apply and Close</strong>.</li>
                            <li>If you use Dorico’s click for beat stress or Lua FX, check <strong>Set Click Routing</strong> on the Tempo track (<strong>Fiddle, Port 1, Channel 1</strong>).</li>
                            <li>Play a bar to confirm sound, then <strong>Save</strong> in Dorico so the project remembers <strong>{finishGuide.branchName}</strong>.</li>
                        </ol>
                    </div>
                {:else if summary.olderSetup && summary.matchingBranches.length > 0}
                    <div class="dorico-guide">
                        <div class="guide-copy-col">
                            <strong>Move this project to your newer template</strong>
                            <p class="guide-copy">
                                Switch Fiddle to a setup matching Dorico’s installed template (any unsaved edits are saved first),
                                then reapply the Fiddle template in Dorico.
                            </p>
                            {#if switchError}
                                <p class="guide-error" role="alert">{switchError}</p>
                            {/if}
                        </div>
                        <div class="guide-controls">
                            {#if summary.matchingBranches.length === 1}
                                {@const target = summary.matchingBranches[0]}
                                <button
                                    class="primary"
                                    disabled={switchingBranch}
                                    title={`${target.name} (${branchMeta(target)})`}
                                    onclick={() => switchToBranch(target.id)}
                                >{switchingBranch ? "Switching…" : `Switch to ${target.name}`}</button>
                            {:else}
                                <select
                                    class="branch-select"
                                    aria-label="Choose a setup matching Dorico’s installed template"
                                    bind:value={selectedBranchId}
                                    disabled={switchingBranch}
                                >
                                    {#each summary.matchingBranches as branch (branch.id)}
                                        <option value={branch.id}>{branch.name} ({branchMeta(branch)})</option>
                                    {/each}
                                </select>
                                <button
                                    class="primary"
                                    disabled={switchingBranch || !selectedBranchId}
                                    onclick={() => switchToBranch(selectedBranchId)}
                                >{switchingBranch ? "Switching…" : "Switch Setup"}</button>
                            {/if}
                        </div>
                    </div>
                {/if}
                <BridgeMaps {bridgeState} />
            </section>

            {#if message}
                <div class:error={message.startsWith("Error") || message.startsWith("Could") || message.startsWith("Add ")} class="message">{message}</div>
            {/if}

            <div class="chairs-header">
                <div class="chairs-title">
                    <h3>Dorico chairs</h3>
                    <span class="count-pill">{chairs.length}</span>
                </div>
                <button class="primary" onclick={openAdd}>Add Chair</button>
            </div>

            {#if chairs.length === 0}
                <div class="empty">
                    <strong>No chairs yet</strong>
                    <span>Add the orchestral destinations that should appear in Dorico, such as Violin 1 or Solo Violin 1.</span>
                </div>
            {:else}
                <div class="groups">
                    {#each groups as group (group.key)}
                        <section class="family-group">
                            <div class="family-heading">
                                <h4>{group.label}</h4>
                                <span>{group.chairs.length}</span>
                            </div>
                            <div class="chair-list">
                                {#each group.units as unit (unit.kitId || unit.chair.id)}
                                    {#if unit.kitId}
                                        <section class="kit" aria-label={`Kit ${unit.kitName}`}>
                                            <div class="kit-heading">
                                                <input
                                                    class="kit-name"
                                                    value={unit.kitName}
                                                    aria-label={`Name for kit ${unit.kitName}`}
                                                    onblur={(event) => renameKit(unit, event.currentTarget)}
                                                    onkeydown={(event) => {
                                                        if (event.key === "Enter") event.currentTarget.blur();
                                                        if (event.key === "Escape") {
                                                            event.currentTarget.value = unit.kitName;
                                                            event.currentTarget.blur();
                                                        }
                                                    }}
                                                />
                                                <span class="kit-summary">Kit · {unit.chairs.length} {unit.chairs.length === 1 ? "instrument" : "instruments"}, each on its own channel</span>
                                                <button onclick={() => openAddToKit(unit)}>Add Instrument</button>
                                                <button
                                                    class:confirm={pendingDeleteId === unit.kitId}
                                                    class="delete"
                                                    onclick={() => {
                                                        if (pendingDeleteId === unit.kitId) {
                                                            dispatchCpp("deleteKit", unit.kitId);
                                                            pendingDeleteId = "";
                                                        } else pendingDeleteId = unit.kitId;
                                                    }}
                                                >{pendingDeleteId === unit.kitId ? `Delete ${unit.chairs.length} ${unit.chairs.length === 1 ? "chair" : "chairs"}` : "Delete Kit"}</button>
                                            </div>
                                            {#each unit.chairs as chair (chair.id)}
                                                {@render chairRow(chair, true)}
                                            {/each}
                                        </section>
                                    {:else}
                                        {@render chairRow(unit.chair, false)}
                                    {/if}
                                {/each}
                            </div>
                        </section>
                    {/each}
                </div>
            {/if}
        </div>

        {#if adding}
            <div class="add-backdrop">
                <section class="add-dialog" aria-label="Add Chair">
                    <div class="add-heading">
                        {#if kitTarget}
                            <div><h3>Add to {kitTarget.kitName}</h3><p>Choose an instrument. It gets a solo chair of its own in the kit.</p></div>
                        {:else if kitDraft}
                            <div><h3>Add Kit</h3><p>One solo chair per instrument, each on its own channel. List the same instruments as the kit in Dorico.</p></div>
                        {:else}
                            <div><h3>Add Chair</h3><p>Choose the Dorico instrument and player type, or a percussion kit.</p></div>
                        {/if}
                        <button onclick={() => { adding = false; kitDraft = null; kitTarget = null; }}>Cancel</button>
                    </div>

                    {#if kitDraft}
                        <label for="kit-name">Kit name</label>
                        <input id="kit-name" class="search" bind:value={kitDraft.name} />
                        <div class="kit-draft" aria-label="Kit instruments">
                            {#if kitDraft.entityIds.length === 0}
                                <div class="search-hint">Add the kit's instruments below.</div>
                            {/if}
                            {#each kitDraft.entityIds as entityID, index (`${entityID}:${index}`)}
                                <div class="kit-draft-row">
                                    <strong>{kitDraftNames[index]}</strong>
                                    <span>{entityID}</span>
                                    <button
                                        aria-label={`Remove ${kitDraftNames[index]}`}
                                        onclick={() => { kitDraft.entityIds = kitDraft.entityIds.filter((_, i) => i !== index); }}
                                    >Remove</button>
                                </div>
                            {/each}
                        </div>
                        <label for="kit-search">Add an instrument</label>
                        <input id="kit-search" class="search" type="search" bind:value={kitQuery}
                            placeholder="Type an instrument name, such as snare or tom" />
                        {#if kitQuery.trim()}
                            <div class="search-results kit-search-results">
                                {#each kitResults as instrument (instrument.entityID)}
                                    <button class="instrument-choice" onclick={() => { kitDraft.entityIds = [...kitDraft.entityIds, instrument.entityID]; kitQuery = ""; }}>
                                        <strong>{instrument.name}</strong>
                                        <span>{instrument.family} · {instrument.entityID}</span>
                                    </button>
                                {:else}
                                    <div class="search-hint">No matching Dorico instruments.</div>
                                {/each}
                            </div>
                        {/if}
                        <div class="add-footer">
                            <button class="primary" onclick={createKit}
                                disabled={!kitDraft.name.trim() || kitDraft.entityIds.length === 0}
                            >Create Kit · {kitDraft.entityIds.length} {kitDraft.entityIds.length === 1 ? "chair" : "chairs"}</button>
                        </div>
                    {:else if !selectedInstrument}
                        <label for="chair-search">Dorico instrument</label>
                        <input
                            id="chair-search"
                            class="search"
                            type="search"
                            bind:value={query}
                            placeholder="Type an instrument name, such as violin or horn"
                        />
                        <div class="search-results">
                            {#if !query.trim()}
                                <div class="search-hint">
                                    Start typing to search Dorico’s instrument catalog.
                                    {#if !kitTarget}
                                        <button class="custom-kit" onclick={() => startKit(null)}>Make a custom kit</button>
                                    {/if}
                                </div>
                            {:else if results.length === 0}
                                <div class="search-hint">No matching Dorico instruments.</div>
                            {:else}
                                {#each results.filter((instrument) => !kitTarget || !isKitInstrument(instrument)) as instrument (instrument.entityID)}
                                    <button class="instrument-choice" onclick={() => selectInstrument(instrument)}>
                                        <strong>{instrument.name}{#if isKitInstrument(instrument)}<em class="kit-badge">Kit · {instrument.kitInstruments.length} instruments</em>{/if}</strong>
                                        <span>{isKitInstrument(instrument)
                                            ? instrument.kitInstruments.map(instrumentName).join(", ")
                                            : `${instrument.family} · ${instrument.entityID}`}</span>
                                    </button>
                                {/each}
                            {/if}
                        </div>
                    {:else}
                        <button class="chosen-instrument" onclick={() => { selectedInstrument = null; chairName = ""; }}>
                            <span>Instrument</span>
                            <strong>{selectedInstrument.name}</strong>
                            <small>Change</small>
                        </button>
                        <fieldset>
                            <legend>Player type</legend>
                            <label><input type="radio" name="chair-role" value="section" checked={role === "section"} onchange={() => changeRole("section")} /> Section</label>
                            <label><input type="radio" name="chair-role" value="solo" checked={role === "solo"} onchange={() => changeRole("solo")} /> Solo</label>
                        </fieldset>
                        <label for="chair-name">Chair name</label>
                        <input id="chair-name" class="search" bind:value={chairName} />
                        <div class="add-footer">
                            <button class="primary" onclick={createChair} disabled={!chairName.trim()}>Create Chair</button>
                        </div>
                    {/if}
                </section>
            </div>
        {/if}
</dialog>

<style>
    header { flex-shrink: 0; flex-wrap: wrap; }
    .content { flex: 1; min-height: 0; }
    @media (max-width: 650px) { .header-actions { flex-wrap: wrap; } header { padding: 16px; } .content { padding: 16px; } }
    .panel { position:relative; margin:0; padding:0; width:100%; max-width:none; height:100vh; max-height:none; box-sizing:border-box; display:flex; flex-direction:column; border:0; border-radius:0; background:#0b1220; color:#e2e8f0; overflow:hidden; }
    header,.header-actions,.chairs-header,.chairs-title,.family-heading,.chair-row,.add-heading,.add-footer { display:flex; align-items:center; }
    header { justify-content:space-between; gap:24px; padding:20px 26px; border-bottom:1px solid #273449; background:#111c2e; }
    h2,h3,h4,p { margin:0; } h2 { font-size:1.45rem; color:#f8fafc; } h3 { font-size:1.05rem; color:#f1f5f9; } h4 { font-size:.9rem; text-transform:uppercase; letter-spacing:.08em; color:#94a3b8; }
    p { margin-top:4px; color:#94a3b8; font-size:.86rem; }
    .header-actions { gap:10px; }
    button,input { font:inherit; box-sizing:border-box; }
    button { min-height:36px; padding:7px 13px; border:1px solid #475569; border-radius:6px; background:#172337; color:#e2e8f0; cursor:pointer; }
    button:hover:not(:disabled) { border-color:#7dd3fc; background:#1e3048; } button:disabled { opacity:.42; cursor:default; }
    .install,.primary { background:#075985; border-color:#38bdf8; color:#f0f9ff; font-weight:650; }
    .install:disabled { background:#172337; border-color:#334155; color:#94a3b8; font-weight:500; opacity:.7; }
    .content { padding:20px 26px 36px; overflow-y:auto; }
    .dorico-card {
        margin-bottom:20px; border:1px solid #26364d; border-radius:10px; background:#0f1929; overflow:hidden;
    }
    .dorico-card.warn { border-color:rgba(251,191,36,.42); background:linear-gradient(180deg, rgba(251,191,36,.08), #0f1929 90px); }
    .dorico-card.info { border-color:rgba(96,165,250,.4); background:linear-gradient(180deg, rgba(96,165,250,.08), #0f1929 90px); }
    .dorico-card.ok { border-color:rgba(74,222,128,.28); background:linear-gradient(180deg, rgba(34,197,94,.06), #0f1929 80px); }
    .dorico-main { display:flex; align-items:center; justify-content:space-between; gap:18px; padding:14px 16px; flex-wrap:wrap; }
    .dorico-copy { flex:1; min-width:240px; }
    .dorico-title-row { display:flex; align-items:center; gap:9px; flex-wrap:wrap; }
    .dorico-title-row strong { font-size:.94rem; color:#f1f5f9; }
    .dorico-card.warn .dorico-title-row strong { color:#fde68a; }
    .dorico-card.info .dorico-title-row strong { color:#bfdbfe; }
    .dorico-card.ok .dorico-title-row strong { color:#dcfce7; }
    .dorico-detail { margin-top:5px; color:#cbd5e1; font-size:.82rem; line-height:1.45; }
    .status-badge {
        display:inline-block; padding:2px 8px; border-radius:10px; font-size:.72rem; font-weight:650;
        letter-spacing:.02em; white-space:nowrap;
    }
    .status-badge.ok { background:rgba(34,197,94,.16); color:#86efac; }
    .status-badge.info { background:rgba(96,165,250,.18); color:#93c5fd; }
    .status-badge.warn { background:rgba(251,191,36,.18); color:#fcd34d; }
    .status-badge.neutral { background:#1e293b; color:#cbd5e1; }
    .dorico-actions { display:flex; align-items:center; gap:9px; flex-wrap:wrap; flex-shrink:0; }
    .dorico-error {
        margin:0 16px 12px; padding:8px 11px; border:1px solid rgba(248,113,113,.4); border-radius:6px;
        background:rgba(248,113,113,.1); color:#fca5a5; font-size:.8rem;
    }
    .dorico-guide {
        display:flex; align-items:center; justify-content:space-between; gap:16px; flex-wrap:wrap;
        padding:12px 16px; border-top:1px solid #1e2d40; background:rgba(15,23,42,.55);
    }
    .dorico-guide.finish {
        display:flex; flex-direction:column; align-items:stretch; gap:8px;
        border-top:1px solid rgba(74,222,128,.28); background:rgba(34,197,94,.07);
    }
    .guide-head { display:flex; align-items:center; justify-content:space-between; gap:12px; }
    .guide-head strong { font-size:.88rem; color:#dcfce7; }
    .guide-copy-col { flex:1; min-width:240px; }
    .guide-copy-col strong { font-size:.86rem; color:#e2e8f0; }
    .guide-copy { margin-top:3px; color:#cbd5e1; font-size:.8rem; line-height:1.45; }
    .guide-copy strong, .guide-steps strong { color:#f8fafc; font-weight:600; }
    .guide-steps { margin:2px 0 0; padding-left:20px; display:flex; flex-direction:column; gap:5px; color:#cbd5e1; font-size:.8rem; line-height:1.45; }
    .guide-controls { display:flex; align-items:center; gap:9px; flex-wrap:wrap; flex-shrink:0; }
    .branch-select {
        min-height:36px; padding:6px 10px; border:1px solid #3b4b61; border-radius:6px;
        background:#0b1422; color:#e2e8f0; font:inherit; font-size:.82rem;
    }
    .branch-select:focus { outline:2px solid rgba(56,189,248,.45); border-color:#38bdf8; }
    .guide-error { margin-top:6px; color:#fca5a5; font-size:.78rem; }
    .chairs-header { justify-content:space-between; gap:12px; margin-bottom:12px; }
    .chairs-title { gap:9px; }
    .count-pill {
        min-width:24px; padding:2px 8px; border-radius:12px; background:#1e293b; text-align:center;
        color:#cbd5e1; font-size:.78rem; font-variant-numeric:tabular-nums;
    }
    .message { margin-bottom:16px; padding:10px 13px; border:1px solid rgba(34,197,94,.35); border-radius:6px; background:rgba(34,197,94,.1); color:#86efac; font-size:.84rem; }
    .message.error { border-color:rgba(248,113,113,.4); background:rgba(248,113,113,.1); color:#fca5a5; }
    .empty { min-height:220px; display:flex; flex-direction:column; align-items:center; justify-content:center; gap:8px; border:1px dashed #334155; border-radius:10px; color:#cbd5e1; text-align:center; }
    .empty span { max-width:520px; color:#94a3b8; }
    .groups { display:flex; flex-direction:column; gap:18px; }
    .family-group { border:1px solid #26364d; border-radius:10px; overflow:hidden; background:#0f1929; }
    .family-heading { justify-content:space-between; padding:11px 15px; background:#111c2e; border-bottom:1px solid #26364d; }
    .family-heading span { min-width:25px; padding:2px 7px; border-radius:12px; background:#1e293b; text-align:center; color:#cbd5e1; font-size:.76rem; }
    .chair-list { display:flex; flex-direction:column; }
    .chair-row { gap:16px; min-height:72px; padding:12px 14px; border-bottom:1px solid #1e2d40; }
    .chair-row:last-child { border-bottom:0; }
    .chair-name { width:240px; height:42px; padding:9px 11px; border:1px solid #3b4b61; border-radius:6px; background:#0b1422; color:#f8fafc; font-weight:650; }
    .chair-name:focus,.search:focus { outline:2px solid rgba(56,189,248,.45); border-color:#38bdf8; }
    .identity { flex:1; min-width:180px; display:flex; flex-direction:column; gap:4px; }
    .identity span,.midi span { color:#94a3b8; font-size:.76rem; }
    .role-row { display:flex; align-items:center; gap:8px; }
    .chair-role { min-height:30px; padding:4px 26px 4px 8px; border:1px solid #3b4b61; border-radius:5px; background:#0b1422; color:#cbd5e1; font:inherit; font-size:.76rem; }
    .chair-role:focus { outline:2px solid rgba(56,189,248,.45); border-color:#38bdf8; }
    /* Fixed width, so a short or missing status doesn't shift the column. */
    .midi { width:260px; flex-shrink:0; display:flex; flex-direction:column; gap:4px; font-variant-numeric:tabular-nums; }
    .midi strong { font-size:.88rem; }
    .midi .bridge { max-width:260px; line-height:1.35; }
    .midi .bridge.idle { color:#94a3b8; }
    .midi .bridge.ok { color:#86efac; }
    .midi .bridge.info { color:#93c5fd; }
    .midi .bridge.warn { color:#fbbf24; }
    .midi .bridge.error { color:#fca5a5; }
    .delete { min-width:116px; } .delete.confirm { border-color:#f87171; background:#7f1d1d; color:#fee2e2; }
    .add-backdrop { position:absolute; inset:0; z-index:2; display:flex; align-items:center; justify-content:center; padding:40px; background:rgba(2,6,23,.82); }
    .add-dialog { width:min(680px, 100%); max-height:calc(100% - 40px); display:flex; flex-direction:column; padding:24px; border:1px solid #3b4b61; border-radius:12px; background:#111c2e; box-shadow:0 24px 60px rgba(0,0,0,.5); }
    .add-heading { justify-content:space-between; margin-bottom:20px; }
    .add-dialog > label { margin:14px 0 7px; color:#cbd5e1; font-size:.82rem; font-weight:650; }
    .search { width:100%; min-height:46px; padding:10px 12px; border:1px solid #475569; border-radius:6px; background:#09121f; color:#f8fafc; }
    .search-results { height:360px; flex:0 1 auto; min-height:120px; margin-top:10px; overflow-y:auto; border:1px solid #26364d; border-radius:7px; background:#09121f; }
    .search-hint { padding:24px; color:#64748b; text-align:center; }
    .instrument-choice { width:100%; min-height:58px; display:flex; flex-direction:column; align-items:flex-start; gap:3px; border:0; border-bottom:1px solid #1e293b; border-radius:0; background:transparent; text-align:left; }
    .instrument-choice span { max-width:100%; overflow:hidden; text-overflow:ellipsis; white-space:nowrap; color:#94a3b8; font-size:.76rem; }
    .chosen-instrument { display:grid; grid-template-columns:100px 1fr auto; align-items:center; min-height:58px; text-align:left; }
    .chosen-instrument span,.chosen-instrument small { color:#94a3b8; }
    fieldset { display:flex; gap:24px; margin:18px 0 2px; padding:14px 16px; border:1px solid #334155; border-radius:7px; }
    legend { padding:0 5px; color:#cbd5e1; font-size:.82rem; font-weight:650; } fieldset label { display:flex; align-items:center; gap:7px; }
    .add-footer { justify-content:flex-end; margin-top:20px; }
    .kit { border-bottom:1px solid #1e2d40; background:#0d1626; }
    .kit:last-child { border-bottom:0; }
    .kit-heading { display:flex; align-items:center; gap:12px; padding:10px 14px; border-bottom:1px solid #1e2d40; background:#101d31; }
    .kit-name { width:240px; height:36px; padding:7px 10px; border:1px solid #3b4b61; border-radius:6px; background:#0b1422; color:#f8fafc; font-weight:700; }
    .kit-name:focus { outline:2px solid rgba(56,189,248,.45); border-color:#38bdf8; }
    .kit-summary { flex:1; color:#94a3b8; font-size:.8rem; }
    .chair-row.in-kit { padding-left:34px; border-bottom-color:#18263a; }
    .kit .chair-row.in-kit:last-child { border-bottom:0; }
    .kit-badge { margin-left:8px; padding:1px 7px; border-radius:10px; background:rgba(56,189,248,.15); color:#7dd3fc; font-size:.72rem; font-style:normal; font-weight:600; }
    .custom-kit { display:block; margin:14px auto 0; }
    .kit-draft { display:flex; flex-direction:column; max-height:260px; margin-top:12px; overflow-y:auto; border:1px solid #26364d; border-radius:7px; background:#09121f; }
    .kit-draft-row { display:grid; grid-template-columns:minmax(0, 1fr) minmax(0, 1.2fr) auto; align-items:center; gap:10px; padding:6px 10px; border-bottom:1px solid #1e293b; }
    .kit-draft-row:last-child { border-bottom:0; }
    .kit-draft-row span { overflow:hidden; text-overflow:ellipsis; white-space:nowrap; color:#94a3b8; font-size:.74rem; }
    .kit-draft-row button { min-height:30px; padding:4px 10px; font-size:.78rem; }
    .kit-search-results { height:auto; max-height:200px; }
    @media (max-width:800px) { .panel { width:100%; } header { align-items:flex-start; } .header-actions { flex-wrap:wrap; } .dorico-copy { min-width:0; } .chair-row { align-items:stretch; flex-direction:column; } .chair-name,.midi { width:100%; } .midi .bridge { max-width:none; } }
</style>
