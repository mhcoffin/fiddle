<script>
  import { dispatchCpp } from "./ipc.js";
  let { bridgeState } = $props();
  let sections = $derived(bridgeState.sections || []);
  let outdated = $derived(sections.filter((s) => s.updateAvailable));
  let pinnedCount = $derived(sections.filter((s) => s.hash).length);
  const useBuiltIn = (key) => dispatchCpp("useBuiltInBridgeMaps", ...(key ? [key] : []));
  const doc = (hash) => (bridgeState.documents || []).find((d) => d.hash === hash);
  const handleToggle = (event) => {
    if (event.currentTarget.open) dispatchCpp("requestBridgeMaps");
  };
</script>

<details class="bridges" aria-label="Bridge maps" ontoggle={handleToggle}>
  <summary>
    <span class="summary-label">Bridge maps</span>
    {#if outdated.length > 0}
      <span class="summary-pill update">{outdated.length} {outdated.length === 1 ? "update" : "updates"} available</span>
    {:else if pinnedCount > 0}
      <span class="summary-meta">{pinnedCount} {pinnedCount === 1 ? "section" : "sections"}</span>
    {:else}
      <span class="summary-meta">Assigned on install</span>
    {/if}
  </summary>
  <div class="drawer-body">
    <p class="intro">Bridge maps translate Dorico’s articulations and dynamics for each orchestral, fretted and keyboard section. Other instruments use the universal Fiddle map.</p>
    <table aria-label="Section maps">
      <tbody>
        {#each sections as section (section.key)}
          {@const current = section.hash ? doc(section.hash) : null}
          <tr>
            <td class="section-name">{section.label}</td>
            {#if section.hash}
              <td class="map-info">
                <div class="map-line">
                  <span class="map-title">{current?.name || "Bridge map"}</span>
                  {#if current?.revision}<span class="rev-pill">r{current.revision}</span>{/if}
                </div>
                {#if section.pinsPlayback === false}
                  <div class="sub warn">Uses Dorico’s playback options</div>
                {/if}
                {#if section.updateAvailable}
                  <div class="sub update">Update available: revision {section.builtInRevision}</div>
                {:else if section.builtInOlder}
                  <div class="sub">Newer than this Fiddle build (built-in r{section.builtInRevision})</div>
                {/if}
              </td>
              <td class="actions">
                {#if section.updateAvailable}
                  <button
                    class="update-btn"
                    disabled={bridgeState.busy}
                    title={bridgeState.busy ? "Stop playback before updating bridge maps" : `Update ${section.label.toLowerCase()} to built-in revision ${section.builtInRevision}`}
                    onclick={() => useBuiltIn(section.key)}
                  >Update to r{section.builtInRevision}</button>
                {/if}
                <button
                  class="subtle"
                  title="Export this section’s Dorico expression map (.doricolib)"
                  onclick={() => dispatchCpp("exportBridgeMap", section.hash)}
                >Export…</button>
              </td>
            {:else if section.updateAvailable}
              <td class="map-info">
                <div class="sub update">New built-in map available: revision {section.builtInRevision}</div>
              </td>
              <td class="actions">
                <button
                  class="update-btn"
                  disabled={bridgeState.busy}
                  title={bridgeState.busy ? "Stop playback before updating bridge maps" : `Use built-in ${section.label.toLowerCase()} map (revision ${section.builtInRevision})`}
                  onclick={() => useBuiltIn(section.key)}
                >Use r{section.builtInRevision}</button>
              </td>
            {:else}
              <td class="map-info muted" colspan="2">Assigned when the playback template is installed</td>
            {/if}
          </tr>
        {/each}
      </tbody>
    </table>
  </div>
</details>

<style>
  .bridges { border-top: 1px solid rgba(148, 163, 184, .16); color: #dbe5f4; }
  summary {
    display: flex; align-items: center; justify-content: space-between; gap: 12px;
    padding: 9px 16px; cursor: pointer; font-size: .82rem; font-weight: 600; color: #cbd5e1;
    list-style: none; user-select: none;
  }
  summary::-webkit-details-marker { display: none; }
  summary:hover { background: rgba(148, 163, 184, .06); color: #f1f5f9; }
  .summary-label::before {
    content: "▸"; display: inline-block; width: 14px; color: #64748b; transition: transform .12s ease;
  }
  .bridges[open] .summary-label::before { transform: rotate(90deg); }
  .summary-meta { color: #94a3b8; font-weight: 500; font-size: .76rem; }
  .summary-pill { padding: 2px 8px; border-radius: 10px; font-size: .72rem; font-weight: 600; }
  .summary-pill.update { background: rgba(56, 189, 248, .15); color: #7dd3fc; }
  .drawer-body { padding: 4px 16px 14px; }
  .intro { margin: 0 0 10px; color: #94a3b8; line-height: 1.45; font-size: .78rem; }
  table { width: 100%; border-collapse: collapse; font-size: .8rem; table-layout: fixed; }
  td { padding: 7px 8px; border-top: 1px solid #1e2d40; vertical-align: middle; }
  tr:first-child td { border-top: 0; }
  .section-name { width: 170px; font-weight: 600; color: #e2e8f0; }
  .map-info { color: #cbd5e1; word-break: break-word; }
  .map-info.muted { color: #64748b; font-style: italic; }
  .map-line { display: flex; align-items: center; gap: 7px; flex-wrap: wrap; }
  .map-title { color: #cbd5e1; }
  .rev-pill {
    padding: 1px 6px; border-radius: 9px; background: #1e293b; color: #94a3b8;
    font-size: .72rem; font-weight: 600; font-variant-numeric: tabular-nums;
  }
  .sub { margin-top: 2px; font-size: .74rem; color: #94a3b8; }
  .sub.warn { color: #fbbf24; }
  .sub.update { color: #7dd3fc; }
  .actions { width: 200px; text-align: right; white-space: nowrap; }
  .actions button { margin-left: 6px; }
  button {
    font: inherit; font-size: .76rem; color: #e2e8f0; background: #172337;
    border: 1px solid #475569; border-radius: 5px; padding: 4px 9px; min-height: 28px; cursor: pointer;
  }
  button:hover:not(:disabled) { border-color: #7dd3fc; background: #1e3048; }
  button:disabled { opacity: .4; cursor: default; }
  .update-btn { background: #075985; border-color: #38bdf8; color: #f0f9ff; font-weight: 600; }
  .subtle { background: transparent; border-color: #334155; color: #94a3b8; }
  .subtle:hover:not(:disabled) { color: #e2e8f0; }
  :focus-visible { outline: 2px solid #7dd3fc; outline-offset: 2px; }
  @media (max-width: 650px) {
    table, tbody, tr, td { display: block; width: auto; }
    tr { padding: 8px 0; border-top: 1px solid #1e2d40; }
    tr:first-child { border-top: 0; }
    td { border-top: 0; padding: 2px 0; }
    .actions { text-align: left; margin-top: 6px; white-space: normal; }
    .actions button { margin-left: 0; margin-right: 6px; }
  }
</style>
