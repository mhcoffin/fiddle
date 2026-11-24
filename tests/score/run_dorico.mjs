#!/usr/bin/env node
/**
 * Automated Dorico score test runner.
 *
 * Drives Dorico via its local Remote Control WebSocket API (ws://127.0.0.1:4560)
 * and FiddleServer via its local WebView JS bridge (port 9223) and Agent Control
 * descriptor (agent-control.json).
 *
 * Examples:
 *   node tests/score/run_dorico.mjs --list
 *   node tests/score/run_dorico.mjs --dry-run
 *   node tests/score/run_dorico.mjs basic-rhythm repeated-notes
 *   node tests/score/run_dorico.mjs --close-existing
 *   node tests/score/run_dorico.mjs --dorico-file percussion-techniques=/path/to/marked.dorico percussion-techniques
 */

import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

import {
  DEFAULT_CLIENT_NAME,
  DEFAULT_DORICO_PORT,
  DoricoRcClient,
  defaultTokenPath,
} from './dorico_rc.mjs';
import {
  DEFAULT_FIDDLE_JS_PORT,
  FiddleBridge,
  checkChairsForTests,
} from './fiddle_bridge.mjs';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
export const GENERATED_DIR = path.join(__dirname, 'generated');
export const DEFAULT_TEMPLATE_ID = 'playbacktemplate.fiddle';

export function usageText() {
  return `Usage: node tests/score/run_dorico.mjs [options] [test-id ...]

Runs Fiddle score tests automatically in Dorico and records standard run files
in ~/Library/Application Support/Fiddle/ScoreTests/runs/.

By default (no test IDs given), runs every pure-MusicXML test in
tests/score/generated/index.json (skipping tests with hand-applied marks).

Options:
  --list                     List all score tests and exit
  --dry-run                  Run Fiddle & Dorico preflight checks without opening scores
  --close-existing           Close any already-open Dorico projects without saving first
  --cancel-armed             Cancel any already-armed score test in Fiddle before starting
  --keep-open                Leave the last opened test score open in Dorico
  --apply-template [id]      Apply playback template after opening each score
                             (default: auto — applies on .dorico files or if Fiddle
                             is not connected; default id: ${DEFAULT_TEMPLATE_ID})
  --no-apply-template        Never call Play.ApplyPlaybackTemplate
  --dorico-file id=path      Use a pre-marked .dorico (or .musicxml) file for test <id>
                             (repeatable; allows automating percussion-techniques)
  --include-manual           Allow running tests with by_hand marks from raw MusicXML
  --settle-ms <ms>           Wait after opening a score before arming (default: 2000)
  --tail-ms <ms>             Wait after playback ends before finishing (default: 350)
  --fail-fast                Stop after the first failing test
  --json                     Print machine-readable JSON summary to stdout
  --dorico-port <port>       Dorico RC WebSocket port (default: ${DEFAULT_DORICO_PORT})
  --fiddle-port <port>       Fiddle WebView bridge port (default: ${DEFAULT_FIDDLE_JS_PORT})
  --token-file <path>        Dorico RC session token file (default: ${defaultTokenPath()})
  --client-name <name>       Dorico RC client name (default: "${DEFAULT_CLIENT_NAME}")
  -v, --verbose              Log Dorico RC protocol messages and status changes
  -h, --help                 Show this help
`;
}

export function parseArgs(argv) {
  const opts = {
    list: false,
    dryRun: false,
    closeExisting: false,
    cancelArmed: false,
    keepOpen: false,
    applyTemplateMode: 'auto', // 'auto' | 'always' | 'never'
    templateId: DEFAULT_TEMPLATE_ID,
    doricoFiles: {},
    includeManual: false,
    settleMs: 2000,
    tailMs: 350,
    failFast: false,
    json: false,
    doricoPort: DEFAULT_DORICO_PORT,
    fiddlePort: DEFAULT_FIDDLE_JS_PORT,
    tokenFile: defaultTokenPath(),
    clientName: DEFAULT_CLIENT_NAME,
    verbose: false,
    help: false,
    testIds: [],
  };

  const takeValue = (flag, i) => {
    if (i + 1 >= argv.length) throw new Error(`Missing value for ${flag}`);
    return argv[i + 1];
  };
  const parseNonNegInt = (flag, raw) => {
    if (!/^\d+$/.test(String(raw))) throw new Error(`Invalid integer for ${flag}: ${raw}`);
    return Number.parseInt(raw, 10);
  };

  for (let i = 0; i < argv.length; i++) {
    const arg = argv[i];
    if (arg === '-h' || arg === '--help') {
      opts.help = true;
    } else if (arg === '--list') {
      opts.list = true;
    } else if (arg === '--dry-run') {
      opts.dryRun = true;
    } else if (arg === '--close-existing') {
      opts.closeExisting = true;
    } else if (arg === '--cancel-armed') {
      opts.cancelArmed = true;
    } else if (arg === '--keep-open') {
      opts.keepOpen = true;
    } else if (arg === '--include-manual') {
      opts.includeManual = true;
    } else if (arg === '--fail-fast') {
      opts.failFast = true;
    } else if (arg === '--json') {
      opts.json = true;
    } else if (arg === '-v' || arg === '--verbose') {
      opts.verbose = true;
    } else if (arg === '--no-apply-template') {
      opts.applyTemplateMode = 'never';
    } else if (arg === '--apply-template') {
      opts.applyTemplateMode = 'always';
      if (i + 1 < argv.length && !argv[i + 1].startsWith('-') && argv[i + 1].includes('.')) {
        opts.templateId = argv[++i];
      }
    } else if (arg.startsWith('--apply-template=')) {
      const val = arg.slice('--apply-template='.length);
      if (val === 'auto' || val === 'never') {
        opts.applyTemplateMode = val;
      } else if (val === 'always' || val === '') {
        opts.applyTemplateMode = 'always';
      } else {
        opts.applyTemplateMode = 'always';
        opts.templateId = val;
      }
    } else if (arg === '--dorico-file' || arg.startsWith('--dorico-file=')) {
      const raw = arg === '--dorico-file' ? takeValue('--dorico-file', i++) : arg.slice('--dorico-file='.length);
      const eq = raw.indexOf('=');
      if (eq <= 0 || eq === raw.length - 1) {
        throw new Error(`--dorico-file expects <test-id>=<path>, got: ${raw}`);
      }
      const id = raw.slice(0, eq);
      const filePath = path.resolve(raw.slice(eq + 1));
      opts.doricoFiles[id] = filePath;
    } else if (arg === '--settle-ms' || arg.startsWith('--settle-ms=')) {
      const raw = arg === '--settle-ms' ? takeValue('--settle-ms', i++) : arg.slice('--settle-ms='.length);
      opts.settleMs = parseNonNegInt('--settle-ms', raw);
    } else if (arg === '--tail-ms' || arg.startsWith('--tail-ms=')) {
      const raw = arg === '--tail-ms' ? takeValue('--tail-ms', i++) : arg.slice('--tail-ms='.length);
      opts.tailMs = parseNonNegInt('--tail-ms', raw);
    } else if (arg === '--dorico-port' || arg.startsWith('--dorico-port=')) {
      const raw = arg === '--dorico-port' ? takeValue('--dorico-port', i++) : arg.slice('--dorico-port='.length);
      opts.doricoPort = parseNonNegInt('--dorico-port', raw);
    } else if (arg === '--fiddle-port' || arg.startsWith('--fiddle-port=')) {
      const raw = arg === '--fiddle-port' ? takeValue('--fiddle-port', i++) : arg.slice('--fiddle-port='.length);
      opts.fiddlePort = parseNonNegInt('--fiddle-port', raw);
    } else if (arg === '--token-file' || arg.startsWith('--token-file=')) {
      opts.tokenFile = path.resolve(arg === '--token-file' ? takeValue('--token-file', i++) : arg.slice('--token-file='.length));
    } else if (arg === '--client-name' || arg.startsWith('--client-name=')) {
      opts.clientName = arg === '--client-name' ? takeValue('--client-name', i++) : arg.slice('--client-name='.length);
    } else if (arg.startsWith('-')) {
      throw new Error(`Unknown option: ${arg}`);
    } else {
      opts.testIds.push(arg);
    }
  }
  return opts;
}

export function loadIndex(generatedDir = GENERATED_DIR) {
  const indexPath = path.join(generatedDir, 'index.json');
  const parsed = JSON.parse(fs.readFileSync(indexPath, 'utf8'));
  return parsed.tests || [];
}

export function selectTests(allTests, opts) {
  const byId = new Map(allTests.map((t) => [t.id, t]));
  const skippedManual = [];

  for (const id of Object.keys(opts.doricoFiles || {})) {
    if (!byId.has(id)) throw new Error(`Unknown test ID in --dorico-file: ${id}`);
  }

  if (opts.testIds.length > 0) {
    const selected = [];
    const seen = new Set();
    for (const id of opts.testIds) {
      const test = byId.get(id);
      if (!test) {
        const available = allTests.map((t) => t.id).join(', ');
        throw new Error(`Unknown score test "${id}". Available: ${available}`);
      }
      if (seen.has(id)) continue;
      seen.add(id);
      const hasManual = (test.by_hand?.length ?? 0) > 0;
      if (hasManual && !opts.doricoFiles[id] && !opts.includeManual) {
        throw new Error(
          `Test "${id}" requires ${test.by_hand.length} hand-applied marks in Dorico. ` +
          `Supply a saved marked project with --dorico-file ${id}=/path/to/score.dorico ` +
          `or pass --include-manual to run its raw MusicXML anyway.`
        );
      }
      selected.push(test);
    }
    return { selected, skippedManual };
  }

  const selected = [];
  for (const test of allTests) {
    const hasManual = (test.by_hand?.length ?? 0) > 0;
    if (hasManual && !opts.doricoFiles[test.id] && !opts.includeManual) {
      skippedManual.push(test);
      continue;
    }
    selected.push(test);
  }
  return { selected, skippedManual };
}

/**
 * Inspects Dorico's default playbackOptions.xml (macOS) for settings that break
 * deterministic score tests (humanization, beat stress, max staccato duration).
 * Returns an array of warning strings (empty if all good or file absent).
 */
export function checkDoricoPlaybackOptionsXml(xmlText) {
  const checks = [
    ['timingHumanisePercent', 'int: 0', 'Timing humanize start is non-zero'],
    ['timingHumaniseEndOffsetsPercent', 'int: 0', 'Timing humanize end is non-zero'],
    ['useMaximumDurationForStaccatoPlayingTechnique', 'bool: false', 'Maximum duration for staccato playback technique is enabled'],
    ['dynamicHumanisePercent', 'int: 0', 'Pitched dynamic humanize is non-zero'],
    ['primaryBeatStressDelta', 'double: 0', 'Pitched primary beat stress is non-zero'],
    ['beatStressDelta', 'double: 0', 'Pitched beat stress is non-zero'],
    ['unpitchedPercussionDynamicHumanisePercent', 'int: 0', 'Unpitched dynamic humanize is non-zero'],
    ['unpitchedPercussionPrimaryBeatStressDelta', 'double: 0', 'Unpitched primary beat stress is non-zero'],
    ['unpitchedPercussionBeatStressDelta', 'double: 0', 'Unpitched beat stress is non-zero'],
  ];
  const warnings = [];
  for (const [tag, expected, message] of checks) {
    const re = new RegExp(`<${tag}>([^<]*)</${tag}>`);
    const m = xmlText.match(re);
    if (m && m[1].trim() !== expected) {
      warnings.push(`${message} (${tag} = ${m[1].trim()}, expected ${expected})`);
    }
  }
  return warnings;
}

function findDoricoPlaybackOptionsFile(doricoVersionNumber) {
  if (process.platform !== 'darwin') return null;
  const major = doricoVersionNumber ? String(doricoVersionNumber).split('.')[0] : '6';
  const candidate = path.join(
    os.homedir(),
    'Library', 'Application Support', 'Steinberg', `Dorico ${major}`, 'playbackOptions.xml'
  );
  return fs.existsSync(candidate) ? candidate : null;
}

export function scoreCopiesDir() {
  if (process.platform === 'darwin') {
    return path.join(os.homedir(), 'Library', 'Application Support', 'Fiddle', 'ScoreTests', 'scores');
  }
  return path.join(os.tmpdir(), 'fiddle-score-tests');
}

export function prepareScoreFile(test, opts, generatedDir = GENERATED_DIR) {
  if (opts.doricoFiles[test.id]) {
    const overridePath = opts.doricoFiles[test.id];
    if (!fs.existsSync(overridePath)) {
      throw new Error(`Override score file for ${test.id} does not exist: ${overridePath}`);
    }
    return {
      filePath: overridePath,
      isDoricoProject: overridePath.toLowerCase().endsWith('.dorico'),
    };
  }
  const source = path.join(generatedDir, test.musicxml);
  if (!fs.existsSync(source)) {
    throw new Error(`Generated MusicXML not found: ${source} (run python3 tests/score/generate.py)`);
  }
  const destDir = scoreCopiesDir();
  fs.mkdirSync(destDir, { recursive: true });
  const dest = path.join(destDir, path.basename(source));
  const content = fs.readFileSync(source);
  if (!fs.existsSync(dest) || !fs.readFileSync(dest).equals(content)) {
    fs.writeFileSync(dest, content);
  }
  return { filePath: dest, isDoricoProject: false };
}

function sleep(ms) {
  return new Promise((r) => setTimeout(r, ms));
}

async function waitForFiddleDoricoConnection(fiddle, timeoutMs) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    const st = await fiddle.getAgentStatus();
    if (!st) return null; // Agent control unavailable; caller falls back to fixed settle.
    if (st.doricoConnected) return st;
    await sleep(150);
  }
  return await fiddle.getAgentStatus();
}

function formatDuration(ms) {
  return `${(ms / 1000).toFixed(1)}s`;
}

function logOut(opts, line) {
  if (opts.json) process.stderr.write(line + '\n');
  else process.stdout.write(line + '\n');
}

async function closeAllOpenProjects(dorico, log) {
  for (let i = 0; i < 10; i++) {
    const st = await dorico.getStatus();
    if (!st.hasScore || st.activeOpenScoreID === undefined) return;
    log(`Closing existing Dorico project (OpenScoreID=${st.activeOpenScoreID}) without saving...`);
    await dorico.closeProject(st.activeOpenScoreID, { save: false });
    await sleep(400);
  }
  const finalSt = await dorico.getStatus();
  if (finalSt.hasScore) {
    throw new Error('Could not close all existing Dorico projects.');
  }
}

async function runCli(argv = process.argv.slice(2)) {
  let opts;
  try {
    opts = parseArgs(argv);
  } catch (err) {
    process.stderr.write(`Error: ${err.message}\n\n${usageText()}`);
    return 2;
  }

  if (opts.help) {
    process.stdout.write(usageText());
    return 0;
  }

  const allTests = loadIndex();
  if (opts.list) {
    for (const t of allTests) {
      const manual = (t.by_hand?.length ?? 0) > 0 ? `  [manual: ${t.by_hand.length} by-hand marks]` : '  [auto]';
      process.stdout.write(
        `${t.id.padEnd(24)} ${String(t.notes).padStart(3)} notes  ${formatDuration(t.length_ms).padStart(5)}${manual}\n`
      );
    }
    return 0;
  }

  let selected, skippedManual;
  try {
    ({ selected, skippedManual } = selectTests(allTests, opts));
  } catch (err) {
    process.stderr.write(`Error: ${err.message}\n`);
    return 2;
  }

  if (selected.length === 0) {
    process.stderr.write('No score tests selected.\n');
    return 2;
  }

  for (const [id, filePath] of Object.entries(opts.doricoFiles)) {
    if (!fs.existsSync(filePath)) {
      process.stderr.write(`Error: Override score file for "${id}" does not exist: ${filePath}\n`);
      return 2;
    }
    if (/[&?=]/.test(filePath)) {
      process.stderr.write(
        `Error: Override score path for "${id}" contains characters (&, ?, or =) that Dorico's File.Open command parser cannot accept: ${filePath}\n`
      );
      return 2;
    }
  }

  const out = (line) => logOut(opts, line);

  // 1. Connect to FiddleServer
  const fiddle = new FiddleBridge({ port: opts.fiddlePort });
  let scoreTestState;
  try {
    scoreTestState = await fiddle.requestScoreTests();
  } catch (err) {
    process.stderr.write(`Error: ${err.message}\n`);
    return 2;
  }

  if (scoreTestState.armed) {
    if (opts.cancelArmed) {
      out(`Canceling already-armed score test "${scoreTestState.armed_test}" (--cancel-armed)...`);
      const cancelled = await fiddle.cancelScoreTest();
      if (!cancelled || cancelled.armed) {
        process.stderr.write(`Error: Could not cancel armed score test "${scoreTestState.armed_test}".\n`);
        return 2;
      }
      scoreTestState = cancelled;
    } else {
      process.stderr.write(
        `Error: Fiddle already has score test "${scoreTestState.armed_test}" armed. ` +
        `Pass --cancel-armed to cancel it first.\n`
      );
      return 2;
    }
  }

  // Preflight via Fiddle Agent Control (best-effort)
  const warnings = [];
  const agentStatus = await fiddle.getAgentStatus();
  const chairsResp = await fiddle.getChairs();
  if (chairsResp?.chairs) {
    const { missing, withoutLayers } = checkChairsForTests(chairsResp.chairs, selected);
    if (missing.length > 0) {
      warnings.push(`Fiddle is missing chair(s) for: ${missing.join(', ')}`);
    }
    if (withoutLayers.length > 0) {
      warnings.push(`Fiddle chair(s) have no layer (unrouted): ${withoutLayers.join(', ')}`);
    }
    if (chairsResp.templateStatus?.dirty) {
      const ts = chairsResp.templateStatus;
      warnings.push(
        `Fiddle's Dorico playback template is out of date ` +
        `(${ts.newChairIds?.length ?? 0} new, ${ts.changedChairIds?.length ?? 0} changed, ${ts.removedCount ?? 0} removed chairs). ` +
        `Reinstall the playback template in Fiddle and restart Dorico if tests fail with missing or extra notes.`
      );
    }
  }

  // 2. Connect to Dorico RC API
  const dorico = new DoricoRcClient({
    port: opts.doricoPort,
    clientName: opts.clientName,
    tokenPath: opts.tokenFile,
    verbose: opts.verbose,
    log: (line) => process.stderr.write(line + '\n'),
  });

  try {
    await dorico.connect();
  } catch (err) {
    process.stderr.write(`Error: ${err.message}\n`);
    return 2;
  }

  let openedScoreId = null;
  let armedByUs = false;
  let interrupted = false;
  let cleanupPromise = null;

  const cleanup = () => {
    if (cleanupPromise) return cleanupPromise;
    cleanupPromise = (async () => {
      await dorico.stopPlayback();
      if (armedByUs) {
        await fiddle.cancelScoreTest();
        armedByUs = false;
      }
      if (openedScoreId !== null && !opts.keepOpen) {
        try {
          await dorico.closeProject(openedScoreId, { save: false });
        } catch {}
        openedScoreId = null;
      }
      await dorico.disconnect();
    })();
    return cleanupPromise;
  };

  const onSignal = (sig) => {
    if (interrupted) process.exit(130);
    interrupted = true;
    process.stderr.write(`\nReceived ${sig}; stopping playback and cleaning up...\n`);
    cleanup().finally(() => process.exit(130));
  };
  process.on('SIGINT', onSignal);
  process.on('SIGTERM', onSignal);

  try {
    const version = await dorico.getVersion();
    const initialStatus = await dorico.getStatus();

    const pbOptionsFile = findDoricoPlaybackOptionsFile(version.number);
    if (pbOptionsFile) {
      const pbWarnings = checkDoricoPlaybackOptionsXml(fs.readFileSync(pbOptionsFile, 'utf8'));
      for (const w of pbWarnings) warnings.push(`Dorico playbackOptions.xml: ${w}`);
    }

    out(`Dorico ${version.variant || ''} ${version.number || ''}`.trim() +
        ` | Fiddle WebView :${opts.fiddlePort}` +
        (agentStatus ? ` | Agent control OK` : ''));
    out(`Selected ${selected.length} test(s): ${selected.map((t) => t.id).join(', ')}`);
    if (skippedManual.length > 0) {
      out(`Skipping ${skippedManual.length} manual test(s): ${skippedManual.map((t) => t.id).join(', ')} (pass --dorico-file id=path.dorico to automate)`);
    }
    for (const w of warnings) out(`WARNING: ${w}`);

    if (opts.dryRun) {
      out(`Dorico currently has open score: ${initialStatus.hasScore ? `yes (OpenScoreID=${initialStatus.activeOpenScoreID})` : 'no'}`);
      if (opts.json) {
        process.stdout.write(JSON.stringify({
          dryRun: true,
          dorico: version,
          doricoHasOpenScore: Boolean(initialStatus.hasScore),
          selected: selected.map((t) => t.id),
          skippedManual: skippedManual.map((t) => t.id),
          warnings,
        }, null, 2) + '\n');
      }
      await dorico.disconnect();
      return 0;
    }

    if (initialStatus.hasScore) {
      if (opts.closeExisting) {
        await closeAllOpenProjects(dorico, out);
      } else {
        let layoutsInfo = '';
        try {
          const layouts = await dorico.getLayouts();
          const names = (layouts.layouts || []).map((l) => l.layoutName).slice(0, 4).join(', ');
          if (names) layoutsInfo = ` (${names})`;
        } catch {}
        process.stderr.write(
          `Error: Dorico already has an open project (OpenScoreID=${initialStatus.activeOpenScoreID}${layoutsInfo}).\n` +
          `Close open projects in Dorico first so "Activate Project for Playback" dialogs don't block the run,\n` +
          `or re-run with --close-existing to close open projects without saving.\n`
        );
        await dorico.disconnect();
        return 2;
      }
    }

    const results = [];
    let lastRunId = scoreTestState.last_run?.run_id ?? null;

    for (let idx = 0; idx < selected.length; idx++) {
      if (interrupted) break;
      const test = selected[idx];
      const isLast = idx === selected.length - 1;
      const prefix = `[${idx + 1}/${selected.length}] ${test.id}`;
      out(`\n${prefix} (${test.notes} notes, ${formatDuration(test.length_ms)})`);

      const tStart = Date.now();
      let scoreId = null;

      try {
        const { filePath, isDoricoProject } = prepareScoreFile(test, opts);
        out(`  opening ${path.basename(filePath)}...`);
        const openedStatus = await dorico.openScore(filePath);
        scoreId = openedStatus.activeOpenScoreID;
        openedScoreId = scoreId;

        // Wait for Fiddle plugin connection + Dorico audio engine sync before arming.
        const connAfterOpen = await waitForFiddleDoricoConnection(fiddle, Math.max(opts.settleMs, 4000));

        const shouldApplyTemplate =
          opts.applyTemplateMode === 'always' ||
          (opts.applyTemplateMode === 'auto' &&
            (isDoricoProject || (connAfterOpen !== null && !connAfterOpen.doricoConnected)));

        if (shouldApplyTemplate) {
          out(`  applying playback template ${opts.templateId}...`);
          await dorico.applyPlaybackTemplate(opts.templateId, scoreId);
          await waitForFiddleDoricoConnection(fiddle, Math.max(opts.settleMs, 6000));
        }

        if (opts.settleMs > 0) await sleep(opts.settleMs);

        // Arm Fiddle, play score from start, drain tail, finish & compare.
        await fiddle.armScoreTest(test.id);
        armedByUs = true;

        out(`  playing...`);
        const playMs = await dorico.playFromStart({ expectedLengthMs: test.length_ms });
        if (opts.tailMs > 0) await sleep(opts.tailMs);

        const doneState = await fiddle.finishScoreTest({ testId: test.id, previousRunId: lastRunId });
        armedByUs = false;
        const run = doneState.last_run;
        lastRunId = run.run_id ?? lastRunId;
        const elapsedMs = Date.now() - tStart;

        const sum = run.summary || {};
        const verdict = run.pass ? 'PASS' : 'FAIL';
        out(
          `  ${verdict}  ${sum.passed ?? '?'}/${sum.expected ?? test.notes} notes` +
          (sum.missing ? `, ${sum.missing} missing` : '') +
          (sum.extra ? `, ${sum.extra} extra` : '') +
          (sum.failed ? `, ${sum.failed} failed` : '') +
          `  (${formatDuration(playMs)} play, ${formatDuration(elapsedMs)} total)` +
          `  [${run.run_id}]`
        );

        if (!run.pass && Array.isArray(run.failures) && run.failures.length > 0) {
          for (const line of run.failures.slice(0, 8)) {
            out(`    - ${line}`);
          }
          if (run.failures.length > 8 || run.more_failures > 0) {
            const extraCount = (run.failures.length - Math.min(8, run.failures.length)) + (run.more_failures || 0);
            out(`    ... and ${extraCount} more (inspect with: python3 tests/score/run_report.py ${run.run_id})`);
          } else {
            out(`    inspect with: python3 tests/score/run_report.py ${run.run_id}`);
          }
        }

        results.push({
          test_id: test.id,
          run_id: run.run_id,
          pass: Boolean(run.pass),
          summary: sum,
          failures: run.failures || [],
          more_failures: run.more_failures || 0,
          play_ms: playMs,
          elapsed_ms: elapsedMs,
          path: run.path,
        });
      } catch (err) {
        if (armedByUs) {
          await fiddle.cancelScoreTest();
          armedByUs = false;
        }
        await dorico.stopPlayback();
        out(`  ERROR: ${err.message}`);
        results.push({
          test_id: test.id,
          pass: false,
          error: err.message,
        });
      } finally {
        if (scoreId !== null && !(opts.keepOpen && isLast) && !interrupted) {
          try {
            await dorico.closeProject(scoreId, { save: false });
          } catch (closeErr) {
            out(`  WARNING: failed to close score ${scoreId}: ${closeErr.message}`);
          }
          openedScoreId = null;
          await sleep(300);
        }
      }

      if (interrupted) break;
      if (opts.failFast && results.length > 0 && !results[results.length - 1].pass) {
        out('\nStopping early (--fail-fast).');
        break;
      }
    }

    if (interrupted) {
      await cleanup();
      return 130;
    }

    const passedCount = results.filter((r) => r.pass).length;
    const failedCount = results.length - passedCount;

    out('\n' + '='.repeat(60));
    out(`Score tests: ${passedCount}/${results.length} passed${failedCount > 0 ? `, ${failedCount} failed` : ''}`);
    for (const r of results) {
      const badge = r.pass ? 'PASS' : (r.error ? 'ERR ' : 'FAIL');
      let detail;
      if (r.error) {
        detail = r.error;
      } else {
        const s = r.summary || {};
        const extras = [];
        if (s.failed) extras.push(`${s.failed} failed`);
        if (s.missing) extras.push(`${s.missing} missing`);
        if (s.extra) extras.push(`${s.extra} extra`);
        const suffix = extras.length ? ` (${extras.join(', ')})` : '';
        detail = `${s.passed ?? '?'}/${s.expected ?? '?'}${suffix}  ${r.run_id}`;
      }
      out(`  ${badge}  ${r.test_id.padEnd(24)} ${detail}`);
    }

    if (opts.json) {
      process.stdout.write(JSON.stringify({
        dorico: version,
        warnings,
        passed: passedCount,
        failed: failedCount,
        total: results.length,
        results,
      }, null, 2) + '\n');
    }

    await dorico.disconnect();
    return failedCount === 0 ? 0 : 1;
  } finally {
    process.off('SIGINT', onSignal);
    process.off('SIGTERM', onSignal);
  }
}

const isMain = process.argv[1] && path.resolve(process.argv[1]) === fileURLToPath(import.meta.url);
if (isMain) {
  runCli().then(
    (code) => process.exit(code),
    (err) => {
      process.stderr.write(`Fatal error: ${err?.stack || err}\n`);
      process.exit(2);
    }
  );
}
