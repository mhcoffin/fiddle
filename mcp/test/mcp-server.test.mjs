import assert from 'node:assert/strict';
import { writeFile, unlink } from 'node:fs/promises';
import { createServer } from 'node:net';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import test from 'node:test';

import { Client } from '@modelcontextprotocol/client';
import { StdioClientTransport } from '@modelcontextprotocol/client/stdio';

test('MCP adapter advertises tools and calls the Fiddle bridge', async () => {
  const descriptor = join(tmpdir(), `fiddle-mcp-e2e-${process.pid}.json`);
  const token = 'mcp-test-token';
  const requests = [];
  const backend = createServer(socket => {
    let input = '';
    socket.on('data', chunk => {
      input += chunk.toString('utf8');
      if (!input.includes('\n')) return;
      const request = JSON.parse(input.split('\n', 1)[0]);
      assert.equal(request.token, token);
      requests.push(request);
      const result = request.method === 'status'
        ? { ready: true, transportPlaying: false }
        : {};
      socket.end(JSON.stringify({ id: request.id, ok: true, result }) + '\n');
    });
  });
  await new Promise(resolve => backend.listen(0, '127.0.0.1', resolve));
  const address = backend.address();
  assert.equal(typeof address, 'object');
  await writeFile(descriptor, JSON.stringify({
    schemaVersion: 1, transport: 'tcp', host: '127.0.0.1',
    port: address.port, token, pid: process.pid
  }));

  const transport = new StdioClientTransport({
    command: process.execPath,
    args: [join(import.meta.dirname, '..', 'dist', 'fiddle-mcp.mjs')],
    env: { ...process.env, FIDDLE_AGENT_CONTROL_FILE: descriptor }
  });
  const client = new Client({ name: 'fiddle-mcp-test', version: '1.0.0' });
  try {
    await client.connect(transport);
    const listed = await client.listTools();
    const statusTool = listed.tools.find(tool =>
      tool.name === 'fiddle_get_status');
    const gainTool = listed.tools.find(tool =>
      tool.name === 'fiddle_set_layer_gain');
    const undoTool = listed.tools.find(tool => tool.name === 'fiddle_undo');
    const inspectTool = listed.tools.find(tool =>
      tool.name === 'fiddle_inspect_library_sources');
    const createLibraryTool = listed.tools.find(tool =>
      tool.name === 'fiddle_create_guided_library');
    const openLibraryTool = listed.tools.find(tool =>
      tool.name === 'fiddle_open_guided_library');
    const setupTool = listed.tools.find(tool =>
      tool.name === 'fiddle_get_library_setup');
    assert.equal(statusTool?.annotations?.readOnlyHint, true);
    assert.equal(gainTool?.annotations?.readOnlyHint, false);
    assert.equal(gainTool?.annotations?.destructiveHint, false);
    assert.equal(gainTool?.annotations?.idempotentHint, true);
    assert.equal(undoTool?.annotations?.idempotentHint, false);
    assert.equal(inspectTool?.annotations?.readOnlyHint, true);
    assert.equal(createLibraryTool?.annotations?.readOnlyHint, false);
    assert.equal(createLibraryTool?.annotations?.idempotentHint, false);
    assert.equal(setupTool?.annotations?.readOnlyHint, true);
    assert.equal(openLibraryTool?.annotations?.idempotentHint, true);
    const status = await client.callTool({
      name: 'fiddle_get_status', arguments: {}
    });
    assert.deepEqual(status.structuredContent,
                     { ready: true, transportPlaying: false });

    await client.callTool({
      name: 'fiddle_inspect_library_sources',
      arguments: {
        expression_map_directory: '/tmp/maps',
        map_query: 'BBC Symphony Orchestra Discovery',
        plugin_query: 'BBC',
        max_maps: 25
      }
    });
    assert.deepEqual(requests.at(-1)?.params, {
      expressionMapDirectory: '/tmp/maps',
      mapQuery: 'BBC Symphony Orchestra Discovery',
      pluginQuery: 'BBC',
      maxMaps: 25
    });

    await client.callTool({
      name: 'fiddle_create_guided_library',
      arguments: {
        name: 'BBCSO Discover',
        vendor: 'Spitfire Audio',
        variant: 'Discover',
        plugin_uid: 1234,
        patches: [{
          id: 'violin-1',
          name: 'Violin 1',
          instrument_entity_id: 'strings.violin',
          family: 'Strings',
          character: 'section',
          expression_map_id: 'map-1',
          expression_map_path: '/tmp/maps/bbcso.doricolib',
          expected_preset_name: 'BBCSO Discover Violin 1'
        }]
      }
    });
    assert.equal(requests.at(-1)?.method, 'library.setup.create');
    assert.deepEqual(requests.at(-1)?.params, {
      name: 'BBCSO Discover',
      vendor: 'Spitfire Audio',
      variant: 'Discover',
      pluginUid: 1234,
      patches: [{
        id: 'violin-1',
        name: 'Violin 1',
        instrumentEntityId: 'strings.violin',
        family: 'Strings',
        character: 'section',
        expressionMapId: 'map-1',
        expressionMapPath: '/tmp/maps/bbcso.doricolib',
        expectedPresetName: 'BBCSO Discover Violin 1'
      }]
    });

    // Setup tools: annotations and the snake_case -> camelCase mapping.
    const tool = name => listed.tools.find(item => item.name === name);
    for (const name of ['fiddle_search_dorico_instruments', 'fiddle_list_plugins',
      'fiddle_find_patches',
      'fiddle_list_maps', 'fiddle_get_map_details', 'fiddle_list_libraries', 'fiddle_get_library',
      'fiddle_get_chairs', 'fiddle_get_bridge_maps'])
      assert.equal(tool(name)?.annotations?.readOnlyHint, true, name);
    for (const name of ['fiddle_delete_chair', 'fiddle_delete_kit',
      'fiddle_delete_library', 'fiddle_remove_layer',
      'fiddle_install_playback_template', 'fiddle_update_layers_from_library'])
      assert.equal(tool(name)?.annotations?.destructiveHint, true, name);
    for (const name of ['fiddle_save_library', 'fiddle_create_chairs',
      'fiddle_create_kit', 'fiddle_add_layer', 'fiddle_scan_plugins',
      'fiddle_update_chair', 'fiddle_rename_kit'])
      assert.equal(tool(name)?.annotations?.readOnlyHint, false, name);

    const call = async (name, args, method, params) => {
      await client.callTool({ name, arguments: args });
      assert.equal(requests.at(-1)?.method, method);
      assert.deepEqual(requests.at(-1)?.params, params);
    };
    await call('fiddle_inspect_library_sources', { kind: 'percussion' },
      'library.inspectSources', { kind: 'percussion' });
    await call('fiddle_search_dorico_instruments',
      { query: 'violin', include_variants: true, limit: 5 },
      'dorico.instruments.search', { query: 'violin', includeVariants: true, limit: 5 });
    await call('fiddle_list_plugins', { query: 'BBC', instruments_only: true },
      'plugins.list', { query: 'BBC', instrumentsOnly: true });
    await call('fiddle_scan_plugins', {}, 'plugins.scan', {});
    await call('fiddle_list_maps', { kind: 'expression', favorites_only: true },
      'maps.list', { kind: 'expression', favoritesOnly: true });
    await call('fiddle_list_maps', { instrument_entity_id: 'instrument.drum.hihat' },
      'maps.list', { instrumentEntityId: 'instrument.drum.hihat' });
    await call('fiddle_get_map_details', { entity_id: 'xmap.user.strings' },
      'maps.details', { entityId: 'xmap.user.strings' });
    await call('fiddle_get_map_details', { entity_id: 'drumkit.snare', kind: 'percussion' },
      'maps.details', { entityId: 'drumkit.snare', kind: 'percussion' });
    await call('fiddle_find_patches',
      { query: 'flute', instrument_entity_id: 'instrument.wind.flutes.flute', plugin_uid: 3, limit: 9 },
      'patches.find',
      { query: 'flute', instrumentEntityId: 'instrument.wind.flutes.flute', pluginUid: 3, limit: 9 });
    await call('fiddle_find_patches', { chair_id: 'c' }, 'patches.find', { chairId: 'c' });
    await call('fiddle_get_mixer', {}, 'mixer.get', {});
    await call('fiddle_get_mixer', { query: 'flute', chair_id: 'c', layer_id: 'l' },
      'mixer.get', { query: 'flute', chairId: 'c', layerId: 'l' });
    await call('fiddle_list_libraries', {}, 'library.list', {});
    await call('fiddle_get_library', { library_id: 'lib' }, 'library.get', { libraryId: 'lib' });
    await call('fiddle_save_library', {
      library_id: 'lib',
      plugin_uid: 7,
      remove_patch_ids: ['old'],
      patches: [
        { id: 'p1', expression_map_id: '' },
        { name: 'Cello', instrument_entity_id: 'instrument.strings.cello',
          character: 'section', percussion_play_as: { a: 'b' },
          expression_map_id: 'm', expression_map_path: '/m.doricolib',
          expected_preset_name: 'Cellos' }
      ]
    }, 'library.save', {
      libraryId: 'lib',
      pluginUid: 7,
      removePatchIds: ['old'],
      patches: [
        { id: 'p1', expressionMapId: '' },
        { name: 'Cello', instrumentEntityId: 'instrument.strings.cello',
          character: 'section', percussionPlayAs: { a: 'b' },
          expressionMapId: 'm', expressionMapPath: '/m.doricolib',
          expectedPresetName: 'Cellos' }
      ]
    });
    await call('fiddle_delete_library', { library_id: 'lib' }, 'library.delete', { libraryId: 'lib' });
    await call('fiddle_get_chairs', {}, 'chairs.get', {});
    await call('fiddle_get_chairs', { query: 'flute', chair_id: 'c', without_layers: true },
      'chairs.get', { query: 'flute', chairId: 'c', withoutLayers: true });
    await call('fiddle_create_chairs', {
      chairs: [
        { instrument_entity_id: 'instrument.strings.violin', name: 'Violin I', role: 'section' },
        { instrument_entity_id: 'instrument.wind.flutes.flute' },
        { instrument_entity_id: 'instrument.drum.snare', kit_id: 'kit' }
      ]
    }, 'chairs.create', {
      chairs: [
        { instrumentEntityId: 'instrument.strings.violin', name: 'Violin I', role: 'section' },
        { instrumentEntityId: 'instrument.wind.flutes.flute' },
        { instrumentEntityId: 'instrument.drum.snare', kitId: 'kit' }
      ]
    });
    await call('fiddle_update_chair', { chair_id: 'c', role: 'solo' },
      'chairs.update', { chairId: 'c', role: 'solo' });
    await call('fiddle_delete_chair', { chair_id: 'c' }, 'chairs.delete', { chairId: 'c' });
    await call('fiddle_create_kit', { name: 'Blocks', from_dorico_kit: 'instrument.kit.blocks' },
      'kits.create', { name: 'Blocks', fromDoricoKit: 'instrument.kit.blocks' });
    await call('fiddle_create_kit',
      { name: 'Drums', instruments: [{ instrument_entity_id: 'a' }, { instrument_entity_id: 'b', name: 'B' }] },
      'kits.create',
      { name: 'Drums', instruments: [{ instrumentEntityId: 'a' }, { instrumentEntityId: 'b', name: 'B' }] });
    await call('fiddle_rename_kit', { kit_id: 'k', name: 'N' }, 'kits.rename', { kitId: 'k', name: 'N' });
    await call('fiddle_delete_kit', { kit_id: 'k' }, 'kits.delete', { kitId: 'k' });
    await call('fiddle_add_layer', { chair_id: 'c', patch_id: 'p', whole_kit: true },
      'layers.add', { chairId: 'c', patchId: 'p', wholeKit: true });
    await call('fiddle_remove_layer', { layer_id: 'l' }, 'layers.remove', { layerId: 'l' });
    await call('fiddle_install_playback_template', {}, 'template.install', {});
    await call('fiddle_update_layers_from_library', { layer_id: 'l' }, 'layers.refresh', { layerId: 'l' });
    await call('fiddle_update_layers_from_library', { patch_id: 'p' }, 'layers.refresh', { patchId: 'p' });
    await call('fiddle_get_bridge_maps', {}, 'bridge.get', {});
    await call('fiddle_update_bridge_maps', {}, 'bridge.update', {});
    await call('fiddle_update_bridge_maps', { section: 'strings' }, 'bridge.update', { section: 'strings' });
    // Exactly one of layer_id and patch_id.
    for (const args of [{}, { layer_id: 'l', patch_id: 'p' }]) {
      const before = requests.length;
      const result = await client.callTool({ name: 'fiddle_update_layers_from_library', arguments: args });
      assert.equal(result.isError, true, JSON.stringify(args));
      assert.equal(requests.length, before);
    }

    // Config tools: annotations, wire mapping and schema validation.
    for (const name of ['fiddle_list_lua_scripts', 'fiddle_get_project_settings',
      'fiddle_get_audio_diagnostics', 'fiddle_get_note_annotations']) {
      assert.equal(tool(name)?.annotations?.readOnlyHint, true, name);
      assert.equal(tool(name)?.annotations?.idempotentHint, true, name);
    }
    for (const name of ['fiddle_add_lua_script', 'fiddle_create_group_bus',
      'fiddle_add_chair_send', 'fiddle_add_insert']) {
      const annotations = tool(name)?.annotations;
      assert.equal(annotations?.readOnlyHint, false, name);
      assert.equal(annotations?.destructiveHint, false, name);
      assert.equal(annotations?.idempotentHint, false, name);
    }
    for (const name of ['fiddle_set_lua_script', 'fiddle_reload_lua_script',
      'fiddle_update_project_settings', 'fiddle_configure_layer',
      'fiddle_set_library_active', 'fiddle_update_group_bus',
      'fiddle_set_chair_output', 'fiddle_update_chair_send', 'fiddle_update_insert']) {
      const annotations = tool(name)?.annotations;
      assert.equal(annotations?.readOnlyHint, false, name);
      assert.equal(annotations?.destructiveHint, false, name);
      assert.equal(annotations?.idempotentHint, true, name);
    }
    for (const name of ['fiddle_remove_lua_script', 'fiddle_delete_group_bus',
      'fiddle_remove_chair_send', 'fiddle_remove_insert']) {
      assert.equal(tool(name)?.annotations?.readOnlyHint, false, name);
      assert.equal(tool(name)?.annotations?.destructiveHint, true, name);
    }
    for (const name of ['fiddle_list_lua_scripts', 'fiddle_add_lua_script',
      'fiddle_remove_lua_script', 'fiddle_set_lua_script', 'fiddle_reload_lua_script',
      'fiddle_get_project_settings', 'fiddle_update_project_settings',
      'fiddle_configure_layer', 'fiddle_set_library_active',
      'fiddle_create_group_bus', 'fiddle_update_group_bus', 'fiddle_delete_group_bus',
      'fiddle_set_chair_output', 'fiddle_add_chair_send', 'fiddle_update_chair_send',
      'fiddle_remove_chair_send', 'fiddle_add_insert', 'fiddle_update_insert',
      'fiddle_remove_insert', 'fiddle_get_audio_diagnostics', 'fiddle_get_note_annotations'])
      assert.equal(tool(name)?.annotations?.openWorldHint, false, name);

    await call('fiddle_list_lua_scripts', {}, 'lua.list', {});
    await call('fiddle_list_lua_scripts', { query: 'humanize' }, 'lua.list', { query: 'humanize' });
    await call('fiddle_add_lua_script', { layer_id: 'l', script: 'Humanize.lua' },
      'lua.add', { layerId: 'l', script: 'Humanize.lua' });
    await call('fiddle_remove_lua_script', { layer_id: 'l', index: 0 },
      'lua.remove', { layerId: 'l', index: 0 });
    await call('fiddle_set_lua_script',
      { layer_id: 'l', index: 1, enabled: false, reset_params: true,
        params: { amount: 0.5, mode: 'soft', on: true } },
      'lua.configure',
      { layerId: 'l', index: 1, enabled: false, resetParams: true,
        params: { amount: 0.5, mode: 'soft', on: true } });
    await call('fiddle_set_lua_script', { layer_id: 'l', index: 0, params: { amount: 2 } },
      'lua.configure', { layerId: 'l', index: 0, params: { amount: 2 } });
    await call('fiddle_reload_lua_script', { file_name: 'Humanize.lua' },
      'lua.useFile', { fileName: 'Humanize.lua' });

    await call('fiddle_get_project_settings', {}, 'settings.get', {});
    await call('fiddle_update_project_settings', {
      playback_delay_ms: 250,
      dorico_duration_percents: { note: 95, staccato: 40 },
      dorico_switch_lead_ticks: 10,
      dorico_dynamics: {
        midpoint: 0.5, lower_power: 1.5, upper_power: 2, min_level: -6, max_level: 6,
        accent: 3, marcato: 4, tenuto: 1, ghost: 2,
        primary_beat_stress: -1, beat_stress: 0,
        unpitched_primary_beat_stress: 1, unpitched_beat_stress: 0.5
      }
    }, 'settings.update', {
      playbackDelayMs: 250,
      doricoDurationPercents: { note: 95, staccato: 40 },
      doricoSwitchLeadTicks: 10,
      doricoDynamics: {
        midpoint: 0.5, lowerPower: 1.5, upperPower: 2, minLevel: -6, maxLevel: 6,
        accent: 3, marcato: 4, tenuto: 1, ghost: 2,
        primaryBeatStress: -1, beatStress: 0,
        unpitchedPrimaryBeatStress: 1, unpitchedBeatStress: 0.5
      }
    });
    // An empty nested object is dropped when another setting is given.
    await call('fiddle_update_project_settings',
      { playback_delay_ms: 0, dorico_dynamics: {} },
      'settings.update', { playbackDelayMs: 0 });
    await call('fiddle_update_project_settings', { dorico_dynamics: { beat_stress: 2 } },
      'settings.update', { doricoDynamics: { beatStress: 2 } });

    await call('fiddle_configure_layer', {
      layer_id: 'l', expression_map_id: '', percussion_map_id: 'pm',
      percussion_play_as: '', plugin_midi_channel: 0, program_index: 3, balance: -0.25
    }, 'layers.configure', {
      layerId: 'l', expressionMapId: '', percussionMapId: 'pm',
      percussionPlayAs: '', pluginMidiChannel: 0, programIndex: 3, balance: -0.25
    });
    await call('fiddle_configure_layer', { layer_id: 'l', plugin_midi_channel: 16 },
      'layers.configure', { layerId: 'l', pluginMidiChannel: 16 });
    await call('fiddle_set_library_active', { library: 'BBCSO', active: false },
      'library.setActive', { library: 'BBCSO', active: false });

    await call('fiddle_create_group_bus', { name: 'Strings' },
      'buses.create', { name: 'Strings' });
    await call('fiddle_create_group_bus', { name: 'Strings', chair_ids: ['c1', 'c2'] },
      'buses.create', { name: 'Strings', chairIds: ['c1', 'c2'] });
    await call('fiddle_update_group_bus', {
      bus_id: 'b', name: 'Winds', gain_db: -3, balance: 0.5, muted: true,
      soloed: false, index: 2
    }, 'buses.update', {
      busId: 'b', name: 'Winds', gainDb: -3, balance: 0.5, muted: true,
      soloed: false, index: 2
    });
    await call('fiddle_update_group_bus', { bus_id: 'c', gain_db: 0 },
      'buses.update', { busId: 'c', gainDb: 0 });
    await call('fiddle_delete_group_bus', { bus_id: 'b' }, 'buses.delete', { busId: 'b' });
    await call('fiddle_set_chair_output', { chair_ids: ['c1'], bus_id: 'b' },
      'chairs.setOutput', { chairIds: ['c1'], busId: 'b' });
    await call('fiddle_set_chair_output', { chair_ids: ['c1', 'l2'], bus_id: '' },
      'chairs.setOutput', { chairIds: ['c1', 'l2'], busId: '' });

    await call('fiddle_add_chair_send', { chair_id: 'c', bus_id: 'b' },
      'sends.add', { chairId: 'c', busId: 'b' });
    await call('fiddle_add_chair_send', {
      chair_id: 'c', bus_id: 'b', gain_db: -6, enabled: false, pre_fader: true,
      show_on_strip: true
    }, 'sends.add', {
      chairId: 'c', busId: 'b', gainDb: -6, enabled: false, preFader: true,
      showOnStrip: true
    });
    await call('fiddle_update_chair_send', {
      chair_id: 'c', send_id: 's', bus_id: 'b2', gain_db: -10, enabled: true,
      pre_fader: false, show_on_strip: false
    }, 'sends.update', {
      chairId: 'c', sendId: 's', busId: 'b2', gainDb: -10, enabled: true,
      preFader: false, showOnStrip: false
    });
    await call('fiddle_update_chair_send', { chair_id: 'c', send_id: 's', gain_db: -1 },
      'sends.update', { chairId: 'c', sendId: 's', gainDb: -1 });
    await call('fiddle_remove_chair_send', { chair_id: 'c', send_id: 's' },
      'sends.remove', { chairId: 'c', sendId: 's' });

    await call('fiddle_add_insert',
      { target_type: 'layer', target_id: 'l', plugin_uid: 42, position: 'post' },
      'inserts.add', { targetType: 'layer', targetId: 'l', pluginUid: 42, position: 'post' });
    await call('fiddle_add_insert', { target_type: 'master', plugin_uid: -7 },
      'inserts.add', { targetType: 'master', pluginUid: -7 });
    await call('fiddle_update_insert',
      { target_type: 'bus', target_id: 'b', slot_id: 'i1', bypassed: true, position: 'pre', index: 0 },
      'inserts.update',
      { targetType: 'bus', targetId: 'b', slotId: 'i1', bypassed: true, position: 'pre', index: 0 });
    await call('fiddle_update_insert', { target_type: 'master', slot_id: 'i1', index: 1 },
      'inserts.update', { targetType: 'master', slotId: 'i1', index: 1 });
    await call('fiddle_remove_insert', { target_type: 'layer', target_id: 'l', slot_id: 'i1' },
      'inserts.remove', { targetType: 'layer', targetId: 'l', slotId: 'i1' });
    await call('fiddle_remove_insert', { target_type: 'master', slot_id: 'i1' },
      'inserts.remove', { targetType: 'master', slotId: 'i1' });

    await call('fiddle_get_audio_diagnostics', {}, 'diagnostics.audio', {});
    await call('fiddle_get_note_annotations', { layer_id: 'l' },
      'diagnostics.notes', { layerId: 'l' });
    await call('fiddle_get_note_annotations', { layer_id: 'l', limit: 16 },
      'diagnostics.notes', { layerId: 'l', limit: 16 });

    // Invalid arguments are refused before reaching Fiddle.
    const invalid = [
      ['fiddle_add_lua_script', { layer_id: '', script: 's' }],
      ['fiddle_add_lua_script', { layer_id: 'l' }],
      ['fiddle_remove_lua_script', { layer_id: 'l', index: -1 }],
      ['fiddle_remove_lua_script', { layer_id: 'l', index: 0.5 }],
      ['fiddle_set_lua_script', { layer_id: 'l', index: 0 }],
      ['fiddle_set_lua_script', { layer_id: 'l', index: 0, reset_params: false }],
      ['fiddle_set_lua_script', { layer_id: 'l', index: 0, params: {} }],
      ['fiddle_set_lua_script', { layer_id: 'l', index: 0, params: { a: [1] } }],
      ['fiddle_reload_lua_script', { file_name: '' }],
      ['fiddle_update_project_settings', {}],
      ['fiddle_update_project_settings', { dorico_duration_percents: {} }],
      ['fiddle_update_project_settings', { dorico_dynamics: {} }],
      ['fiddle_update_project_settings', { playback_delay_ms: 5001 }],
      ['fiddle_update_project_settings', { playback_delay_ms: 1.5 }],
      ['fiddle_update_project_settings', { dorico_duration_percents: { note: 0 } }],
      ['fiddle_update_project_settings', { dorico_duration_percents: { staccato: 201 } }],
      ['fiddle_update_project_settings', { dorico_switch_lead_ticks: 1921 }],
      ['fiddle_update_project_settings', { dorico_dynamics: { midpoint: 1 } }],
      ['fiddle_update_project_settings', { dorico_dynamics: { lower_power: 0 } }],
      ['fiddle_update_project_settings', { dorico_dynamics: { min_level: 0.5 } }],
      ['fiddle_update_project_settings', { dorico_dynamics: { min_level: 1 } }],
      ['fiddle_update_project_settings', { dorico_dynamics: { max_level: -1 } }],
      ['fiddle_update_project_settings', { dorico_dynamics: { accent: -0.5 } }],
      ['fiddle_update_project_settings', { dorico_dynamics: { accent: 7 } }],
      ['fiddle_update_project_settings', { dorico_dynamics: { ghost: -1 } }],
      ['fiddle_update_project_settings', { dorico_dynamics: { primary_beat_stress: 7 } }],
      ['fiddle_update_project_settings', { dorico_dynamics: { beat_stress: -7 } }],
      ['fiddle_configure_layer', { layer_id: 'l' }],
      ['fiddle_configure_layer', { layer_id: 'l', plugin_midi_channel: 17 }],
      ['fiddle_configure_layer', { layer_id: 'l', program_index: -1 }],
      ['fiddle_configure_layer', { layer_id: 'l', balance: 1.5 }],
      ['fiddle_set_library_active', { library: '', active: true }],
      ['fiddle_set_library_active', { library: 'L' }],
      ['fiddle_create_group_bus', { name: '' }],
      ['fiddle_create_group_bus', { name: 'B', chair_ids: [''] }],
      ['fiddle_update_group_bus', { bus_id: 'b' }],
      ['fiddle_update_group_bus', { bus_id: 'b', gain_db: 13 }],
      ['fiddle_update_group_bus', { bus_id: 'b', name: '' }],
      ['fiddle_delete_group_bus', { bus_id: '' }],
      ['fiddle_set_chair_output', { chair_ids: [], bus_id: '' }],
      ['fiddle_set_chair_output', { chair_ids: ['c'] }],
      ['fiddle_add_chair_send', { chair_id: 'c', bus_id: '' }],
      ['fiddle_add_chair_send', { chair_id: 'c', bus_id: 'b', gain_db: -121 }],
      ['fiddle_update_chair_send', { chair_id: 'c', send_id: 's' }],
      ['fiddle_update_chair_send', { chair_id: 'c', send_id: '', enabled: true }],
      ['fiddle_remove_chair_send', { chair_id: 'c' }],
      ['fiddle_add_insert', { target_type: 'layer', plugin_uid: 1 }],
      ['fiddle_add_insert', { target_type: 'master', target_id: 'm', plugin_uid: 1 }],
      ['fiddle_add_insert', { target_type: 'master', plugin_uid: 1, position: 'post' }],
      ['fiddle_add_insert', { target_type: 'track', target_id: 't', plugin_uid: 1 }],
      ['fiddle_add_insert', { target_type: 'bus', target_id: 'b', plugin_uid: 1.5 }],
      ['fiddle_add_insert', { target_type: 'bus', target_id: 'b', plugin_uid: 1, position: 'mid' }],
      ['fiddle_update_insert', { target_type: 'layer', target_id: 'l', slot_id: 'i' }],
      ['fiddle_update_insert', { target_type: 'bus', slot_id: 'i', bypassed: true }],
      ['fiddle_update_insert', { target_type: 'master', target_id: 'm', slot_id: 'i', bypassed: true }],
      ['fiddle_update_insert', { target_type: 'master', slot_id: 'i', position: 'pre' }],
      ['fiddle_update_insert', { target_type: 'layer', target_id: 'l', slot_id: 'i', index: -1 }],
      ['fiddle_remove_insert', { target_type: 'layer', slot_id: 'i' }],
      ['fiddle_remove_insert', { target_type: 'master', target_id: 'm', slot_id: 'i' }],
      ['fiddle_remove_insert', { target_type: 'bus', target_id: 'b', slot_id: '' }],
      ['fiddle_get_note_annotations', {}],
      ['fiddle_get_note_annotations', { layer_id: '' }],
      ['fiddle_get_note_annotations', { layer_id: 'l', limit: 0 }],
      ['fiddle_get_note_annotations', { layer_id: 'l', limit: 65 }],
      ['fiddle_get_note_annotations', { layer_id: 'l', limit: 2.5 }]
    ];
    for (const [name, args] of invalid) {
      const before = requests.length;
      const result = await client.callTool({ name, arguments: args });
      assert.equal(result.isError, true, `${name} ${JSON.stringify(args)}`);
      assert.equal(requests.length, before, `${name} ${JSON.stringify(args)}`);
    }

    await call('fiddle_undo', {}, 'history.undo', {});
    await call('fiddle_undo', { history: 'library' }, 'history.undo', { history: 'library' });
    await call('fiddle_redo', { history: 'project' }, 'history.redo', { history: 'project' });
  } finally {
    await client.close();
    await new Promise(resolve => backend.close(resolve));
    await unlink(descriptor);
  }
});
