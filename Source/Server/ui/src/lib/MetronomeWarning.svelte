<script>
    import { onMount } from "svelte";
    import { dispatchCpp, onFromCpp } from "./ipc.js";
    import { EMPTY_METRONOME_STATUS, parseMetronomeStatus, shouldWarnNoMetronome } from "./metronomeStatus.js";

    let state = $state({ ...EMPTY_METRONOME_STATUS });
    let open = $state(false);
    let root = $state(null);
    let trigger = $state(null);

    let visible = $derived(shouldWarnNoMetronome(state));

    const unsubscribe = onFromCpp("setMetronomeStatus", (data) => {
        state = parseMetronomeStatus(data);
        if (!shouldWarnNoMetronome(state)) open = false;
    });

    onMount(() => unsubscribe);

    function close() {
        open = false;
    }

    function dismiss() {
        open = false;
        state = { ...state, dismissed: true };
        dispatchCpp("dismissMetronomeWarning");
    }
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
    <div class="metronome-warning" bind:this={root}>
        <button
            bind:this={trigger}
            type="button"
            class="pill"
            aria-expanded={open}
            aria-haspopup="dialog"
            title="Fiddle has not received metronome beats during Dorico playback. Click for setup steps."
            onclick={() => { open = !open; }}
        >
            <span class="dot" aria-hidden="true"></span>
            No metronome
            <span class="caret" aria-hidden="true">▾</span>
        </button>

        {#if open}
            <div class="popover" role="dialog" aria-label="No metronome beats from Dorico">
                <div class="popover-head">
                    <h3>No metronome beats from Dorico</h3>
                    <button type="button" class="close-btn" aria-label="Close" onclick={close}>×</button>
                </div>
                <p class="summary">
                    Dorico played back without sending click beats to Fiddle on
                    <strong>Port 1, Channel 1</strong>. Beat stress, Lua MIDI FX
                    (<code>note.beat</code>), and automatic tempo and barline tracking
                    rely on Dorico’s metronome click.
                </p>
                <ol class="steps">
                    <li>
                        In Dorico <strong>Play</strong> mode, open <strong>Set Click Routing</strong>
                        on the <strong>Tempo</strong> track and route it to
                        <strong>Fiddle, Port 1, Channel 1</strong>.
                    </li>
                    <li>
                        Turn <strong>on</strong> the metronome click button in Play mode’s toolbar
                        (routing alone sends no beats).
                    </li>
                </ol>
                <p class="tip">
                    Fiddle’s playback template can’t set Dorico’s click routing automatically.
                    Save a Dorico project template with both enabled so new projects start ready.
                </p>
                <div class="footer">
                    <span class="auto-clear">Clears automatically once beats arrive.</span>
                    <button type="button" class="dismiss-btn" onclick={dismiss}>Dismiss</button>
                </div>
            </div>
        {/if}
    </div>
{/if}

<style>
    .metronome-warning {
        position: relative;
        flex-shrink: 0;
    }

    .pill {
        height: 30px;
        padding: 4px 10px;
        display: inline-flex;
        align-items: center;
        gap: 6px;
        border: 1px solid rgba(245, 158, 11, 0.55);
        border-radius: 5px;
        background: rgba(245, 158, 11, 0.14);
        color: #fcd34d;
        font: inherit;
        font-size: 0.75rem;
        font-weight: 600;
        cursor: pointer;
        white-space: nowrap;
    }

    .pill:hover,
    .pill[aria-expanded="true"] {
        background: rgba(245, 158, 11, 0.22);
        border-color: rgba(251, 191, 36, 0.8);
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
        flex-shrink: 0;
    }

    .caret {
        color: #fbbf24;
        font-size: 0.7rem;
    }

    .popover {
        position: absolute;
        right: 0;
        top: calc(100% + 6px);
        z-index: 35;
        width: 350px;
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
        font-size: 0.84rem;
        font-weight: 650;
        color: #fef3c7;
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
    .tip {
        margin: 0;
    }

    .summary strong,
    .steps strong {
        color: #f1f5f9;
        font-weight: 600;
    }

    .summary code {
        font-family: ui-monospace, SFMono-Regular, Menlo, monospace;
        font-size: 0.72rem;
        padding: 1px 4px;
        border-radius: 3px;
        background: rgba(148, 163, 184, 0.16);
        color: #e2e8f0;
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

    .footer {
        display: flex;
        align-items: center;
        justify-content: space-between;
        gap: 10px;
        padding-top: 2px;
    }

    .auto-clear {
        font-size: 0.7rem;
        color: #94a3b8;
    }

    .dismiss-btn {
        padding: 4px 10px;
        border: 1px solid #475569;
        border-radius: 5px;
        background: #1e293b;
        color: #e2e8f0;
        font: inherit;
        font-size: 0.72rem;
        font-weight: 600;
        cursor: pointer;
    }

    .dismiss-btn:hover {
        background: #334155;
        border-color: #64748b;
    }
</style>
