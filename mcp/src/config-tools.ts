// Configuration tools: Lua MIDI FX scripts, project settings, per-layer
// overrides, library activation, group buses, sends and audio inserts
// (docs/mcp-control.md). Arguments are snake_case here and camelCase on the
// wire to Fiddle.
import type { McpServer } from '@modelcontextprotocol/server';
import * as z from 'zod/v4';

import { callFiddleTool } from './tool-results.js';

const readOnly = {
  readOnlyHint: true, destructiveHint: false, idempotentHint: true,
  openWorldHint: false
};
const additive = {
  readOnlyHint: false, destructiveHint: false, idempotentHint: false,
  openWorldHint: false
};
const settable = {
  readOnlyHint: false, destructiveHint: false, idempotentHint: true,
  openWorldHint: false
};
const destructive = {
  readOnlyHint: false, destructiveHint: true, idempotentHint: false,
  openWorldHint: false
};

/** Drop undefined values so Fiddle sees only the fields the agent gave. */
function defined(values: Record<string, unknown>): Record<string, unknown> {
  return Object.fromEntries(
    Object.entries(values).filter(([, value]) => value !== undefined));
}

/** A mapped nested object, or undefined when none of its fields were given. */
function nonEmpty(values: Record<string, unknown>): Record<string, unknown> | undefined {
  const kept = defined(values);
  return Object.keys(kept).length > 0 ? kept : undefined;
}

const durationPercent = z.number().int().min(1).max(200);
const articulationDelta = z.number().min(0).max(6);
const beatStressDelta = z.number().min(-6).max(6);

const durationPercents = z.object({
  note: durationPercent.optional(),
  staccato: durationPercent.optional(),
  staccatissimo: durationPercent.optional(),
  legato: durationPercent.optional(),
  tenuto: durationPercent.optional(),
  marcato: durationPercent.optional()
});

const doricoDynamics = z.object({
  midpoint: z.number().min(0.01).max(0.99).optional(),
  lower_power: z.number().min(0.1).max(8.0).optional(),
  upper_power: z.number().min(0.1).max(8.0).optional(),
  min_level: z.number().int().min(-12).max(0).optional(),
  max_level: z.number().int().min(0).max(12).optional(),
  accent: articulationDelta.optional(),
  marcato: articulationDelta.optional(),
  tenuto: articulationDelta.optional(),
  ghost: articulationDelta.optional(),
  primary_beat_stress: beatStressDelta.optional(),
  beat_stress: beatStressDelta.optional(),
  unpitched_primary_beat_stress: beatStressDelta.optional(),
  unpitched_beat_stress: beatStressDelta.optional()
});

type DurationPercents = z.infer<typeof durationPercents>;
type DoricoDynamics = z.infer<typeof doricoDynamics>;

function mapDurationPercents(value: DurationPercents | undefined) {
  return value ? nonEmpty(value) : undefined;
}

function mapDoricoDynamics(value: DoricoDynamics | undefined) {
  return value ? nonEmpty({
    midpoint: value.midpoint,
    lowerPower: value.lower_power,
    upperPower: value.upper_power,
    minLevel: value.min_level,
    maxLevel: value.max_level,
    accent: value.accent,
    marcato: value.marcato,
    tenuto: value.tenuto,
    ghost: value.ghost,
    primaryBeatStress: value.primary_beat_stress,
    beatStress: value.beat_stress,
    unpitchedPrimaryBeatStress: value.unpitched_primary_beat_stress,
    unpitchedBeatStress: value.unpitched_beat_stress
  }) : undefined;
}

const insertTarget = z.enum(['layer', 'bus', 'master']);
const insertPosition = z.enum(['pre', 'post']);
const targetIdDescription =
  'Layer ID, or for bus a group bus ID, chair bus ID or chair ID; omit for master';

/** target_id is required for a layer or bus and must be omitted for master. */
function targetIdMatchesType(value: { target_type: string; target_id?: string }): boolean {
  return value.target_type === 'master'
    ? value.target_id === undefined
    : value.target_id !== undefined;
}
const targetIdMessage = 'Give target_id for a layer or bus target, and omit it for master';
const masterPositionMessage = 'position applies only to layer and bus inserts';

export function registerConfigTools(server: McpServer): void {
  // ── Lua MIDI FX ("Fiddles") ────────────────────────────────────────────

  server.registerTool('fiddle_list_lua_scripts', {
    title: 'List Lua MIDI FX scripts',
    description: 'List available Lua MIDI FX scripts ("Fiddles") in Fiddle\'s catalog, with metadata and declared parameters.',
    inputSchema: z.object({
      query: z.string().optional().describe('Words to match in the script name or description')
    }),
    annotations: readOnly
  }, async ({ query }) =>
    callFiddleTool('lua.list', defined({ query })));

  server.registerTool('fiddle_add_lua_script', {
    title: 'Add Lua MIDI FX script',
    description: 'Add a Lua MIDI FX script to a layer (by file path, filename, or display name from fiddle_list_lua_scripts). Recorded in project Undo.',
    inputSchema: z.object({
      layer_id: z.string().min(1).describe('Stable layer ID from fiddle_get_mixer'),
      script: z.string().min(1).describe('File path, filename, or display name from fiddle_list_lua_scripts')
    }),
    annotations: additive
  }, async ({ layer_id, script }) =>
    callFiddleTool('lua.add', { layerId: layer_id, script }));

  server.registerTool('fiddle_remove_lua_script', {
    title: 'Remove Lua MIDI FX script',
    description: 'Remove a Lua MIDI FX script from a layer by 0-based index (from fiddle_get_mixer luaProcessors). Recorded in project Undo.',
    inputSchema: z.object({
      layer_id: z.string().min(1),
      index: z.number().int().min(0).describe('0-based index in the layer\'s luaProcessors')
    }),
    annotations: destructive
  }, async ({ layer_id, index }) =>
    callFiddleTool('lua.remove', { layerId: layer_id, index }));

  server.registerTool('fiddle_set_lua_script', {
    title: 'Configure Lua MIDI FX script',
    description: 'Enable/bypass a layer\'s Lua MIDI FX script, reset its parameters to defaults, and/or set named parameter values in one project Undo step.',
    inputSchema: z.object({
      layer_id: z.string().min(1),
      index: z.number().int().min(0).describe('0-based index in the layer\'s luaProcessors'),
      enabled: z.boolean().optional().describe('false bypasses the script'),
      reset_params: z.boolean().optional()
        .describe('Reset every parameter to its default before applying params'),
      params: z.record(z.string(), z.union([z.boolean(), z.number(), z.string()])).optional()
        .describe('Parameter name -> value, as declared in fiddle_list_lua_scripts')
    }).refine(value => value.enabled !== undefined || value.reset_params === true
                || (value.params !== undefined && Object.keys(value.params).length > 0),
              'Provide enabled, reset_params: true, or at least one param'),
    annotations: settable
  }, async ({ layer_id, index, enabled, reset_params, params }) =>
    callFiddleTool('lua.configure', defined({
      layerId: layer_id, index, enabled, resetParams: reset_params, params
    })));

  server.registerTool('fiddle_reload_lua_script', {
    title: 'Use new Lua script file',
    description: 'Switch layers running an older saved copy of a Lua script to the current file on disk ("Use new file"). Recorded in project Undo.',
    inputSchema: z.object({
      file_name: z.string().min(1).describe('Script filename, such as "Humanize.lua"')
    }),
    annotations: settable
  }, async ({ file_name }) =>
    callFiddleTool('lua.useFile', { fileName: file_name }));

  // ── Project settings ───────────────────────────────────────────────────

  server.registerTool('fiddle_get_project_settings', {
    title: 'Get project settings',
    description: 'Get project playback settings: playbackDelayMs, doricoDurationPercents, doricoSwitchLeadTicks, doricoDynamics (curve, articulation deltas, pitched/unpitched beat stress), lockedChairIds, plus read-only effectivePlaybackDelayMs and renderWorkers.',
    annotations: readOnly
  }, async () => callFiddleTool('settings.get'));

  server.registerTool('fiddle_update_project_settings', {
    title: 'Update project settings',
    description: 'Change project playback settings in one project Undo step: playback delay (ms), Dorico duration percents per articulation, keyswitch lead (ticks), and the Dorico dynamics curve, articulation offsets and beat stress (in Dorico dynamic levels, where p = -1 and f = +1). Omitted fields keep their values.',
    inputSchema: z.object({
      playback_delay_ms: z.number().int().min(0).max(5000).optional(),
      dorico_duration_percents: durationPercents.optional()
        .describe('Played length as a percent of written length, per articulation'),
      dorico_switch_lead_ticks: z.number().int().min(0).max(1920).optional()
        .describe('How far ahead of a note keyswitches are sent, in ticks (480 per quarter)'),
      dorico_dynamics: doricoDynamics.optional()
        .describe('Dynamics curve (midpoint, lower/upper power, min/max level) and articulation/beat-stress offsets in Dorico dynamic levels (p = -1, f = +1)')
    }).refine(value => value.playback_delay_ms !== undefined
                || value.dorico_switch_lead_ticks !== undefined
                || mapDurationPercents(value.dorico_duration_percents) !== undefined
                || mapDoricoDynamics(value.dorico_dynamics) !== undefined,
              'Provide at least one setting'),
    annotations: settable
  }, async ({ playback_delay_ms, dorico_duration_percents, dorico_switch_lead_ticks, dorico_dynamics }) =>
    callFiddleTool('settings.update', defined({
      playbackDelayMs: playback_delay_ms,
      doricoDurationPercents: mapDurationPercents(dorico_duration_percents),
      doricoSwitchLeadTicks: dorico_switch_lead_ticks,
      doricoDynamics: mapDoricoDynamics(dorico_dynamics)
    })));

  // ── Per-layer overrides and library activation ─────────────────────────

  server.registerTool('fiddle_configure_layer', {
    title: 'Configure layer',
    description: 'Override per-layer playback settings in one project Undo step: expression map ("" clears), percussion map ("" clears; keeps kit-linked layers synced), percussion play-as ("" resets to automatic), plug-in MIDI channel (0 = Dorico channel, 1-16 = fixed), built-in VST3 program index, or stereo balance (-1..1).',
    inputSchema: z.object({
      layer_id: z.string().min(1),
      expression_map_id: z.string().optional()
        .describe('Map ID from fiddle_list_maps; "" clears'),
      percussion_map_id: z.string().optional()
        .describe('Percussion map ID from fiddle_list_maps; "" clears'),
      percussion_play_as: z.string().optional()
        .describe('Percussion map instrument this layer plays as; "" for automatic'),
      plugin_midi_channel: z.number().int().min(0).max(16).optional()
        .describe('0 = the Dorico channel; 1-16 = a fixed channel'),
      program_index: z.number().int().min(0).optional()
        .describe('Built-in VST3 program index (see fiddle_get_mixer numPrograms / programNames)'),
      balance: z.number().min(-1).max(1).optional()
    }).refine(value => value.expression_map_id !== undefined
                || value.percussion_map_id !== undefined
                || value.percussion_play_as !== undefined
                || value.plugin_midi_channel !== undefined
                || value.program_index !== undefined
                || value.balance !== undefined,
              'Provide at least one setting to change'),
    annotations: settable
  }, async ({ layer_id, expression_map_id, percussion_map_id, percussion_play_as,
              plugin_midi_channel, program_index, balance }) =>
    callFiddleTool('layers.configure', defined({
      layerId: layer_id,
      expressionMapId: expression_map_id,
      percussionMapId: percussion_map_id,
      percussionPlayAs: percussion_play_as,
      pluginMidiChannel: plugin_midi_channel,
      programIndex: program_index,
      balance
    })));

  server.registerTool('fiddle_set_library_active', {
    title: 'Activate or deactivate library',
    description: 'Activate or deactivate every layer belonging to a sample library (by library name from fiddle_get_mixer). Recorded in project Undo.',
    inputSchema: z.object({
      library: z.string().min(1).describe('Library name from fiddle_get_mixer'),
      active: z.boolean()
    }),
    annotations: settable
  }, async ({ library, active }) =>
    callFiddleTool('library.setActive', { library, active }));

  // ── Group buses and chair outputs ──────────────────────────────────────

  server.registerTool('fiddle_create_group_bus', {
    title: 'Create group bus',
    description: 'Create a named audio group bus and optionally route chairs (by chair ID, chair bus ID, or layer ID) to it. Recorded in project Undo.',
    inputSchema: z.object({
      name: z.string().min(1),
      chair_ids: z.array(z.string().min(1)).max(128).optional()
        .describe('Chairs to route to the new bus (chair ID, chair bus ID, or layer ID)')
    }),
    annotations: additive
  }, async ({ name, chair_ids }) =>
    callFiddleTool('buses.create', defined({ name, chairIds: chair_ids })));

  server.registerTool('fiddle_update_group_bus', {
    title: 'Update bus',
    description: 'Update a group bus (name, gain_db, balance, muted, soloed, bank index) or a chair bus (gain_db, balance, muted, soloed; accepts chairBusId or chairId). Recorded in project Undo.',
    inputSchema: z.object({
      bus_id: z.string().min(1).describe('Group bus ID, chair bus ID, or chair ID'),
      name: z.string().min(1).optional().describe('Group buses only'),
      gain_db: z.number().min(-120).max(12).optional()
        .describe('Gain in dB (-120..12 for group buses; -120..6 for chair buses)'),
      balance: z.number().min(-1).max(1).optional(),
      muted: z.boolean().optional(),
      soloed: z.boolean().optional(),
      index: z.number().int().min(0).optional()
        .describe('New position in the group bus bank (group buses only)')
    }).refine(value => value.name !== undefined || value.gain_db !== undefined
                || value.balance !== undefined || value.muted !== undefined
                || value.soloed !== undefined || value.index !== undefined,
              'Provide at least one field to change'),
    annotations: settable
  }, async ({ bus_id, name, gain_db, balance, muted, soloed, index }) =>
    callFiddleTool('buses.update', defined({
      busId: bus_id, name, gainDb: gain_db, balance, muted, soloed, index
    })));

  server.registerTool('fiddle_delete_group_bus', {
    title: 'Delete group bus',
    description: 'Delete an audio group bus (chairs routed to it return to Master and sends to it are removed). Recorded in project Undo.',
    inputSchema: z.object({ bus_id: z.string().min(1) }),
    annotations: destructive
  }, async ({ bus_id }) =>
    callFiddleTool('buses.delete', { busId: bus_id }));

  server.registerTool('fiddle_set_chair_output', {
    title: 'Set chair output',
    description: 'Route one or more chairs (by chair ID, chair bus ID, or layer ID) directly to an audio group bus, or "" for Master. Recorded in project Undo.',
    inputSchema: z.object({
      chair_ids: z.array(z.string().min(1)).min(1).max(128),
      bus_id: z.string().describe('Group bus ID, or "" for Master')
    }),
    annotations: settable
  }, async ({ chair_ids, bus_id }) =>
    callFiddleTool('chairs.setOutput', { chairIds: chair_ids, busId: bus_id }));

  // ── Sends ──────────────────────────────────────────────────────────────

  server.registerTool('fiddle_add_chair_send', {
    title: 'Add chair send',
    description: 'Add an audio send from a chair (accepts chair ID, chair bus ID, or layer ID) to a group bus. Defaults: -12 dB, enabled, post-fader. Recorded in project Undo.',
    inputSchema: z.object({
      chair_id: z.string().min(1),
      bus_id: z.string().min(1).describe('Destination group bus ID'),
      gain_db: z.number().min(-120).max(12).optional(),
      enabled: z.boolean().optional(),
      pre_fader: z.boolean().optional(),
      show_on_strip: z.boolean().optional()
    }),
    annotations: additive
  }, async ({ chair_id, bus_id, gain_db, enabled, pre_fader, show_on_strip }) =>
    callFiddleTool('sends.add', defined({
      chairId: chair_id, busId: bus_id, gainDb: gain_db, enabled,
      preFader: pre_fader, showOnStrip: show_on_strip
    })));

  server.registerTool('fiddle_update_chair_send', {
    title: 'Update chair send',
    description: 'Update a chair send\'s destination bus, gain_db, enabled, pre_fader, or show_on_strip in one project Undo step.',
    inputSchema: z.object({
      chair_id: z.string().min(1),
      send_id: z.string().min(1).describe('Send ID from fiddle_get_mixer chairBuses'),
      bus_id: z.string().min(1).optional().describe('New destination group bus ID'),
      gain_db: z.number().min(-120).max(12).optional(),
      enabled: z.boolean().optional(),
      pre_fader: z.boolean().optional(),
      show_on_strip: z.boolean().optional()
    }).refine(value => value.bus_id !== undefined || value.gain_db !== undefined
                || value.enabled !== undefined || value.pre_fader !== undefined
                || value.show_on_strip !== undefined,
              'Provide at least one field to change'),
    annotations: settable
  }, async ({ chair_id, send_id, bus_id, gain_db, enabled, pre_fader, show_on_strip }) =>
    callFiddleTool('sends.update', defined({
      chairId: chair_id, sendId: send_id, busId: bus_id, gainDb: gain_db,
      enabled, preFader: pre_fader, showOnStrip: show_on_strip
    })));

  server.registerTool('fiddle_remove_chair_send', {
    title: 'Remove chair send',
    description: 'Remove an audio send from a chair. Recorded in project Undo.',
    inputSchema: z.object({
      chair_id: z.string().min(1),
      send_id: z.string().min(1)
    }),
    annotations: destructive
  }, async ({ chair_id, send_id }) =>
    callFiddleTool('sends.remove', { chairId: chair_id, sendId: send_id }));

  // ── Audio inserts ──────────────────────────────────────────────────────

  server.registerTool('fiddle_add_insert', {
    title: 'Add audio insert',
    description: 'Add an audio effect VST3 insert (by effect plugin_uid from fiddle_list_plugins) to a layer, bus (group bus ID, chair bus ID, or chair ID), or master. position is "pre" (default) or "post" for layer/bus. Recorded in project Undo.',
    inputSchema: z.object({
      target_type: insertTarget,
      target_id: z.string().min(1).optional().describe(targetIdDescription),
      plugin_uid: z.number().int().describe('Effect plug-in UID from fiddle_list_plugins'),
      position: insertPosition.optional()
        .describe('"pre" (default) or "post" fader; layer and bus only')
    }).refine(targetIdMatchesType, targetIdMessage)
      .refine(value => value.target_type !== 'master' || value.position === undefined,
              masterPositionMessage),
    annotations: additive
  }, async ({ target_type, target_id, plugin_uid, position }) =>
    callFiddleTool('inserts.add', defined({
      targetType: target_type, targetId: target_id, pluginUid: plugin_uid, position
    })));

  server.registerTool('fiddle_update_insert', {
    title: 'Update audio insert',
    description: 'Bypass/enable or reorder/move an audio insert effect on a layer, bus, or master. Recorded in project Undo.',
    inputSchema: z.object({
      target_type: insertTarget,
      target_id: z.string().min(1).optional().describe(targetIdDescription),
      slot_id: z.string().min(1).describe('Insert slot ID from fiddle_get_mixer'),
      bypassed: z.boolean().optional(),
      position: insertPosition.optional()
        .describe('Move to the pre- or post-fader chain; layer and bus only'),
      index: z.number().int().min(0).optional().describe('New 0-based position in its chain')
    }).refine(targetIdMatchesType, targetIdMessage)
      .refine(value => value.bypassed !== undefined || value.position !== undefined
                || value.index !== undefined,
              'Provide bypassed, position, or index')
      .refine(value => value.target_type !== 'master' || value.position === undefined,
              masterPositionMessage),
    annotations: settable
  }, async ({ target_type, target_id, slot_id, bypassed, position, index }) =>
    callFiddleTool('inserts.update', defined({
      targetType: target_type, targetId: target_id, slotId: slot_id,
      bypassed, position, index
    })));

  server.registerTool('fiddle_remove_insert', {
    title: 'Remove audio insert',
    description: 'Remove an audio insert effect from a layer, bus, or master. Recorded in project Undo.',
    inputSchema: z.object({
      target_type: insertTarget,
      target_id: z.string().min(1).optional().describe(targetIdDescription),
      slot_id: z.string().min(1)
    }).refine(targetIdMatchesType, targetIdMessage),
    annotations: destructive
  }, async ({ target_type, target_id, slot_id }) =>
    callFiddleTool('inserts.remove', defined({
      targetType: target_type, targetId: target_id, slotId: slot_id
    })));

  // ── Read-only diagnostics ──────────────────────────────────────────────

  server.registerTool('fiddle_get_audio_diagnostics', {
    title: 'Get audio diagnostics',
    description: 'Get live audio performance and return-path diagnostics (CPU/plug-in load, per-plug-in timings, overruns, xruns, underruns, render-ahead state, safety mutes, dropped MIDI events, effective/requested playback delay).',
    annotations: readOnly
  }, async () => callFiddleTool('diagnostics.audio'));

  server.registerTool('fiddle_get_note_annotations', {
    title: 'Get note annotations',
    description: 'Get recent per-note expression-map / articulation / dynamics / keyswitch diagnostic records buffered on a layer (up to 64 most recent notes, oldest first).',
    inputSchema: z.object({
      layer_id: z.string().min(1).describe('Stable layer ID from fiddle_get_mixer'),
      limit: z.number().int().min(1).max(64).optional()
        .describe('Return only the most recent N buffered notes (1..64; omit for all)')
    }),
    annotations: readOnly
  }, async ({ layer_id, limit }) =>
    callFiddleTool('diagnostics.notes', defined({ layerId: layer_id, limit })));
}
