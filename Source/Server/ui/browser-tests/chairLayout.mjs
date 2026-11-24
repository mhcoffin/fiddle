// Optional rendered-layout regression. Build the UI first, then run with Node.
// Requires Playwright and Chrome (or set FIDDLE_TEST_BROWSER_CHANNEL).
// FIDDLE_PLAYWRIGHT_MODULE may point to an externally installed Playwright.
// Serves only the built UI on an ephemeral loopback port; no live Fiddle state.
import assert from "node:assert/strict";
import { createServer } from "node:http";
import { readFile } from "node:fs/promises";
import { createRequire } from "node:module";
import { fileURLToPath } from "node:url";
import path from "node:path";

const require = createRequire(import.meta.url);
const { chromium } = require(process.env.FIDDLE_PLAYWRIGHT_MODULE || "playwright");
const dist = fileURLToPath(new URL("../dist/", import.meta.url));
const server = createServer(async (request, response) => {
    const url = new URL(request.url, "http://localhost");
    const file = path.resolve(dist, `.${url.pathname === "/" ? "/index.html" : url.pathname}`);
    if (!file.startsWith(dist)) { response.writeHead(403).end(); return; }
    try {
        const content = await readFile(file);
        response.setHeader("Content-Type", {
            ".html": "text/html", ".js": "text/javascript", ".css": "text/css",
        }[path.extname(file)] || "application/octet-stream");
        response.end(content);
    } catch { response.writeHead(404).end(); }
});
await new Promise((resolve, reject) => {
    server.once("error", reject);
    server.listen(0, "127.0.0.1", resolve);
});

let browser;
try {
    browser = await chromium.launch({ channel: process.env.FIDDLE_TEST_BROWSER_CHANNEL || "chrome" });
    const context = await browser.newContext({ viewport: { width: 1280, height: 900 } });
    const page = await context.newPage();
    page.setDefaultTimeout(10000);
    const errors = [];
    page.on("pageerror", error => errors.push(error.message));
    async function openTool(id) {
        const tool = await context.newPage();
        tool.setDefaultTimeout(10000);
        tool.on("pageerror", error => errors.push(error.message));
        await tool.setViewportSize({ width: 1040, height: 780 });
        await tool.addInitScript(() => {
            window.fixtureMessages = [];
            window.__JUCE__ = { backend: { emitEvent: (_event, request) => window.fixtureMessages.push(request.params[0]) } };
        });
        await tool.goto(`http://127.0.0.1:${server.address().port}/?mode=${id}`);
        await tool.waitForSelector(".tool-pane");
        assert.equal(await tool.locator(".mixer-container").count(), 0);
        assert.ok(await tool.evaluate(id => window.fixtureMessages.some(m => m.type === "toolWindowReady" && m.payload[0] === id), id));
        return tool;
    }
    await page.goto(`http://127.0.0.1:${server.address().port}/`);
    await page.waitForSelector(".mixer-container");
    await page.evaluate(() => {
        const chairs = Array.from({ length: 10 }, (_, index) => ({
            id: `chair-${index}`, name: index === 1 ? "A very long orchestral chair name" : `Flute ${index + 1}`,
            family: "wind", role: "solo", port: 0, channel: index,
            ordinal: index + 1, displayOrder: index, flatIndex: index,
        }));
        const strips = chairs.flatMap((chair, index) => index === 9 ? [] :
            Array.from({ length: index === 8 ? 2 : 1 }, (_, layer) => ({
                id: `${chair.id}-${layer}`, chairId: chair.id, chairBusId: `chair:${chair.id}`, inputPort: 0,
                inputChannel: index, library: "SY WW", layerName: chair.name, family: "wind",
                isSolo: true, active: true, gainDb: 0, muted: false, soloed: false,
                pluginUid: index === 2 ? 404 : (index % 2 === 0 ? 101 : 0),
                hasPlugin: index !== 2 && index % 2 === 0,
            })));
        window.fixtureStrips = strips;
        window.fixtureChairs = chairs;
        // Every chair with layers has a chair bus: its fader, sends and output.
        window.fixtureChairBuses = chairs.slice(0, 9).map((chair) => ({
            id: `chair:${chair.id}`, role: "chair", chairId: chair.id, gainDb: 0, muted: false, soloed: false,
            directOutputBusId: "", sends: [], audio: { balance: 0, preFaderInserts: [], postFaderInserts: [] },
        }));
        window.publishChairBuses = () => window.__dispatchFromCpp({ type: "setChairBusState",
            data: structuredClone(window.fixtureChairBuses) });
        const chairBus = (id) => window.fixtureChairBuses.find((bus) => bus.id === id);
        window.fixtureMessages = [];
        window.__JUCE__ = { backend: { emitEvent: (_event, request) => {
            const message = request.params[0];
            window.fixtureMessages.push(message);
            if (message.type === "setStripBalance") {
                const [stripId, balance] = message.payload;
                const strip = window.fixtureStrips.find(s => s.id === stripId);
                strip.audio = { ...strip.audio, balance };
                queueMicrotask(() => window.__dispatchFromCpp({ type: "setStripAudioState", data: { stripId, balance } }));
            }
            if (message.type === "setGroupBusBalance") {
                const [id, balance] = message.payload;
                queueMicrotask(() => window.__dispatchFromCpp({ type: "setGroupBusState", data: [
                    { id, name: "Strings", gainDb: 0, audio: { balance } },
                ] }));
            }
            if (message.type === "updateChairSend") {
                const [busId, id, destination, gainDb, enabled] = message.payload;
                const bus = chairBus(busId);
                if (bus) {
                    bus.sends = bus.sends.map((s) => s.id === id ? { ...s, id, busId: destination, gainDb, enabled } : s);
                    queueMicrotask(window.publishChairBuses);
                }
            }
            if (message.type === "setChairSendVisible") {
                const [busId, id, showOnStrip] = message.payload;
                const bus = chairBus(busId);
                bus.sends = bus.sends.map((s) => s.id === id ? { ...s, showOnStrip } : s);
                queueMicrotask(window.publishChairBuses);
            }
            if (message.type === "setChairSendPreFader") {
                const [busId, id, preFader] = message.payload;
                const bus = chairBus(busId);
                bus.sends = bus.sends.map((s) => s.id === id ? { ...s, preFader } : s);
                queueMicrotask(window.publishChairBuses);
            }
            if (message.type === "setGroupBusGain" && chairBus(message.payload[0])) {
                chairBus(message.payload[0]).gainDb = message.payload[1];
                queueMicrotask(window.publishChairBuses);
            }
            if (message.type === "showView" && ["inspector", "audio-bank"].includes(message.payload[0]))
                queueMicrotask(() => window.__dispatchFromCpp({ type: "showMixerView", data: message.payload[0] }));
        } } };
        window.__dispatchFromCpp({ type: "setPluginList", data: [
            { uid: 101, name: "A very long sample player name", valid: true },
            { uid: 102, name: "Another player", valid: true },
            { uid: 103, name: "Invalid player", valid: false },
        ] });
        window.__dispatchFromCpp({ type: "setChairState", data: chairs });
        window.__dispatchFromCpp({ type: "setMixerState", data: strips });
        window.__dispatchFromCpp({ type: "setGroupBusState", data: [
            { id: "bus-strings", name: "Strings", gainDb: 0, muted: false, soloed: false },
        ] });
        window.publishChairBuses();
    });
    await page.waitForSelector(".channel-strip");
    await page.evaluate(() => window.__dispatchFromCpp({ type: "setMixerMeters", data: {
        stereoStrips: { "chair-0-0": [-12, -6, -30, -24, true, false] },
        stereoBuses: { "bus-strings": [-15, -10, -9, -6, false, true] },
        master: [-8, -3, -14, -9, false, false], masterPeakDb: -8,
        loudness: { valid: true, incomplete: false, seconds: 61, integrated: -18.4, shortTerm: -16.7, truePeakLeft: -1.2, truePeakRight: -.8 },
    } }));
    const stereoMeter = page.locator(".channel-strip .stereo-meter").first();
    assert.equal(await stereoMeter.locator(".meter-fill").count(), 2);
    const heights = await stereoMeter.locator(".meter-fill").evaluateAll(elements => elements.map(e => parseFloat(e.style.height)));
    assert.ok(heights[0] > heights[1], "left and right are independently displayed");
    assert.equal(await stereoMeter.locator(".clip.clipped").count(), 1);
    await stereoMeter.locator(".clip").first().click();
    assert.deepEqual(await page.evaluate(() => window.fixtureMessages.at(-1)),
        { type: "resetMeterClips", payload: ["strip", "chair-0-0"] });
    assert.equal(await stereoMeter.locator(".clip.clipped").count(), 1, "clip state comes from backend, not optimistic local clearing");
    const stripLoudness = page.getByRole("button", { name: "Open Master Audio loudness details", exact: true });
    const stripReset = page.getByRole("button", { name: "Reset loudness measurement", exact: true });
    await page.evaluate(() => { window.fixtureMessages = []; });
    await stripReset.click();
    assert.deepEqual(await page.evaluate(() => window.fixtureMessages), [{ type: "resetMasterLoudness", payload: [] }]);
    assert.equal(await page.getByRole("dialog", { name: "Master Audio", exact: true }).count(), 0,
        "strip reset does not open Master Audio");
    await stripReset.focus();
    await page.keyboard.press("Enter");
    assert.equal(await page.evaluate(() => window.fixtureMessages.filter(m => m.type === "resetMasterLoudness").length), 2,
        "strip reset supports keyboard activation");
    const masterGain = page.getByRole("spinbutton", { name: "Master gain in decibels", exact: true });
    await masterGain.fill("-1");
    await masterGain.press("Tab");
    assert.equal(await page.evaluate(() => window.fixtureMessages.filter(m => m.type === "resetMasterLoudness").length), 2,
        "Master gain changes preserve accumulated loudness history");
    await masterGain.fill("0");
    await masterGain.press("Tab");
    assert.match(await stripLoudness.innerText(), /Integrated[\s\S]*-18.4[\s\S]*Short-term[\s\S]*-16.7/);
    await stripLoudness.click();
    const masterDialog = page.getByRole("dialog", { name: "Master Audio", exact: true });
    assert.match(await masterDialog.locator(".loudness-values").innerText(), /-18.4/);
    assert.match(await masterDialog.locator(".loudness-section").innerText(), /1:01/);
    assert.equal(await masterDialog.locator(".print-section").count(), 0, "printing is no longer hidden in Master FX");
    await masterDialog.getByRole("button", { name: "Close Master Audio", exact: true }).click();
    await page.getByRole("button", { name: "View", exact: true }).click();
    await page.getByRole("button", { name: "Print Audio…", exact: true }).click();
    assert.ok(await page.evaluate(() => window.fixtureMessages.some(m => m.type === "showView" && m.payload[0] === "print")));
    await stripLoudness.click();

    // The native window loads this isolated entry point, not another mixer.
    const printPage = await context.newPage();
    printPage.on("pageerror", error => errors.push(error.message));
    await printPage.setViewportSize({ width: 760, height: 780 });
    await printPage.addInitScript(() => {
        window.fixtureMessages = [];
        window.__JUCE__ = { backend: { emitEvent: (_event, request) => window.fixtureMessages.push(request.params[0]) } };
    });
    await printPage.goto(new URL("?mode=print", page.url()).href);
    const printPane = printPage.getByRole("main", { name: "Print Audio", exact: true });
    await printPane.waitFor();
    assert.equal(await printPage.locator(".mixer-container").count(), 0);
    assert.ok(await printPage.evaluate(() => window.fixtureMessages.some(m => m.type === "requestMixPrintState")));
    assert.ok(await printPage.evaluate(() => !window.fixtureMessages.some(m => m.type === "signalReady")));
    await printPage.evaluate(() => window.__dispatchFromCpp({ type: "setMixPrintState", data: {
        armed: false, buses: [{ id: "bus-strings", name: "Strings" }],
    } }));
    const stemMode = printPane.getByRole("radio", { name: "Selected bus stems", exact: true });
    const printTail = printPane.getByRole("textbox", { name: "Tail after Stop in seconds", exact: true });
    const printTailKnob = printPane.getByRole("slider", { name: "Tail after Stop", exact: true });
    assert.equal(await printTail.inputValue(), "5.0");
    await printTailKnob.press("ArrowUp");
    assert.equal(await printTail.inputValue(), "5.5");
    await printTailKnob.press("Shift+ArrowDown");
    assert.equal(await printTail.inputValue(), "5.4");
    await printTailKnob.press("End");
    assert.equal(await printTail.inputValue(), "60.0");
    await printTailKnob.press("Home");
    assert.equal(await printTail.inputValue(), "0.0");
    await printTail.fill("8");
    await printTail.press("Tab");
    await stemMode.check();
    const masterOutput = printPane.getByRole("checkbox", { name: "Master mix (includes Master processing)", exact: true });
    const busOutput = printPane.getByRole("checkbox", { name: "Strings", exact: true });
    await busOutput.check();
    const armStems = printPane.getByRole("button", { name: "Choose folder & arm", exact: true });
    await armStems.click();
    assert.ok(await printPage.evaluate(() => window.fixtureMessages.some(m => m.type === "startStemPrint" && JSON.stringify(m.payload) === JSON.stringify([["bus-strings"], true, 8]))));
    if (process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR) {
        await printPane.locator(".print-section").scrollIntoViewIfNeeded();
        await printPage.screenshot({ path: path.join(process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR, "stem-printing.png") });
    }
    await printPage.evaluate(() => window.__dispatchFromCpp({ type: "setMixPrintState", data: {
        armed: true, recording: false, stemMode: true, includeMaster: true, busIds: ["bus-strings"], tailSeconds: 8, buses: [{ id: "bus-strings", name: "Strings" }],
        files: ["/fixture/00 Master.wav", "/fixture/01 Strings.wav"], filePath: "/fixture", fileName: "fixture",
    } }));
    assert.ok(await stemMode.isDisabled());
    assert.ok(await busOutput.isDisabled());
    assert.ok(await printTail.isDisabled());
    assert.equal(await printTailKnob.getAttribute("aria-disabled"), "true");
    assert.match(await printPane.locator(".print-status").innerText(), /2 synchronized stereo WAV files/);
    await printPane.getByRole("button", { name: "Cancel armed print", exact: true }).click();
    assert.ok(await printPage.evaluate(() => window.fixtureMessages.some(m => m.type === "stopMixPrint")));
    await printPage.evaluate(() => window.__dispatchFromCpp({ type: "setMixPrintState", data: { armed: false, buses: [{ id: "bus-strings", name: "Strings" }] } }));
    await masterOutput.uncheck();
    await busOutput.uncheck();
    assert.ok(await armStems.isDisabled(), "cannot arm zero outputs");
    await busOutput.check();
    await armStems.click();
    assert.ok(await printPage.evaluate(() => window.fixtureMessages.some(m => m.type === "startStemPrint" && JSON.stringify(m.payload) === JSON.stringify([["bus-strings"], false, 8]))));
    await printPane.getByRole("radio", { name: "Master mix", exact: true }).check();
    await printTail.fill("");
    await printTail.press("Tab");
    assert.equal(await printTail.inputValue(), "8.0", "invalid knob text restores the previous value");
    await printTail.fill("0");
    await printTail.press("Tab");
    await printPane.getByRole("button", { name: "Choose WAV & arm", exact: true }).click();
    assert.ok(await printPage.evaluate(() => window.fixtureMessages.some(m => m.type === "startMixPrint" && JSON.stringify(m.payload) === "[0]")));
    await printPage.evaluate(() => window.__dispatchFromCpp({ type: "setMixPrintState", data: {
        armed: true, recording: true, capturingTail: true, stemMode: true, includeMaster: false,
        busIds: ["bus-strings"], tailSeconds: 8, buses: [{ id: "bus-strings", name: "Strings" }],
        files: ["/fixture/01 Strings.wav"], fileName: "fixture", durationSeconds: 42,
    } }));
    assert.match(await printPane.locator(".print-status").innerText(), /Printing tail/);
    const stopsBeforeClose = await printPage.evaluate(() => window.fixtureMessages.filter(m => m.type === "stopMixPrint").length);
    await printPane.getByRole("button", { name: "Close Print Audio", exact: true }).click();
    assert.ok(await printPage.evaluate(() => window.fixtureMessages.some(m => m.type === "hidePrintWindow")));
    assert.equal(await printPage.evaluate(() => window.fixtureMessages.filter(m => m.type === "stopMixPrint").length), stopsBeforeClose);
    await printPage.evaluate(() => window.__dispatchFromCpp({ type: "setToolWindowVisible", data: false }));
    const pollsBeforeHide = await printPage.evaluate(() => window.fixtureMessages.filter(m => m.type === "requestMixPrintState").length);
    await printPage.waitForTimeout(600);
    assert.equal(await printPage.evaluate(() => window.fixtureMessages.filter(m => m.type === "requestMixPrintState").length), pollsBeforeHide);
    await printPage.evaluate(() => window.__dispatchFromCpp({ type: "setToolWindowVisible", data: true }));
    assert.ok(await printPage.evaluate(count => window.fixtureMessages.filter(m => m.type === "requestMixPrintState").length > count, pollsBeforeHide));
    assert.match(await printPane.locator(".print-status").innerText(), /Printing tail/);
    await printPage.setViewportSize({ width: 480, height: 420 });
    assert.ok(await printPage.evaluate(() => document.documentElement.scrollWidth <= window.innerWidth));
    await printPage.close();
    await masterDialog.getByRole("button", { name: "Reset measurement", exact: true }).click();
    assert.ok(await page.evaluate(() => window.fixtureMessages.some(m => m.type === "resetMasterLoudness" && m.payload.length === 0)));
    await masterDialog.getByRole("button", { name: "Clear all clip indicators", exact: true }).click();
    assert.ok(await page.evaluate(() => window.fixtureMessages.some(m => m.type === "resetMeterClips" && m.payload[0] === "all")));
    // Flood the main window with legacy debug traffic while delivering live
    // meters and exercising real controls. None of the diagnostic payloads
    // should even be read by handlers in this window mode.
    await page.evaluate(() => {
        window.debugPayloadReads = 0;
        let tick = 0;
        window.debugFlood = setInterval(() => {
            const data = { get noteData() { window.debugPayloadReads++; return { id: 1 }; }, status: "started" };
            for (let i = 0; i < 1000; ++i) {
                window.__dispatchFromCpp({ type: "updateNoteState", data });
                window.__dispatchFromCpp({ type: "pushMidiEvent", data: { type: 5, cc: 11, value: i % 128 } });
            }
            window.__dispatchFromCpp({ type: "setMixerMeters", data: {
                master: [-8, -3, -14, -9, false, false], masterPeakDb: -8,
                loudness: { valid: true, seconds: 120 + tick++, integrated: -18.4, shortTerm: -16.7, truePeakLeft: -1.2, truePeakRight: -.8 },
            } });
        }, 20);
    });
    try {
        await page.waitForFunction(() => document.querySelector('.loudness-section')?.textContent.includes('2:'));
        await masterDialog.getByRole("slider", { name: "Master output gain", exact: true }).focus();
        await page.keyboard.press("ArrowLeft");
        await masterDialog.getByRole("button", { name: "Reset measurement", exact: true }).click();
        assert.equal(await page.evaluate(() => window.debugPayloadReads), 0);
        assert.ok(await page.evaluate(() => window.fixtureMessages.some(m => m.type === "setMasterGain")));
        assert.ok(await page.evaluate(() => window.fixtureMessages.filter(m => m.type === "resetMasterLoudness").length >= 2));
    } finally {
        await page.evaluate(() => clearInterval(window.debugFlood));
    }
    if (process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR)
        await page.screenshot({ path: path.join(process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR, "master-metering.png") });
    await page.evaluate(() => window.__dispatchFromCpp({ type: "setMixerMeters", data: {
        loudness: { valid: false, incomplete: true, seconds: 61, integrated: -18.4 },
    } }));
    assert.match(await masterDialog.locator(".loudness-section").innerText(), /Measurement is incomplete/);
    assert.doesNotMatch(await masterDialog.locator(".loudness-values").innerText(), /-18.4/);
    assert.deepEqual(await stripLoudness.locator(".loudness-value").allTextContents(), ["— LUFS", "— LUFS"]);
    assert.match(await stripLoudness.getAttribute("title"), /Measurement incomplete/);
    await masterDialog.getByRole("button", { name: "Close Master Audio", exact: true }).click();
    await page.evaluate(() => window.__dispatchFromCpp({ type: "setMixerMeters", data: {
        loudness: { valid: true, seconds: 2, integrated: -19, shortTerm: null },
    } }));
    assert.deepEqual(await stripLoudness.locator(".loudness-value").allTextContents(), ["-19.0 LUFS", "— LUFS"]);
    await stripLoudness.focus();
    await page.keyboard.press("Enter");
    assert.ok(await masterDialog.isVisible(), "LUFS readout supports keyboard activation");
    await masterDialog.getByRole("button", { name: "Close Master Audio", exact: true }).click();
    await page.evaluate(() => window.__dispatchFromCpp({ type: "setMixerMeters", data: {
        loudness: { valid: true, seconds: 61, integrated: -18.4, shortTerm: -16.7 },
    } }));
    const balanceInput = page.getByRole("textbox", { name: "Flute 1 stereo balance", exact: true });
    assert.equal(await balanceInput.inputValue(), "C");
    await balanceInput.fill("L25");
    await balanceInput.press("Enter");
    assert.equal(await balanceInput.inputValue(), "L25");
    assert.deepEqual(await page.evaluate(() => window.fixtureMessages.slice(-3)), [
        { type: "beginHistoryGesture", payload: [] },
        { type: "setStripBalance", payload: ["chair-0-0", -0.25] },
        { type: "endHistoryGesture", payload: [] },
    ]);
    await balanceInput.fill("oops");
    await balanceInput.press("Enter");
    assert.equal(await balanceInput.inputValue(), "L25");
    await page.getByRole("button", { name: "Center Flute 1 stereo balance", exact: true }).click();
    assert.equal(await balanceInput.inputValue(), "C");
    const balanceKnob = page.getByRole("slider", { name: "Flute 1 stereo balance", exact: true });
    assert.equal(await balanceKnob.locator("svg path").count(), 0, "balance has no indicator ring");
    assert.equal(await balanceKnob.locator("svg line").count(), 1, "balance retains its needle");
    await balanceKnob.focus();
    await page.keyboard.press("End");
    assert.equal(await balanceInput.inputValue(), "R100");
    await page.evaluate(() => window.__dispatchFromCpp({ type: "setStripAudioState", data: { stripId: "chair-0-0", balance: -0.4 } }));
    assert.equal(await balanceInput.inputValue(), "L40", "undo/native state updates the control");
    const busBalance = page.getByRole("textbox", { name: "Strings stereo balance", exact: true });
    await busBalance.fill("50R");
    await busBalance.press("Enter");
    assert.equal(await busBalance.inputValue(), "R50");
    assert.deepEqual(await page.evaluate(() => window.fixtureMessages.slice(-3)[1]),
        { type: "setGroupBusBalance", payload: ["bus-strings", 0.5] });
    // A layer's Channel Audio has no sends: they belong to its chair. Flute 1
    // has one layer and a plain chair bus, so it has no chair strip; Channel
    // Audio opens its Chair Audio.
    assert.equal(await page.getByRole("group", { name: "Flute 1 chair", exact: true }).count(), 0);
    await page.locator(".channel-strip:not(.chair-strip) .ch-audio-fx").first().click();
    const layerAudio = page.getByRole("dialog", { name: /Channel Audio for/ });
    assert.equal(await layerAudio.getByLabel("New send destination", { exact: true }).count(), 0);
    assert.match(await layerAudio.innerText(), /feeds its chair/);
    await layerAudio.getByRole("button", { name: "Chair Audio…", exact: true }).click();
    assert.equal(await layerAudio.count(), 0, "Chair Audio replaces Channel Audio");
    // Exercise send controls through the real built Svelte UI, echoing model
    // snapshots just as the native backend does after successful commands.
    const channelAudio = page.getByRole("dialog", { name: "Audio effects for Flute 1", exact: true });
    assert.match(await channelAudio.innerText(), /Chair Audio[\s\S]*Flute 1 · feeds Master/);
    await channelAudio.getByLabel("New send destination", { exact: true }).selectOption("bus-strings");
    await channelAudio.getByRole("button", { name: "Add send", exact: true }).click();
    assert.deepEqual(await page.evaluate(() => window.fixtureMessages.at(-1)),
        { type: "addChairSend", payload: ["chair:chair-0", "bus-strings"] });
    await page.evaluate(() => {
        window.fixtureChairBuses[0].sends = [{ id: "test-send", busId: "bus-strings", gainDb: -12, enabled: true }];
        window.publishChairBuses();
    });
    const sendRow = channelAudio.locator(".send-row");
    assert.equal(await sendRow.locator(".knob svg path.value").count(), 1, "send level retains its indicator ring");
    await sendRow.getByRole("checkbox", { name: "Show on strip" }).check();
    assert.deepEqual(await page.evaluate(() => window.fixtureMessages.at(-1)),
        { type: "setChairSendVisible", payload: ["chair:chair-0", "test-send", true] });
    assert.equal(await page.locator(".promoted-send").count(), 1);
    assert.equal(await page.locator(".inst-group").first().locator(".channel-strip:not(.chair-strip) .promoted-send").count(), 1,
        "a one-layer chair without a chair strip shows its sends on the layer");
    assert.equal(await sendRow.getByLabel("Send tap", { exact: true }).inputValue(), "postFader");
    await sendRow.getByLabel("Send tap", { exact: true }).selectOption("preFader");
    assert.deepEqual(await page.evaluate(() => window.fixtureMessages.at(-1)),
        { type: "setChairSendPreFader", payload: ["chair:chair-0", "test-send", true] });
    assert.equal(await page.locator('.ch-fx-section:not(.post-fader) .promoted-send').count(), 1);
    assert.equal(await page.locator('.post-fader .promoted-send').count(), 0);
    assert.equal(await sendRow.getByLabel("Send level in dB").inputValue(), "-12.0");
    // An authoritative Undo snapshot moves the shortcut back without changing its level.
    await page.evaluate(() => {
        window.fixtureChairBuses[0].sends[0].preFader = false;
        window.publishChairBuses();
    });
    assert.equal(await sendRow.getByLabel("Send tap", { exact: true }).inputValue(), "postFader");
    assert.equal(await page.locator('.post-fader .promoted-send').count(), 1);
    await sendRow.getByRole("checkbox", { name: "Show on strip" }).uncheck();
    assert.equal(await page.locator(".promoted-sends").count(), 0);
    assert.equal(await sendRow.getByRole("checkbox", { name: "Enabled", exact: true }).isChecked(), true,
        "hiding a shortcut must not disable its send");
    await sendRow.getByRole("checkbox", { name: "Show on strip" }).check();
    await sendRow.getByLabel("Send level in dB").fill("-6");
    await sendRow.getByLabel("Send level in dB").press("Tab");
    assert.deepEqual(await page.evaluate(() => window.fixtureMessages.filter((m) => m.type === "updateChairSend").at(-1)),
        { type: "updateChairSend", payload: ["chair:chair-0", "test-send", "bus-strings", -6, true] });
    const sendKnob = sendRow.getByRole("slider", { name: "Send level", exact: true });
    assert.equal(await sendKnob.getAttribute("aria-valuenow"), "-6");
    await page.evaluate(() => { window.fixtureMessages = []; });
    const knobBox = await sendKnob.boundingBox();
    const knobX = knobBox.x + knobBox.width / 2, knobY = knobBox.y + knobBox.height / 2;
    await page.mouse.move(knobX, knobY);
    await page.mouse.down();
    await page.mouse.move(knobX, knobY - 12, { steps: 4 });
    await new Promise(resolve => setTimeout(resolve, 600)); // exceeds the backend's normal coalescing window
    await page.mouse.move(knobX, knobY - 24, { steps: 4 });
    await page.mouse.up();
    const dragMessages = await page.evaluate(() => window.fixtureMessages);
    assert.equal(dragMessages.filter((m) => m.type === "beginHistoryGesture").length, 1);
    assert.equal(dragMessages.filter((m) => m.type === "endHistoryGesture").length, 1);
    assert.equal(dragMessages.at(-1).type, "endHistoryGesture", "flush final value before closing Undo gesture");
    const normalGain = Number(await sendKnob.getAttribute("aria-valuenow"));
    assert.ok(normalGain > -6);
    // Undo/backend snapshots update both knob and readout.
    const resetSendGain = async (gainDb) => page.evaluate((gainDb) => {
        window.fixtureChairBuses[0].sends[0].gainDb = gainDb;
        window.publishChairBuses();
    }, gainDb);
    await resetSendGain(-6);
    await page.keyboard.down("Shift");
    await page.mouse.move(knobX, knobY); await page.mouse.down();
    await page.mouse.move(knobX, knobY - 24, { steps: 4 }); await page.mouse.up();
    await page.keyboard.up("Shift");
    const fineGain = Number(await sendKnob.getAttribute("aria-valuenow"));
    assert.ok(fineGain > -6 && fineGain < normalGain);
    await resetSendGain(-6);
    await sendKnob.focus();
    await page.keyboard.press("ArrowUp");
    assert.equal(await sendKnob.getAttribute("aria-valuenow"), "-5.5");
    await page.keyboard.press("Shift+ArrowDown");
    assert.equal(await sendKnob.getAttribute("aria-valuenow"), "-5.6");
    await page.keyboard.press("Home");
    assert.equal(await sendRow.getByLabel("Send level in dB").inputValue(), "−∞");
    await page.keyboard.press("End");
    assert.equal(await sendKnob.getAttribute("aria-valuenow"), "12");
    const sendText = sendRow.getByLabel("Send level in dB");
    await sendText.fill("invalid"); await sendText.press("Enter");
    assert.equal(await sendKnob.getAttribute("aria-valuenow"), "12");
    await sendText.fill("-30"); await sendText.press("Escape");
    assert.equal(await channelAudio.isVisible(), true);
    assert.equal(await sendKnob.getAttribute("aria-valuenow"), "12");
    await sendText.fill("-inf"); await sendText.press("Enter");
    assert.equal(await sendKnob.getAttribute("aria-valuenow"), "-120");
    await sendText.fill("-6"); await sendText.press("Enter");
    await page.evaluate(() => {
        window.fixtureChairBuses[0].sends[0].gainDb = -6;
        window.publishChairBuses();
    });
    await sendRow.getByRole("checkbox", { name: "Enabled" }).uncheck();
    assert.deepEqual(await page.evaluate(() => window.fixtureMessages.at(-1)),
        { type: "updateChairSend", payload: ["chair:chair-0", "test-send", "bus-strings", -6, false] });
    // Snapshot echo is authoritative, including undo/redo and deleted buses.
    await page.evaluate(() => {
        window.fixtureChairBuses[0].sends[0].enabled = false;
        window.publishChairBuses();
    });
    assert.equal(await sendRow.getByRole("checkbox", { name: "Enabled" }).isChecked(), false);
    if (process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR)
        await page.screenshot({ path: path.join(process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR, "post-fader-sends.png") });
    await sendRow.getByRole("button", { name: "Remove", exact: true }).click();
    assert.deepEqual(await page.evaluate(() => window.fixtureMessages.at(-1)),
        { type: "removeChairSend", payload: ["chair:chair-0", "test-send"] });
    await page.evaluate(() => {
        window.fixtureChairBuses[0].sends = [];
        window.publishChairBuses();
    });
    assert.equal(await sendRow.count(), 0);
    assert.equal(await page.locator(".promoted-sends").count(), 0, "no reserved band without promoted sends");
    await channelAudio.getByRole("button", { name: "Close", exact: true }).click();
    const viewButton = page.getByRole("button", { name: "View", exact: true });
    for (const width of [800, 1280]) {
        await page.setViewportSize({ width, height: 900 });
        const toolbar = await page.locator(".mixer-toolbar").evaluate(element => {
            const box = element.getBoundingClientRect();
            const controls = [...element.querySelectorAll("button")].map(button => button.getBoundingClientRect()).filter(rect => rect.width > 0 && rect.height > 0);
            return { height: box.height, right: box.right, controls: controls.map(r => ({ top: r.top, bottom: r.bottom, right: r.right })) };
        });
        assert.ok(toolbar.height <= 50, "toolbar stays in a single compact row");
        assert.ok(toolbar.controls.every(r => r.right <= toolbar.right), "toolbar controls fit the window");
        assert.ok(Math.max(...toolbar.controls.map(r => r.top)) < Math.min(...toolbar.controls.map(r => r.bottom)), "all toolbar buttons share the same row");
    }
    await viewButton.click();
    await page.getByRole("checkbox", { name: "Show library bar" }).uncheck();
    assert.equal(await page.locator(".library-chip-bar").count(), 0);
    assert.equal(await page.evaluate(() => localStorage.getItem("fiddle.mixer.showLibraryBar")), "false");
    // A new page uses the saved visibility preference.
    const reopened = await page.context().newPage();
    await reopened.goto(page.url());
    await reopened.getByRole("button", { name: "View", exact: true }).click();
    assert.equal(await reopened.getByRole("checkbox", { name: "Show library bar" }).isChecked(), false);
    await reopened.close();
    await page.getByRole("checkbox", { name: "Show library bar" }).check();
    await page.keyboard.press("Escape");
    assert.equal(await viewButton.getAttribute("aria-expanded"), "false");
    await viewButton.click();
    if (process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR)
        await page.screenshot({ path: path.join(process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR, "toolbar-view.png") });
    await page.getByRole("button", { name: "Zoom in", exact: true }).click();
    assert.equal(await page.getByRole("button", { name: "Reset zoom", exact: true }).innerText(), "110%");
    await page.getByRole("button", { name: "Reset zoom", exact: true }).click();
    await page.getByRole("button", { name: "Library Manager", exact: true }).click();
    assert.equal(await viewButton.getAttribute("aria-expanded"), "false");
    assert.deepEqual(await page.evaluate(() => window.fixtureMessages.at(-1)),
        { type: "showView", payload: ["library-manager"] });
    const audioBankToggle = page.locator(".bank .header-toggle");
    // A closed audio bank behaves like a closed orchestral section: narrow,
    // contained label/count, and a button extending to the bottom of the bar.
    const familyTab = page.locator(".folder-tab").first();
    await familyTab.click();
    for (const zoom of ["100%", "150%"]) {
        await page.locator(".mixer-container").evaluate((element, zoom) => { element.style.zoom = zoom; }, zoom);
        await audioBankToggle.click();
        await audioBankToggle.scrollIntoViewIfNeeded();
        const geometry = await audioBankToggle.evaluate(button => {
            const box = element => {
                const r = element.getBoundingClientRect();
                return { left: r.left, right: r.right, top: r.top, bottom: r.bottom, width: r.width };
            };
            return { button: box(button), bank: box(button.closest(".bank")),
                family: box(document.querySelector(".folder-tab-collapsed")),
                children: [...button.children].map(box) };
        });
        assert.ok(Math.abs(geometry.button.width - geometry.family.width) <= 1,
            `${zoom}: collapsed audio tab matches orchestral tab width: ${JSON.stringify(geometry)}`);
        assert.ok(Math.abs(geometry.button.top - geometry.bank.top) <= 1 &&
            Math.abs(geometry.button.bottom - geometry.bank.bottom) <= 1,
            `${zoom}: entire collapsed bar is a button`);
        for (const child of geometry.children)
            assert.ok(child.left >= geometry.button.left && child.right <= geometry.button.right &&
                child.top >= geometry.button.top && child.bottom <= geometry.button.bottom,
                `${zoom}: label and count stay inside the collapsed bar`);
        if (process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR)
            await page.screenshot({ path: path.join(process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR, `audio-bank-collapsed-${zoom}.png`) });
        await page.mouse.click((geometry.button.left + geometry.button.right) / 2, geometry.button.bottom - 12);
        assert.equal(await audioBankToggle.getAttribute("aria-expanded"), "true", "bottom of bar expands it");
        await audioBankToggle.click();
        const rect = await audioBankToggle.boundingBox();
        await page.mouse.click(rect.x + rect.width / 2, rect.y + rect.height / 2);
        assert.equal(await audioBankToggle.getAttribute("aria-expanded"), "true", "middle of bar expands it");
    }
    await page.locator(".mixer-container").evaluate(element => { element.style.zoom = ""; });
    await familyTab.click();
    await audioBankToggle.click();
    assert.equal(await audioBankToggle.getAttribute("aria-expanded"), "false");
    await viewButton.click();
    await page.getByRole("button", { name: "Audio Buses & Master", exact: true }).click();
    assert.equal(await audioBankToggle.getAttribute("aria-expanded"), "true");
    await viewButton.click();
    await page.getByRole("button", { name: "Layer Inspector", exact: true }).click();
    await page.getByRole("button", { name: "Close inspector", exact: true }).click();
    const sizes = [];
    for (const size of ["compact", "comfortable", "large"]) {
        await viewButton.click();
        await page.locator("#strip-size-select").selectOption(size);
        await page.keyboard.press("Escape");
        await page.evaluate(() => new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(resolve))));
        const measured = await page.evaluate(() => ({
            scrollWidth: document.querySelector(".console").scrollWidth,
            sectionTabHeight: document.querySelector(".folder-tab:not(.folder-tab-collapsed)").getBoundingClientRect().height,
            audioTabHeight: document.querySelector(".bank > .header").getBoundingClientRect().height,
            audioHeaderHeights: [...document.querySelectorAll(".bank .bus-header")].map(header => header.getBoundingClientRect().height),
            groups: [...document.querySelectorAll(".inst-group")].map(group => {
                const rect = group.getBoundingClientRect();
                const header = group.querySelector(".bridge-header");
                const children = [...group.querySelectorAll(".channel-strip, .empty-chair")];
                return {
                    width: rect.width,
                    contentWidth: children.reduce((sum, child) => sum + child.getBoundingClientRect().width, 0),
                    headerHeight: header.getBoundingClientRect().height,
                    headerOverflow: header.scrollWidth - header.clientWidth,
                    faderTops: [...group.querySelectorAll(".fader-track")].map(track => track.getBoundingClientRect().top),
                    faderBottoms: [...group.querySelectorAll(".fader-track")].map(track => track.getBoundingClientRect().bottom),
                    buttonFits: (() => {
                        const button = group.querySelector(".bridge-add-layer").getBoundingClientRect();
                        return button.left >= rect.left && button.right <= rect.right;
                    })(),
                    addLayerText: group.querySelector(".bridge-add-layer").textContent.trim(),
                    // The chair's output sits in the header, left of "+".
                    output: (() => {
                        const select = group.querySelector(".bridge-output");
                        if (!select) return null;
                        const box = select.getBoundingClientRect();
                        const button = group.querySelector(".bridge-add-layer").getBoundingClientRect();
                        // The selected bus name fits in full, after the arrow
                        // (dropped in compact headers) and before the caret.
                        const style = getComputedStyle(select);
                        const context = document.createElement("canvas").getContext("2d");
                        context.font = `${style.fontWeight} ${style.fontSize} ${style.fontFamily}`;
                        const room = select.clientWidth - parseFloat(style.paddingLeft) - parseFloat(style.paddingRight);
                        return { width: box.width, height: box.height,
                            fits: box.left >= rect.left && box.right <= button.left,
                            text: select.selectedOptions[0]?.text,
                            textWidth: context.measureText(select.selectedOptions[0]?.text || "").width, room,
                            textFits: context.measureText(select.selectedOptions[0]?.text || "").width <= room };
                    })(),
                };
            }),
            audioFaders: [...document.querySelectorAll(".bank .channel")].map(channel => {
                const track = channel.querySelector(".fader-track").getBoundingClientRect();
                return {
                    name: channel.closest(".bus-group").querySelector(".identity strong").textContent,
                    top: track.top,
                    bottom: track.bottom,
                };
            }),
        }));
        console.log(`${size}: single chair ${measured.groups[0].width}px; multi-layer chair ${measured.groups[8].width}px; total scroll width ${measured.scrollWidth}px`);
        sizes.push(measured);
        for (const group of measured.groups) {
            assert.ok(Math.abs(group.width - group.contentWidth - 2) <= 1,
                `${size}: chair width must follow strips, not header content`);
            assert.ok(group.headerOverflow <= 1, `${size}: header must not overflow`);
            assert.ok(group.buttonFits, `${size}: Add Layer button must fit`);
            assert.equal(group.addLayerText, "+");
        }
        assert.ok(Math.abs(measured.groups[8].output.width - measured.groups[0].output.width) <= 1,
            `${size}: a multi-layer chair's output is as wide as a one-layer chair's (${measured.groups[8].output.width}, ${measured.groups[0].output.width})`);
        for (const [index, group] of measured.groups.entries()) {
            if (index === 9) { assert.equal(group.output, null, "an empty chair has no output"); continue; }
            assert.ok(group.output?.fits, `${size}: chair ${index} output fits its header`);
            if (group.output.text === "Master")
                assert.ok(group.output.textFits, `${size}: chair ${index} shows "Master" in full: ${JSON.stringify(group.output)}`);
            assert.ok(group.output.width >= 44, `${size}: chair ${index} output is wide enough to read (${group.output.width}px)`);
            assert.equal(group.output.height, 28);
        }
        const heights = measured.groups.map(group => group.headerHeight);
        assert.ok(Math.max(...heights) - Math.min(...heights) <= 1, "headers must align");
        assert.ok(Math.abs(measured.sectionTabHeight - measured.audioTabHeight) <= 1,
            `section tabs must match: ${measured.sectionTabHeight}, ${measured.audioTabHeight}`);
        assert.ok(Math.max(...heights, ...measured.audioHeaderHeights) - Math.min(...heights, ...measured.audioHeaderHeights) <= 1,
            `strip headers must match: ${[...heights, ...measured.audioHeaderHeights].join(", ")}`);
        const tops = measured.groups.flatMap(group => group.faderTops);
        const allTops = [...tops, ...measured.audioFaders.map(fader => fader.top)];
        const bottoms = measured.groups.flatMap(group => group.faderBottoms);
        const allBottoms = [...bottoms, ...measured.audioFaders.map(fader => fader.bottom)];
        console.log(`${size}: fader spans ${measured.audioFaders.map(fader => `${fader.name} ${fader.top}-${fader.bottom}`).join(", ")}; layers ${Math.min(...tops)}-${Math.max(...bottoms)}`);
        assert.ok(Math.max(...allTops) - Math.min(...allTops) <= 1,
            `all fader tops must align: ${allTops.join(", ")}`);
        const loudnessFits = await stripLoudness.evaluate(button => {
            const rect = button.getBoundingClientRect();
            const strip = button.closest(".channel").getBoundingClientRect();
            return rect.left >= strip.left && rect.right <= strip.right &&
                [...button.querySelectorAll(".loudness-label, .loudness-value")].every(element => {
                    const r = element.getBoundingClientRect();
                    return r.left >= rect.left && r.right <= rect.right && r.top >= rect.top && r.bottom <= rect.bottom;
                });
        });
        assert.ok(loudnessFits, `${size}: LUFS labels and digits fit the unchanged Master strip`);
        assert.ok(await stripReset.evaluate(button => {
            const rect = button.getBoundingClientRect();
            const row = button.closest(".master-loudness-row").getBoundingClientRect();
            const readings = button.previousElementSibling.getBoundingClientRect();
            return rect.left >= readings.right && rect.right <= row.right && rect.top >= row.top && rect.bottom <= row.bottom;
        }), `${size}: reset fits beside the LUFS readings without overlap`);
        if (process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR) {
            await page.screenshot({ path: path.join(process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR, `${size}.png`) });
        }
        assert.ok(Math.max(...allBottoms) - Math.min(...allBottoms) <= 1,
            `all fader bottoms must align: ${allBottoms.join(", ")}`);
        const firstChair = page.locator(".inst-group").first();
        const firstStrip = firstChair.locator(".channel-strip:not(.chair-strip)");
        // Flute 1 has one layer and a plain chair bus: no chair strip.
        assert.equal(await firstChair.locator(".chair-strip").count(), 0, `${size}: a plain one-layer chair has no chair strip`);
        const multiChair = page.locator(".inst-group").nth(8);
        const multiChairStrip = multiChair.locator(".chair-strip");
        const balanceFits = await firstStrip.evaluate(strip => {
            const rect = strip.getBoundingClientRect();
            return [...strip.querySelectorAll(".balance-control button, .balance-control input, .balance-control .knob")]
                .every(control => { const r = control.getBoundingClientRect(); return r.left >= rect.left && r.right <= rect.right; });
        });
        assert.ok(balanceFits, `${size}: balance controls fit the strip`);
        // The chair strip is one layer-strip wide, right of its layers, and
        // its level, lock and output fit at every size.
        const chairGeometry = await multiChair.evaluate(group => {
            const layer = [...group.querySelectorAll(".channel-strip:not(.chair-strip)")].at(-1).getBoundingClientRect();
            const chair = group.querySelector(".chair-strip");
            const box = chair.getBoundingClientRect();
            const inside = selector => [...chair.querySelectorAll(selector)].every(element => {
                const r = element.getBoundingClientRect();
                return r.left >= box.left - 0.5 && r.right <= box.right + 0.5;
            });
            return { layerWidth: layer.width, chairWidth: box.width, right: box.left >= layer.right - 1,
                fits: inside(".ch-chair-gain-row > *, .balance-control .knob, .ms-btn"),
                blankBottom: chair.querySelector(".ch-chair-bottom-blank").getBoundingClientRect().height,
                details: group.querySelector(".ch-details-btn").getBoundingClientRect().height };
        });
        assert.ok(Math.abs(chairGeometry.layerWidth - chairGeometry.chairWidth) <= 1, `${size}: chair strip is one layer wide`);
        assert.ok(chairGeometry.right, `${size}: chair strip is right of its layers`);
        assert.ok(chairGeometry.fits, `${size}: chair controls fit the chair strip`);
        assert.equal(chairGeometry.blankBottom, chairGeometry.details, `${size}: the chair strip's blank row matches Edit details`);
        assert.match(await multiChairStrip.locator(".ch-strip-identity").innerText(), /Flute 9\s*Chair/i);
        assert.equal(await firstStrip.getByText("Flute 1", { exact: true }).count(), 0,
            "chair name must not be repeated as a patch label");
        assert.equal(await firstStrip.locator(".ch-strip-identity").innerText(), "SY WW");
        assert.equal(await firstStrip.locator(".ch-instrument-summary select").count(), 0);
        await firstStrip.getByRole("button", { name: "Edit VSTi", exact: true }).click();
        assert.deepEqual(await page.evaluate(() => window.fixtureMessages.at(-1)),
            { type: "toggleStripEditor", payload: ["chair-0-0"] });
        await page.evaluate(() => window.__dispatchFromCpp({ type: "setInstrumentEditorState",
            data: { stripId: "chair-0-0", editorOpen: true } }));
        const hideButton = firstStrip.getByRole("button", { name: "Hide VSTi", exact: true });
        await hideButton.click();
        assert.deepEqual(await page.evaluate(() => window.fixtureMessages.at(-1)),
            { type: "toggleStripEditor", payload: ["chair-0-0"] });
        await page.evaluate(() => window.__dispatchFromCpp({ type: "setInstrumentEditorState",
            data: { stripId: "chair-0-0", editorOpen: false } }));
        await firstStrip.getByRole("button", { name: "Edit VSTi", exact: true }).waitFor();
        // Native-window close notifications use the same authoritative state.
        await page.evaluate(() => {
            for (const editorOpen of [true, false])
                window.__dispatchFromCpp({ type: "setInstrumentEditorState",
                    data: { stripId: "chair-0-0", editorOpen } });
        });
        await firstStrip.getByRole("button", { name: "Edit VSTi", exact: true }).waitFor();
        assert.equal(await page.locator(".save-btn").isDisabled(), true,
            "editor visibility must not enable Save");
        const controlHeights = await firstChair.evaluate(group => ({
            vst: group.querySelector(".ch-instrument-summary button").getBoundingClientRect().height,
            fx: group.querySelector(".ch-audio-fx").getBoundingClientRect().height,
            details: group.querySelector(".ch-details-btn").getBoundingClientRect().height,
        }));
        assert.equal(controlHeights.vst, 32);
        assert.equal(controlHeights.fx, 24, "FX management uses a compact header button");
        assert.equal(controlHeights.details, controlHeights.vst);
        // Every layer has the MIDI FX band (docs/lua-scripts.md), then its audio FX.
        assert.deepEqual(await firstStrip.locator('.ch-section-title').allTextContents(),
            [size === "compact" ? "MIDI" : "MIDI FX", 'Pre-fader', 'Post-fader'], "layers have no Output row");
        assert.deepEqual(await multiChairStrip.locator('.ch-section-title').allTextContents(), ['Pre-fader', 'Post-fader']);
        const headingsFit = await firstStrip.locator('.ch-section-heading').evaluateAll((headings) => headings.every((heading) => {
            const text = heading.querySelector('.ch-section-title').getBoundingClientRect();
            const button = heading.querySelector('button').getBoundingClientRect();
            return text.right <= button.left + 1;
        }));
        assert.ok(headingsFit, `${size}: labels and settings buttons do not overlap`);

        const secondStrip = page.locator(".inst-group").nth(1).locator(".channel-strip:not(.chair-strip)");
        const selector = secondStrip.getByRole("combobox", { name: "Choose VSTi" });
        assert.equal(await selector.inputValue(), "0", "empty player must display a prompt, not a blank selection");
        assert.match(await selector.locator("option:checked").innerText(), /VSTi/);
        assert.equal(await selector.locator('option[value="103"]').count(), 0);
        await selector.selectOption("102");
        assert.deepEqual(await page.evaluate(() => window.fixtureMessages.at(-1)),
            { type: "setStripPlugin", payload: ["chair-1-0", 102] });
        // Simulate the normal server acknowledgement, then verify selector -> editor.
        await page.evaluate(() => window.__dispatchFromCpp({ type: "setMixerState",
            data: window.fixtureStrips.map(strip => strip.id === "chair-1-0"
                ? { ...strip, hasPlugin: true, pluginUid: 102 } : strip) }));
        await secondStrip.getByRole("button", { name: "Edit VSTi", exact: true }).waitFor();
        const missing = page.locator(".inst-group").nth(2).getByRole("combobox", { name: "Choose VSTi" });
        assert.equal(await missing.inputValue(), "404", "retain unavailable instrument identity");
        await page.evaluate(() => window.__dispatchFromCpp({ type: "setMixerState", data: window.fixtureStrips }));

        const controlsFit = await page.locator(".ch-instrument-summary").evaluateAll(rows => rows.every(row => {
            const box = row.getBoundingClientRect();
            const control = row.firstElementChild.getBoundingClientRect();
            return control.left >= box.left && control.right <= box.right + 1
                && control.top >= box.top && control.bottom <= box.bottom + 1;
        }));
        assert.ok(controlsFit, `${size}: VSTi buttons/selectors must fit without overlap`);
        await page.getByRole("button", { name: "Add a layer to Flute 1", exact: true }).click();
        const picker = page.getByRole("dialog", { name: "Add layer to Flute 1", exact: true });
        await picker.waitFor({ state: "visible" });
        await picker.getByRole("button", { name: "Cancel", exact: true }).click();
        await picker.waitFor({ state: "hidden" });
    }
    assert.ok(sizes[0].scrollWidth < sizes[1].scrollWidth);
    assert.ok(sizes[1].scrollWidth < sizes[2].scrollWidth);
    // Uneven promoted-send counts must never offset layer, chair, bus or Master
    // faders. Long lists scroll within the band rather than taking more height.
    await page.evaluate(() => {
        const buses = ["bus-strings", "bus-hall", "bus-delay", "bus-pre-a", "bus-pre-b", "bus-pre-c"].map((id, i) => ({
            id, name: i === 0 ? "Strings" : i === 1 ? "A very long hall reverb destination" : "Delay", gainDb: 0,
        }));
        window.__dispatchFromCpp({ type: "setGroupBusState", data: buses });
        window.fixtureChairBuses[0].sends = buses.map((bus, i) => ({
            id: `promoted-${i}`, busId: bus.id, gainDb: -12, enabled: i !== 1, showOnStrip: true, preFader: i >= 3,
        }));
        window.fixtureStrips[0].audio = {
            insertCount: 2,
            preFaderInserts: [{ id: "pre-eq", name: "Pre EQ", status: "loaded" }],
            postFaderInserts: [{ id: "post-comp", name: "Post compressor", status: "loaded" }],
        };
        window.fixtureStrips[1].audio = {
            preFaderInserts: Array.from({ length: 12 }, (_, i) => ({ id: `bypassed-${i}`, name: `Bypassed FX ${i}`, status: 'loaded', bypassed: true })),
        };
        window.fixtureStrips[2].audio = {
            preFaderInserts: [{ id: 'missing-fx', name: 'Missing FX', status: 'missing', bypassed: false }],
        };
        window.fixtureChairBuses[8].sends = [
            { id: "one-send", busId: buses[0].id, gainDb: -18, enabled: true, showOnStrip: true, preFader: true },
        ];
        window.__dispatchFromCpp({ type: "setMixerState", data: window.fixtureStrips });
        window.publishChairBuses();
    });
    for (const size of ["compact", "comfortable", "large"]) {
        await viewButton.click(); await page.locator("#strip-size-select").selectOption(size);
        await page.keyboard.press("Escape");
        const geometry = await page.evaluate(() => {
            const tracks = [...document.querySelectorAll(".fader-track")].map((e) => e.getBoundingClientRect());
            const sends = document.querySelector(".post-fader .promoted-sends");
            // Flute 1 has no chair strip, so its layer strip shows its sends.
            const strip = sends.closest(".channel-strip");
            const pre = strip.querySelector('.ch-fx-section:not(.post-fader)');
            const post = strip.querySelector('.ch-fx-section.post-fader');
            const label = sends.querySelector('.destination').getBoundingClientRect();
            const knob = sends.querySelector('.knob-control').getBoundingClientRect();
            const dial = sends.querySelector('.knob').getBoundingClientRect();
            const readout = sends.querySelector('.readout').getBoundingClientRect();
            return { tops: tracks.map((r) => r.top), bottoms: tracks.map((r) => r.bottom),
                bandHeight: sends.clientHeight, scrollHeight: sends.scrollHeight,
                layerShowsSends: !strip.classList.contains('chair-strip'),
                ordered: strip.querySelector('.ch-instrument-section').getBoundingClientRect().bottom <= pre.getBoundingClientRect().top
                    && pre.getBoundingClientRect().bottom <= post.getBoundingClientRect().top
                    && post.getBoundingClientRect().bottom <= strip.querySelector('.balance-control').getBoundingClientRect().top
                    && strip.querySelector('.ch-mute-solo').getBoundingClientRect().bottom <= strip.querySelector('.ch-details-btn').getBoundingClientRect().top,
                sendsInPost: post.contains(sends),
                preSendCount: pre.querySelectorAll('.promoted-send').length,
                preBandHeight: pre.querySelector('.promoted-sends').clientHeight,
                horizontal: label.right <= knob.left && label.bottom > knob.top,
                horizontalReadout: dial.right <= readout.left && Math.abs((dial.top + dial.bottom - readout.top - readout.bottom) / 2) <= 1,
                dialWidth: dial.width,
                arrow: sends.querySelector('.send-arrow')?.textContent,
                sectionTops: [...document.querySelectorAll('.channel-strip')].map((s) => [
                    s.querySelector('.ch-fx-section').getBoundingClientRect().top,
                    s.querySelector('.post-fader').getBoundingClientRect().top,
                    s.querySelector('.balance-control').getBoundingClientRect().top,
                    s.querySelector('.ch-mute-solo').getBoundingClientRect().top,
                    s.querySelector('.ch-chair-bottom-blank, .ch-details-btn').getBoundingClientRect().top,
                ]),
                fieldsFit: [...document.querySelectorAll(".promoted-sends .knob-control")].every((control) => {
                    const a = control.getBoundingClientRect(), b = control.closest(".promoted-sends").getBoundingClientRect();
                    return a.left >= b.left - 1 && a.right <= b.right + 1;
                }) };
        });
        assert.ok(Math.max(...geometry.tops) - Math.min(...geometry.tops) <= 1, `${size}: promoted fader tops align`);
        assert.ok(Math.max(...geometry.bottoms) - Math.min(...geometry.bottoms) <= 1, `${size}: promoted fader bottoms align`);
        assert.equal(geometry.bandHeight, size === "large" ? 72 : 104);
        assert.ok(geometry.layerShowsSends, `${size}: Flute 1's sends are on its layer strip`);
        assert.ok(geometry.ordered, `${size}: VSTi row, pre FX, post FX, balance … details order`);
        assert.ok(geometry.sendsInPost, `${size}: promoted sends are inside post-fader effects`);
        assert.equal(geometry.preSendCount, 3, `${size}: pre-fader sends are in the pre-fader section`);
        assert.equal(geometry.preBandHeight, geometry.bandHeight);
        assert.equal(geometry.horizontal, size === "large", `${size}: use horizontal send layout when space permits`);
        assert.ok(geometry.horizontalReadout, `${size}: knob and readout are side by side`);
        assert.equal(geometry.dialWidth, 26);
        assert.equal(geometry.arrow, "→");
        const headings = page.locator('.channel-strip:not(.chair-strip) .ch-fx-section:not(.post-fader) .ch-section-heading');
        const chairHeadings = page.locator('.chair-strip .ch-fx-section:not(.post-fader) .ch-section-heading');
        assert.equal(await headings.nth(0).locator('.ch-insert-count').innerText(), size === 'compact' ? '1' : '1 FX');
        assert.equal(await headings.nth(1).locator('.ch-insert-count').innerText(), size === 'compact' ? '12' : '12 FX');
        assert.equal(await headings.nth(0).locator('.ch-insert-count.active').count(), 1);
        assert.equal(await headings.nth(1).locator('.ch-insert-count.active').count(), 0);
        assert.match(await headings.nth(1).locator('button').getAttribute('aria-label'), /12 inserts, all bypassed/);
        assert.equal(await headings.nth(2).locator('.ch-insert-count.active').count(), 0, 'missing is not active');
        assert.equal(await chairHeadings.count(), 1, 'only Flute 9 has a chair strip');
        assert.equal(await chairHeadings.nth(0).locator('.ch-insert-count').count(), 0, 'sends alone do not count as inserts');
        assert.match(await chairHeadings.nth(0).locator('button').getAttribute('title'), /0 inserts, 1 send/);
        assert.match(await headings.nth(0).locator('button').getAttribute('title'), /1 insert, 1 active, 3 chair sends/);
        assert.ok(await headings.evaluateAll((rows) => rows.every((row) => {
            const text = row.querySelector('.ch-section-title').getBoundingClientRect();
            const button = row.querySelector('button').getBoundingClientRect();
            const bounds = row.closest('.ch-fx-section').getBoundingClientRect();
            const badge = row.querySelector('.ch-insert-count')?.getBoundingClientRect();
            return text.right <= button.left + 1 && button.right <= bounds.right + 1
                && (!badge || badge.right <= bounds.right + 1);
        })), `${size}: insert counts fit without overlapping headings`);
        for (let section = 0; section < 5; ++section) {
            const tops = geometry.sectionTops.map((s) => s[section]);
            assert.ok(Math.max(...tops) - Math.min(...tops) <= 1, `${size}: section ${section} aligns across layers and chairs`);
        }
        if (size === "large") {
            assert.equal(await page.locator('.ch-fx-section:not(.post-fader) .ch-fx-summary-name').first().innerText(), "Pre EQ");
            assert.equal(await page.locator('.post-fader .ch-fx-summary-name').first().innerText(), "Post compressor");
            await page.getByRole('button', { name: 'Edit Pre EQ', exact: true }).click();
            assert.deepEqual(await page.evaluate(() => window.fixtureMessages.at(-1)),
                { type: 'toggleStripInsertEditor', payload: ['chair-0-0', 'pre-eq'] });
            await page.locator('.post-fader .ch-fx-summary-actions').first().getByRole('button', { name: 'Bypass', exact: true }).click();
            assert.deepEqual(await page.evaluate(() => window.fixtureMessages.at(-1)),
                { type: 'setStripInsertBypassed', payload: ['chair-0-0', 'post-comp', true] });
            assert.ok(await page.locator('.ch-fx-summary').evaluateAll((summaries) => summaries.every((summary) => {
                const row = summary.querySelector('.ch-fx-summary-row');
                return !row || row.getBoundingClientRect().bottom <= summary.getBoundingClientRect().bottom + 1;
            })), "large: the first insert and its edit/bypass buttons fit without clipping");
        }
        assert.ok(geometry.scrollHeight > geometry.bandHeight);
        assert.ok(geometry.fieldsFit, `${size}: compact knob readouts fit`);
        if (process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR)
            await page.screenshot({ path: path.join(process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR, `promoted-${size}.png`) });
    }
    // Live rack updates (including Undo) update the indicator without a hover.
    await page.evaluate(() => window.__dispatchFromCpp({ type: 'setStripAudioState', data: {
        stripId: 'chair-0-0', preFaderInserts: [{ id: 'pre-eq', name: 'Pre EQ', status: 'loaded', bypassed: true }],
    } }));
    assert.equal(await page.locator('.channel-strip').first().locator('.ch-fx-section:not(.post-fader) .ch-insert-count.active').count(), 0);
    await page.evaluate(() => window.__dispatchFromCpp({ type: 'setStripAudioState', data: { stripId: 'chair-0-0', preFaderInserts: [] } }));
    assert.equal(await page.locator('.channel-strip').first().locator('.ch-fx-section:not(.post-fader) .ch-insert-count').count(), 0);
    const promoted = page.locator(".post-fader .promoted-sends").first();
    await promoted.getByRole("slider", { name: "Send to Strings", exact: true }).press("ArrowUp");
    assert.equal(await promoted.getByRole("slider", { name: "Send to Strings", exact: true }).getAttribute("aria-valuenow"), "-11.5");
    assert.equal(await promoted.locator(".promoted-send").count(), 3, "editing the gain preserves promotion");
    // A bus rename updates the promoted destination immediately.
    await page.evaluate(() => window.__dispatchFromCpp({ type: "setGroupBusState", data: [
        { id: "bus-strings", name: "Renamed return", gainDb: 0 },
        { id: "bus-hall", name: "Hall", gainDb: 0 }, { id: "bus-delay", name: "Delay", gainDb: 0 },
    ] }));
    assert.equal(await promoted.locator(".destination").first().innerText(), "Renamed return");
    await page.evaluate(() => {
        window.fixtureStrips.forEach((s) => { delete s.audio; });
        window.fixtureChairBuses.forEach((bus) => { bus.sends = []; });
        window.__dispatchFromCpp({ type: "setMixerState", data: window.fixtureStrips });
        window.publishChairBuses();
        window.__dispatchFromCpp({ type: "setGroupBusState", data: [
            { id: "bus-strings", name: "Strings", gainDb: 0, muted: false, soloed: false },
        ] });
    });
    // Selecting a chair strip selects the chair; a selected layer stands for
    // its chair. A selected chair's Output, in its header, routes every
    // selected chair.
    const routedChair = page.locator(".inst-group").nth(8);
    const cmdClick = (locator) => locator.evaluate(element => element.dispatchEvent(new MouseEvent("click", {
        bubbles: true, metaKey: true,
    })));
    await page.locator(".inst-group").nth(1).locator(".channel-strip:not(.chair-strip) .select-bar-top").click();
    await cmdClick(page.locator(".inst-group").nth(2).locator(".channel-strip:not(.chair-strip) .select-bar-top"));
    await cmdClick(routedChair.locator(".chair-strip .select-bar-top"));
    await cmdClick(routedChair.locator(".channel-strip:not(.chair-strip) .select-bar-top").first());
    assert.match(await page.locator(".selection-badge").innerText(), /^4 selected\s*×$/);
    assert.match(await routedChair.locator(".bridge-output").getAttribute("title"), /all 3 selected chairs/);
    assert.match(await page.locator(".inst-group").nth(1).locator(".bridge-output").getAttribute("title"), /all 3 selected chairs/,
        "a chair selected through its layer routes the selection too");
    await page.evaluate(() => { window.fixtureMessages = []; });
    await routedChair.locator(".bridge-output").selectOption("bus-strings");
    const routeMessage = await page.evaluate(() => window.fixtureMessages.at(-1));
    assert.equal(routeMessage.type, "setChairsOutput");
    assert.deepEqual(JSON.parse(routeMessage.payload[0]), ["chair:chair-1", "chair:chair-2", "chair:chair-8"]);
    assert.equal(routeMessage.payload[1], "bus-strings");
    // An unselected chair routes alone; selected layers don't make it a group edit.
    await page.locator(".inst-group").nth(3).locator(".bridge-output").selectOption("bus-strings");
    assert.deepEqual(await page.evaluate(() => window.fixtureMessages.at(-1)),
        { type: "setChairOutput", payload: ["chair:chair-3", "bus-strings"] });
    // The bank counts chairs, not layers: chair 8 has two layers.
    await page.evaluate(() => {
        for (const id of ["chair:chair-1", "chair:chair-2", "chair:chair-8"])
            window.fixtureChairBuses.find((bus) => bus.id === id).directOutputBusId = "bus-strings";
        window.fixtureChairBuses[0].sends = [{ id: "s", busId: "bus-strings", gainDb: -12, enabled: true }];
        window.publishChairBuses();
    });
    assert.equal(await page.locator(".bank .bus-header span").first().innerText(), "3 direct · 1 sends");
    assert.equal(await routedChair.locator(".bridge-output option:checked").innerText(), "Strings");
    assert.equal(await page.locator(".inst-group").nth(0).locator(".bridge-output option:checked").innerText(), "Master");
    await page.evaluate(() => {
        window.fixtureChairBuses.forEach((bus) => { bus.directOutputBusId = ""; bus.sends = []; });
        window.publishChairBuses();
    });
    await routedChair.locator(".chair-strip .select-bar-top").click();
    await routedChair.locator(".chair-strip .select-bar-top").click({ modifiers: ["Meta"] });
    // Deselecting: click the lone selected strip again, the toolbar badge, or
    // the console's empty space (a chair's name). Controls keep the selection.
    const loneBar = routedChair.locator(".chair-strip .select-bar-top");
    const badge = page.locator(".selection-badge");
    await loneBar.click();
    assert.match(await badge.innerText(), /^1 selected\s*×$/);
    await loneBar.click();
    assert.equal(await badge.count(), 0, "a second click deselects the lone selected strip");
    await loneBar.click();
    await badge.click();
    assert.equal(await badge.count(), 0, "the badge clears the selection");
    await loneBar.click();
    await routedChair.locator(".bridge-output").evaluate((select) => select.click());
    assert.equal(await badge.count(), 1, "the output selector keeps the selection");
    await routedChair.locator(".bridge-label").click();
    assert.equal(await badge.count(), 0, "a click on a chair's name clears the selection");
    // The chair fader is the chair bus gain: it never rewrites layer gains.
    await page.evaluate(() => { window.fixtureMessages = []; });
    const chairLevel = routedChair.getByRole("spinbutton", { name: "Flute 9 chair level in decibels", exact: true });
    await chairLevel.fill("-4.5");
    await chairLevel.press("Tab");
    assert.deepEqual(await page.evaluate(() => window.fixtureMessages.filter((m) => !/HistoryGesture$/.test(m.type))),
        [{ type: "setGroupBusGain", payload: ["chair:chair-8", -4.5] }]);
    assert.equal(await chairLevel.inputValue(), "-4.5");
    await routedChair.getByRole("slider", { name: "Flute 9 chair level", exact: true }).dblclick();
    assert.deepEqual(await page.evaluate(() => window.fixtureMessages.at(-1)),
        { type: "setGroupBusGain", payload: ["chair:chair-8", 0] });
    // Chair mute and solo address the chair bus; a muted chair dims its layers.
    await routedChair.getByRole("button", { name: "Mute Flute 9 chair", exact: true }).click();
    assert.deepEqual(await page.evaluate(() => window.fixtureMessages.at(-1)),
        { type: "setGroupBusMute", payload: ["chair:chair-8", true] });
    await page.evaluate(() => { window.fixtureChairBuses[8].muted = true; window.publishChairBuses(); });
    assert.equal(await routedChair.locator(".channel-strip.suppressed").count(), 3);
    await page.evaluate(() => { window.fixtureChairBuses[8].muted = false; window.fixtureChairBuses[0].soloed = true; window.publishChairBuses(); });
    assert.equal(await routedChair.locator(".channel-strip.suppressed").count(), 3, "another chair's solo silences this one");
    await page.getByRole("button", { name: "Clear Solos", exact: true }).click();
    assert.deepEqual(await page.evaluate(() => window.fixtureMessages.at(-1)), { type: "clearSolos", payload: [] });
    await page.evaluate(() => { window.fixtureChairBuses[0].soloed = false; window.publishChairBuses(); });
    assert.equal(await routedChair.locator(".channel-strip.suppressed").count(), 0);
    // The chair's inserts open in Chair Audio, with bus insert commands.
    await page.evaluate(() => {
        window.fixtureChairBuses[8].audio.postFaderInserts = [{ id: "chair-comp", name: "Chair compressor", status: "loaded" }];
        window.publishChairBuses();
    });
    await routedChair.locator(".chair-strip .post-fader .ch-audio-fx").click();
    const chairAudio = page.getByRole("dialog", { name: "Audio effects for Flute 9", exact: true });
    assert.match(await chairAudio.innerText(), /Chair compressor/);
    await chairAudio.getByRole("button", { name: "Bypass", exact: true }).click();
    assert.deepEqual(await page.evaluate(() => window.fixtureMessages.at(-1)),
        { type: "setGroupBusInsertBypassed", payload: ["chair:chair-8", "chair-comp", true] });
    await chairAudio.getByRole("button", { name: "Close", exact: true }).click();
    await page.evaluate(() => { window.fixtureChairBuses[8].audio.postFaderInserts = []; window.publishChairBuses(); });
    // A one-layer chair shows its chair strip only while its chair bus has
    // settings you can hear, so nothing audible is hidden.
    const flute1 = page.locator(".inst-group").first();
    for (const [change, label] of [
        [{ gainDb: -4 }, "level"], [{ muted: true }, "mute"], [{ soloed: true }, "solo"],
        [{ audio: { balance: 0.5, preFaderInserts: [], postFaderInserts: [] } }, "balance"],
        [{ audio: { balance: 0, preFaderInserts: [{ id: "eq", name: "EQ", status: "loaded" }], postFaderInserts: [] } }, "inserts"],
        [{ sends: [{ id: "s", busId: "bus-strings", gainDb: -12, enabled: true, showOnStrip: true }] }, null],
    ]) {
        await page.evaluate((change) => {
            Object.assign(window.fixtureChairBuses[0], change);
            window.publishChairBuses();
        }, change);
        assert.equal(await flute1.locator(".chair-strip").count(), label ? 1 : 0,
            label ? `a one-layer chair with ${label} shows its chair strip` : "sends alone don't show the chair strip");
        await page.evaluate(() => {
            Object.assign(window.fixtureChairBuses[0], { gainDb: 0, muted: false, soloed: false, sends: [],
                audio: { balance: 0, preFaderInserts: [], postFaderInserts: [] } });
            window.publishChairBuses();
        });
        assert.equal(await flute1.locator(".chair-strip").count(), 0);
    }
    // Exercise real DOM gestures and bridge payloads, not source-text matches.
    await page.evaluate(() => {
        window.__dispatchFromCpp({ type: "setProjectSettings", data: {
            playbackDelayMs: 750, lockedChairIds: ["chair-8"],
        } });
        window.__dispatchFromCpp({ type: "setUndoState", data: {
            canUndo: true, canRedo: false, undoDescription: "Mute layer", redoDescription: "",
        } });
        window.fixtureMessages = [];
    });
    const layeredChair = page.locator(".inst-group").nth(8);
    assert.equal(await layeredChair.locator(".sum-lock-active").count(), 1);
    await layeredChair.locator(".channel-strip .mute-btn").first().click();
    const muteMessages = await page.evaluate(() => window.fixtureMessages.filter(x => x.type === "setMixerControls"));
    assert.equal(muteMessages.length, 1, "locked mute is a single native command");
    assert.equal(muteMessages[0].payload[0].length, 2, "command includes compensating sibling");
    assert.equal(muteMessages[0].payload[0].find(x => x.id === "chair-8-0").muted, true);
    assert.ok(Math.abs(muteMessages[0].payload[0].find(x => x.id === "chair-8-1").gainDb - 3.0103) < 0.01);
    await page.getByRole("button", { name: "Undo", exact: true }).click();
    assert.equal((await page.evaluate(() => window.fixtureMessages.at(-1))).type, "undo");
    assert.equal(await page.getByRole("button", { name: "Redo", exact: true }).isDisabled(), true);
    // Native state after Undo must replace optimistic gain shadows.
    await page.evaluate(() => window.__dispatchFromCpp({ type: "setMixerState", data: window.fixtureStrips }));
    assert.equal(Number(await layeredChair.locator('.channel-strip input[type="number"]').nth(1).inputValue()), 0);
    await layeredChair.locator('.channel-strip input[type="number"]').first().focus();
    await page.evaluate(() => { window.fixtureMessages = []; });
    await page.keyboard.press("Meta+z");
    assert.equal(await page.evaluate(() => window.fixtureMessages.some(x => x.type === "undo")), false,
        "text-field Undo must not undo the project");
    await viewButton.focus();
    await page.keyboard.press("Meta+Shift+z");
    assert.equal((await page.evaluate(() => window.fixtureMessages.at(-1))).type, "redo");
    await viewButton.click();
    await page.getByRole("button", { name: "Chairs…", exact: true }).click();
    assert.ok(await page.evaluate(() => window.fixtureMessages.some(m => m.type === "showView" && m.payload[0] === "chairs")));
    assert.equal(await page.getByRole("dialog", { name: "Chair Manager", exact: true }).count(), 0);
    const chairPage = await openTool("chairs");
    await chairPage.evaluate(chairs => { window.fixtureChairs = chairs; }, await page.evaluate(() => window.fixtureChairs));
    const manager = chairPage.getByRole("dialog", { name: "Chair Manager", exact: true });
    await chairPage.evaluate(() => {
        window.__dispatchFromCpp({ type: "setChairState", data: window.fixtureChairs });
        window.__dispatchFromCpp({ type: "setUndoState", data: {
            canUndo: true, canRedo: false, undoDescription: "Edit chair 'New flute'", redoDescription: "",
        } });
    });
    // The Dorico card sits at the top, and Add Chair sits directly above the chair groups.
    const topOrder = await manager.evaluate((dialog) => {
        const card = dialog.querySelector(".dorico-card").getBoundingClientRect();
        const chairsHeader = dialog.querySelector(".chairs-header").getBoundingClientRect();
        const groups = dialog.querySelector(".groups").getBoundingClientRect();
        return { cardBottom: card.bottom, headerTop: chairsHeader.top, headerBottom: chairsHeader.bottom, groupsTop: groups.top };
    });
    assert.ok(topOrder.cardBottom <= topOrder.headerTop && topOrder.headerBottom <= topOrder.groupsTop,
        `Dorico card above Chairs header directly above groups: ${JSON.stringify(topOrder)}`);
    // When playback hasn't started, chairs wait calmly (idle tone, not warning orange).
    const idleBridgeState = {
        documents: [{ hash: "ww", name: "Fiddle Bridge - Orchestral Woodwinds r2 (host test)", revision: 2, schema: 2 }],
        sections: [{ key: "woodwinds", label: "Orchestral woodwinds", hash: "ww" }, { key: "brass", label: "Orchestral brass", hash: "" }],
        assignments: [
            { port: 0, channel: 1, hash: "ww", verified: false, beacon: "absent", receivedBeacon: [-1, -1], expectedBeacon: [5, 6] }],
        error: "",
    };
    const chairRow = name => manager.locator("article.chair-row").filter({ has: chairPage.getByRole("textbox", { name: `Name for ${name}`, exact: true }) });
    await chairPage.evaluate(data => window.__dispatchFromCpp({ type: "setBridgeMapState", data }), idleBridgeState);
    const idleStatus = chairRow("Flute 1").locator(".bridge");
    assert.equal(await idleStatus.innerText(), "Orchestral woodwinds map · Checks on playback");
    assert.ok(await idleStatus.evaluate(e => e.classList.contains("idle") && !e.classList.contains("warn")));
    // Each chair shows its bridge map and live status; others use the universal map.
    const bridgeState = {
        ...idleBridgeState,
        assignments: [
            { port: 0, channel: 1, hash: "ww", verified: false, beacon: "matched", receivedBeacon: [5, 6], expectedBeacon: [5, 6], lastWithheld: "", withheldNotes: 0 },
            { port: 0, channel: 3, hash: "ww", verified: false, beacon: "mismatched", receivedBeacon: [3, 4], expectedBeacon: [5, 6],
              lastWithheld: "Dorico is playing a different bridge revision", lastWithheldReason: "beaconMismatch",
              withheldNotes: 2, withheldByReason: { beaconMismatch: 2 }, ignoredOffs: 1, debouncedOffs: 3 },
            { port: 0, channel: 5, hash: "ww", verified: false, beacon: "matched", receivedBeacon: [5, 6], expectedBeacon: [5, 6],
              lastWithheldReason: "outsideRange", withheldNotes: 1, withheldByReason: { outsideRange: 1 } },
            { port: 0, channel: 7, hash: "ww", verified: false, beacon: "absent", receivedBeacon: [-1, -1], expectedBeacon: [5, 6] }],
    };
    await chairPage.evaluate(data => window.__dispatchFromCpp({ type: "setBridgeMapState", data }), bridgeState);
    assert.match(await chairRow("Flute 1").innerText(), /Orchestral woodwinds map · ✓ Verified/);
    assert.ok(await chairRow("Flute 1").locator(".bridge").evaluate(e => e.classList.contains("ok")));
    const mismatched = chairRow("Flute 3").locator(".bridge");
    assert.equal(await mismatched.innerText(), "Orchestral woodwinds map · Wrong map version in Dorico · muted · 2 notes not played");
    assert.match(await mismatched.getAttribute("title"), /version ID 3\/4, but Fiddle installed 5\/6/);
    assert.match(await mismatched.getAttribute("title"), /1 stale Offs ignored · 3 early Offs suppressed/);
    assert.ok(await mismatched.evaluate(e => e.classList.contains("error")));
    assert.match(await chairRow("Flute 5").locator(".bridge").innerText(), /1 note not played \(outside the instrument's range\)/);
    assert.ok(await chairRow("Flute 5").locator(".bridge").evaluate(e => e.classList.contains("warn")));
    // Others reported, this chair got nothing: its project template lacks it.
    assert.match(await chairRow("Flute 7").locator(".bridge").innerText(), /Not receiving from Dorico · reapply template/);
    assert.ok(await chairRow("Flute 7").locator(".bridge").evaluate(e => e.classList.contains("warn")));
    assert.doesNotMatch(await chairRow("Flute 4").innerText(), /Universal map/, "a chair without a bridge map says nothing");
    // The MIDI column has a fixed width, so a short status doesn't shift it.
    const midiLefts = await manager.locator("article.chair-row .midi").evaluateAll((columns) =>
        [...new Set(columns.map((column) => Math.round(column.getBoundingClientRect().left)))]);
    assert.equal(midiLefts.length, 1, `MIDI columns line up: ${midiLefts.join(", ")}`);
    const bridgeMaps = manager.locator("details.bridges");
    assert.ok(!(await bridgeMaps.evaluate(e => e.open)), "Bridge maps starts collapsed");
    await chairPage.evaluate(() => { window.fixtureMessages = []; });
    await bridgeMaps.locator("summary").click();
    await chairPage.waitForFunction(() => window.fixtureMessages.some(m => m.type === "requestBridgeMaps"));
    assert.equal(await bridgeMaps.getByRole("button", { name: "Refresh live status", exact: true }).count(), 0);
    assert.match(await bridgeMaps.innerText(), /Orchestral Woodwinds r2 \(host test\)[\s\S]*r2/);
    assert.match(await bridgeMaps.innerText(), /Assigned when the playback template is installed/);
    assert.doesNotMatch(await bridgeMaps.innerText(), /wire schema/);
    await bridgeMaps.getByRole("button", { name: "Export…", exact: true }).click();
    assert.ok(await chairPage.evaluate(() => window.fixtureMessages.some(m => m.type === "exportBridgeMap" && m.payload[0] === "ww")));
    await bridgeMaps.locator("summary").click();
    assert.ok(!(await bridgeMaps.evaluate(e => e.open)));
    // A pinned section map older than the built-in one surfaces Update Bridge Maps
    // in the Dorico card without forcibly expanding the table over the chairs.
    const installTemplate = manager.getByRole("button", { name: "Install Playback Template", exact: true });
    const templateStatus = (status) => chairPage.evaluate((data) =>
        window.__dispatchFromCpp({ type: "setTemplateDirty", data }), status);
    await templateStatus({ known: true, dirty: false, newChairIds: [], changedChairIds: [], removedCount: 0 });
    await chairPage.evaluate(data => window.__dispatchFromCpp({ type: "setBridgeMapState", data }), {
        ...bridgeState, sections: [{ ...bridgeState.sections[0], updateAvailable: true, builtInName: "Fiddle Bridge - Orchestral Woodwinds r3", builtInRevision: 3 }, bridgeState.sections[1]] });
    assert.ok(!(await bridgeMaps.evaluate(e => e.open)), "updates stay compact until expanded");
    assert.match(await manager.locator(".dorico-card").innerText(), /Newer bridge maps available/);
    assert.ok(await installTemplate.isDisabled());
    await manager.getByRole("button", { name: "Update Bridge Maps", exact: true }).click();
    assert.ok(await chairPage.evaluate(() => window.fixtureMessages.some(m => m.type === "useBuiltInBridgeMaps" && m.payload.length === 0)));
    await bridgeMaps.locator("summary").click();
    await bridgeMaps.getByRole("button", { name: "Update to r3", exact: true }).click();
    assert.ok(await chairPage.evaluate(() => window.fixtureMessages.some(m => m.type === "useBuiltInBridgeMaps" && m.payload[0] === "woodwinds")));
    await bridgeMaps.locator("summary").click();
    // Clear updates and check up-to-date card.
    await chairPage.evaluate(data => window.__dispatchFromCpp({ type: "setBridgeMapState", data }), bridgeState);
    assert.ok(await installTemplate.isDisabled());
    assert.match(await manager.locator(".dorico-card").innerText(), /Dorico playback template is up to date/);
    // Chairs added or changed since the install say so in their row, in place
    // of their bridge-map status, and the Dorico card enables Install.
    await templateStatus({ known: true, dirty: true, newChairIds: ["chair-3"], changedChairIds: ["chair-0"], removedCount: 2 });
    assert.equal(await manager.locator(".dorico-card strong").innerText(),
        "Playback template out of date: 1 new chair, 1 chair changed, 2 chairs removed");
    assert.match(await manager.locator(".dorico-card").innerText(), /click Install Playback Template, then reopen Dorico/);
    assert.ok(!(await installTemplate.isDisabled()));
    assert.match(await chairRow("Flute 4").locator(".midi").innerText(), /New chair · reinstall template/);
    assert.match(await chairRow("Flute 1").locator(".midi").innerText(), /Changed · reinstall template/);
    assert.doesNotMatch(await chairRow("Flute 1").locator(".midi").innerText(), /woodwinds map/);
    // Older bridge maps show a calm Older setup card, disable Install, hide top-level Update Bridge Maps,
    // and offer a guided switcher when a Fiddle branch matches Dorico's installed template.
    await templateStatus({
        known: true, dirty: true, newChairIds: ["chair-3"], changedChairIds: [], removedCount: 0,
        downgradedMaps: [{ key: "woodwinds", label: "Orchestral woodwinds", currentRevision: 2, installedRevision: 3 }],
        matchingBranches: [{ id: "branch-current", name: "Main Orchestra", chairCount: 4, sameBranch: true }],
    });
    assert.equal(await manager.locator(".dorico-card.info").count(), 1);
    assert.ok(await installTemplate.isDisabled(), "Install is disabled when it would downgrade bridge maps");
    assert.equal(await manager.locator(".dorico-actions").getByRole("button", { name: "Update Bridge Maps", exact: true }).count(), 0);
    assert.match(await manager.locator(".dorico-card").innerText(), /Older setup/);
    assert.match(await manager.locator(".dorico-card").innerText(), /Move this project to your newer template/);
    assert.doesNotMatch(await chairRow("Flute 4").locator(".midi").innerText(), /reinstall template/, "older setup suppresses per-chair reinstall notes");
    assert.match(await chairRow("Flute 1").locator(".midi").innerText(), /woodwinds map/);
    if (process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR)
        await chairPage.screenshot({ path: path.join(process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR, "chairs-older-setup.png") });
    await manager.getByRole("button", { name: "Switch to Main Orchestra", exact: true }).click();
    assert.deepEqual(await chairPage.evaluate(() => window.fixtureMessages.at(-1)),
        { type: "switchProjectToBranch", payload: ["branch-current"] });
    await chairPage.evaluate(() => {
        window.__dispatchFromCpp({ type: "setTemplateDirty", data: { known: true, dirty: false } });
        window.__dispatchFromCpp({ type: "projectBranchSwitchResult", data: { ok: true, branchId: "branch-current", branchName: "Main Orchestra" } });
    });
    assert.match(await manager.locator(".dorico-guide.finish").innerText(), /Finish moving to Main Orchestra in Dorico/);
    await manager.locator(".dorico-guide.finish").getByRole("button", { name: "Done", exact: true }).click();
    assert.equal(await manager.locator(".dorico-guide.finish").count(), 0);
    // An older project restored exactly, with its own copy of a template Fiddle
    // installed earlier: info card, no reinstall notes, Install disabled to prevent downgrade.
    await templateStatus({ known: true, dirty: false, newChairIds: [], changedChairIds: [], removedCount: 0, projectCopy: true });
    assert.equal(await manager.locator(".dorico-card.info").count(), 1);
    assert.match(await manager.locator(".dorico-card .dorico-title-row strong").innerText(), /saved setup/);
    assert.ok(await installTemplate.isDisabled(), "Install is disabled for older project copies");
    assert.match(await chairRow("Flute 1").locator(".midi").innerText(), /woodwinds map/);
    // Without a record of the install, Fiddle says so rather than guessing per chair.
    await templateStatus({ known: false, dirty: true, newChairIds: [], changedChairIds: [], removedCount: 0 });
    assert.match(await manager.locator(".dorico-card strong").innerText(), /not recorded yet/);
    assert.match(await chairRow("Flute 1").locator(".midi").innerText(), /woodwinds map/);
    // A changed bridge pin arrives through the same channel as a changed
    // chair. Reinstall becomes available without reopening the panel.
    await templateStatus(true);
    await installTemplate.click();
    assert.equal((await chairPage.evaluate(() => window.fixtureMessages.at(-1))).type, "installChairTemplate");
    await chairPage.evaluate(() => window.__dispatchFromCpp({ type: "chairTemplateResult", data: "Installed playback template. Restart Dorico and reapply the Fiddle playback template." }));
    assert.match(await manager.innerText(), /Restart Dorico and reapply/);
    const firstName = manager.getByRole("textbox", { name: "Name for Flute 1", exact: true });
    await firstName.fill("New flute");
    await firstName.press("Enter");
    assert.deepEqual(await chairPage.evaluate(() => window.fixtureMessages.at(-1)),
        { type: "updateChair", payload: [{ id: "chair-0", name: "New flute" }] });
    await chairPage.evaluate(() => window.__dispatchFromCpp({ type: "setChairState",
        data: window.fixtureChairs.map(c => c.id === "chair-0" ? { ...c, name: "New flute" } : c) }));
    await manager.getByRole("button", { name: "Undo", exact: true }).click();
    assert.equal((await chairPage.evaluate(() => window.fixtureMessages.at(-1))).type, "undo");
    await chairPage.evaluate(() => window.__dispatchFromCpp({ type: "setChairState", data: window.fixtureChairs }));
    assert.equal(await firstName.inputValue(), "Flute 1");
    await manager.getByRole("combobox", { name: "Player type for Flute 1", exact: true }).selectOption("section");
    assert.deepEqual(await chairPage.evaluate(() => window.fixtureMessages.at(-1)),
        { type: "updateChair", payload: [{ id: "chair-0", name: "Flute 1", role: "section" }] });
    const firstRow = manager.locator(".chair-row").first();
    await firstRow.getByRole("button", { name: "Delete", exact: true }).click();
    await firstRow.getByRole("button", { name: "Confirm delete", exact: true }).click();
    assert.deepEqual(await chairPage.evaluate(() => window.fixtureMessages.at(-1)),
        { type: "deleteChair", payload: ["chair-0"] });
    assert.equal(await manager.getByRole("button", { name: "Redo", exact: true }).isDisabled(), true);
    await manager.getByRole("button", { name: "Close", exact: true }).click();
    assert.deepEqual(await chairPage.evaluate(() => window.fixtureMessages.at(-1)), { type: "hideToolWindow", payload: ["chairs"] });
    await manager.getByRole("button", { name: "Undo", exact: true }).focus();
    await chairPage.keyboard.press("Meta+z");
    assert.equal((await chairPage.evaluate(() => window.fixtureMessages.at(-1))).type, "undo");
    if (process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR)
        await chairPage.screenshot({ path: path.join(process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR, "chairs-window.png") });
    await chairPage.setViewportSize({ width: 480, height: 420 });
    assert.ok(await chairPage.evaluate(() => document.documentElement.scrollWidth <= window.innerWidth));
    await chairPage.keyboard.press("Meta+w");
    assert.deepEqual(await chairPage.evaluate(() => window.fixtureMessages.at(-1)), { type: "hideToolWindow", payload: ["chairs"] });
    await chairPage.close();

    // Audio Buses: "+ Add Bus" asks for a name; each bus's "Edit details…"
    // renames or deletes it. There is no separate Bus Manager window.
    for (let i = 0; i < 4; i += 1) await page.keyboard.press("Escape");
    const busBank = page.locator("aside.bank");
    assert.equal(await busBank.getByRole("button", { name: "Manage", exact: true }).count(), 0);
    await busBank.getByRole("button", { name: "+ Add Bus", exact: true }).click();
    let addBus = page.getByRole("dialog", { name: "Add Audio Bus", exact: true });
    assert.ok(await addBus.isVisible());
    assert.ok(await addBus.getByRole("textbox", { name: "New bus name", exact: true }).evaluate((e) => e === document.activeElement));
    assert.equal(await addBus.getByRole("checkbox").count(), 0, "no routing offer without a selection");
    assert.ok(await addBus.getByRole("button", { name: "Add Bus", exact: true }).isDisabled());
    const existingBusName = await busBank.locator(".bus-group .identity strong").first().innerText();
    await addBus.getByRole("textbox", { name: "New bus name", exact: true }).fill(existingBusName.toLowerCase());
    assert.match(await addBus.innerText(), /already exists/);
    await addBus.getByRole("textbox", { name: "New bus name", exact: true }).fill("  Brass  ");
    await addBus.getByRole("textbox", { name: "New bus name", exact: true }).press("Enter");
    assert.deepEqual(await page.evaluate(() => window.fixtureMessages.at(-1)), { type: "addGroupBus", payload: ["Brass", "[]"] });
    assert.equal(await addBus.count(), 0);
    await busBank.getByRole("button", { name: "+ Add Bus", exact: true }).click();
    await page.keyboard.press("Escape");
    assert.equal(await addBus.count(), 0, "Escape cancels Add Bus");
    await page.locator(".select-bar-top").first().evaluate((element) =>
        element.dispatchEvent(new MouseEvent("click", { bubbles: true })));
    if (process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR)
        await busBank.screenshot({ path: path.join(process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR, "bus-bank.png") });
    await busBank.getByRole("button", { name: "+ Add Bus", exact: true }).click();
    addBus = page.getByRole("dialog", { name: "Add Audio Bus", exact: true });
    const routeSelected = addBus.getByRole("checkbox", { name: "Route the selected chair to this bus", exact: true });
    assert.ok(await routeSelected.isChecked());
    if (process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR) {
        await page.screenshot({ path: path.join(process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR, "add-bus.png") });
    }
    await addBus.getByRole("textbox", { name: "New bus name", exact: true }).fill("Selected submix");
    await addBus.getByRole("button", { name: "Add Bus", exact: true }).click();
    const routedAdd = await page.evaluate(() => window.fixtureMessages.at(-1));
    assert.equal(routedAdd.type, "addGroupBus");
    assert.equal(routedAdd.payload[0], "Selected submix");
    const routedIds = JSON.parse(routedAdd.payload[1]);
    assert.equal(routedIds.length, 1);
    assert.deepEqual(routedIds, ["chair:chair-0"], "a selected layer routes its chair");
    await busBank.getByRole("button", { name: "+ Add Bus", exact: true }).click();
    await routeSelected.uncheck();
    await addBus.getByRole("textbox", { name: "New bus name", exact: true }).fill("Unrouted");
    await addBus.getByRole("button", { name: "Add Bus", exact: true }).click();
    assert.deepEqual(await page.evaluate(() => window.fixtureMessages.at(-1)), { type: "addGroupBus", payload: ["Unrouted", "[]"] });
    const firstBusGroup = busBank.locator(".bus-group:not(.master-group)").first();
    assert.equal(await busBank.locator(".master-group").getByRole("button", { name: "Edit details…" }).count(), 0, "Master has no details");
    await firstBusGroup.getByRole("button", { name: "Edit details…", exact: true }).click();
    const busDetails = page.getByRole("dialog", { name: `Bus details for ${existingBusName}`, exact: true });
    assert.ok(await busDetails.isVisible());
    assert.match(await busDetails.innerText(), /Output: Master/);
    if (process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR)
        await page.screenshot({ path: path.join(process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR, "bus-details.png") });
    const busNameField = busDetails.getByRole("textbox", { name: "Bus name", exact: true });
    await busNameField.fill("   ");
    await busNameField.press("Enter");
    assert.equal(await busNameField.inputValue(), existingBusName, "a blank name is refused");
    await busNameField.fill("Hall");
    await busNameField.press("Enter");
    const renameMessage = await page.evaluate(() => window.fixtureMessages.at(-1));
    assert.equal(renameMessage.type, "renameGroupBus");
    assert.equal(renameMessage.payload[1], "Hall");
    const detailsBusId = renameMessage.payload[0];
    await busDetails.getByRole("button", { name: "Delete bus", exact: true }).click();
    assert.deepEqual(await page.evaluate(() => window.fixtureMessages.at(-1)), { type: "removeGroupBus", payload: [detailsBusId] });
    assert.equal(await page.getByRole("dialog", { name: /^Bus details for/ }).count(), 0);
    // Metronome warning pill stays hidden when idle/receiving, opens setup guidance when missing,
    // closes on Escape, auto-clears on receiving, and dispatches dismissMetronomeWarning on Dismiss.
    const noMetronomePill = page.getByRole("button", { name: /No metronome/ });
    assert.equal(await noMetronomePill.count(), 0, "hidden when idle");
    await page.evaluate(() => window.__dispatchFromCpp({ type: "setMetronomeStatus", data: { status: "receiving", dismissed: false } }));
    assert.equal(await noMetronomePill.count(), 0, "hidden when receiving beats");
    await page.evaluate(() => window.__dispatchFromCpp({ type: "setMetronomeStatus", data: { status: "missing", dismissed: false } }));
    await noMetronomePill.waitFor({ state: "visible" });
    await noMetronomePill.click();
    const metronomePopover = page.getByRole("dialog", { name: "No metronome beats from Dorico", exact: true });
    await metronomePopover.waitFor({ state: "visible" });
    assert.match(await metronomePopover.innerText(), /Set Click Routing/);
    assert.match(await metronomePopover.innerText(), /Port 1, Channel 1/);
    assert.match(await metronomePopover.innerText(), /metronome click button/);
    if (process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR)
        await page.screenshot({ path: path.join(process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR, "metronome-warning.png") });
    await page.keyboard.press("Escape");
    assert.equal(await metronomePopover.count(), 0, "Escape closes metronome popover");
    await noMetronomePill.click();
    await metronomePopover.getByRole("button", { name: "Dismiss", exact: true }).click();
    assert.deepEqual(await page.evaluate(() => window.fixtureMessages.at(-1)), { type: "dismissMetronomeWarning", payload: [] });
    assert.equal(await noMetronomePill.count(), 0, "Dismiss hides pill immediately");
    // Re-appearing after missing again auto-clears when beats start arriving.
    await page.evaluate(() => window.__dispatchFromCpp({ type: "setMetronomeStatus", data: { status: "missing", dismissed: false } }));
    await noMetronomePill.waitFor({ state: "visible" });
    await page.evaluate(() => window.__dispatchFromCpp({ type: "setMetronomeStatus", data: { status: "receiving", dismissed: false } }));
    assert.equal(await noMetronomePill.count(), 0, "receiving beats clears pill");

    // Quiet playback-template pill next to CPU% in the main toolbar:
    // hidden when matching installed template, amber light when older/out-of-date,
    // popover shows both paths, and switching branches transitions to Finish in Dorico.
    const templatePill = page.locator(".template-notice .pill");
    assert.equal(await templatePill.count(), 0, "hidden before setTemplateDirty arrives");
    await page.evaluate(() => window.__dispatchFromCpp({ type: "setTemplateDirty", data: { known: true, dirty: false } }));
    assert.equal(await templatePill.count(), 0, "hidden when matching Dorico's installed template");
    await page.evaluate(() => window.__dispatchFromCpp({
        type: "setTemplateDirty",
        data: {
            known: true,
            dirty: false,
            projectCopy: true,
            downgradedMaps: [{ key: "strings", label: "Orchestral strings", currentRevision: 5, installedRevision: 6 }],
            matchingBranches: [
                { id: "branch-main", name: "Main Orchestra", chairCount: 10, sameBranch: true },
                { id: "branch-chamber", name: "Chamber Strings", chairCount: 6, sameBranch: false },
            ],
        },
    }));
    await templatePill.waitFor({ state: "visible" });
    assert.match(await templatePill.innerText(), /Older template/);
    // Toolbar stays on one compact row with the pill visible next to CPU%.
    const toolbarWithPill = await page.locator(".mixer-toolbar").evaluate(element => {
        const box = element.getBoundingClientRect();
        const pillBox = element.querySelector(".template-notice .pill").getBoundingClientRect();
        const cpuBox = element.querySelector("button.cpu").getBoundingClientRect();
        return { height: box.height, pillRight: pillBox.right, cpuLeft: cpuBox.left };
    });
    assert.ok(toolbarWithPill.height <= 50, "toolbar stays compact with template pill");
    assert.ok(toolbarWithPill.pillRight <= toolbarWithPill.cpuLeft + 1, "template pill sits directly beside CPU%");
    await templatePill.click();
    const templatePopover = page.getByRole("dialog", { name: "Using an older playback template", exact: true });
    await templatePopover.waitFor({ state: "visible" });
    assert.match(await templatePopover.innerText(), /Just tweaking or exporting stems\?/);
    assert.match(await templatePopover.innerText(), /No action needed/);
    assert.match(await templatePopover.innerText(), /Want to move this project to your newer template\?/);
    if (process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR)
        await page.screenshot({ path: path.join(process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR, "template-pill-older.png") });
    await templatePopover.getByLabel("Choose a setup matching Dorico’s installed template", { exact: true }).selectOption("branch-chamber");
    await templatePopover.getByRole("button", { name: "Switch Setup", exact: true }).click();
    assert.deepEqual(await page.evaluate(() => window.fixtureMessages.at(-1)),
        { type: "switchProjectToBranch", payload: ["branch-chamber"] });
    // Even after setTemplateDirty becomes up-to-date, the Finish in Dorico checklist stays visible until Done.
    await page.evaluate(() => {
        window.__dispatchFromCpp({ type: "setTemplateDirty", data: { known: true, dirty: false } });
        window.__dispatchFromCpp({ type: "projectBranchSwitchResult", data: { ok: true, branchId: "branch-chamber", branchName: "Chamber Strings" } });
    });
    const finishPopover = page.getByRole("dialog", { name: "Finish switching in Dorico", exact: true });
    await finishPopover.waitFor({ state: "visible" });
    assert.match(await finishPopover.innerText(), /Fiddle is now on Chamber Strings/);
    assert.match(await finishPopover.innerText(), /Apply and Close/);
    if (process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR)
        await page.screenshot({ path: path.join(process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR, "template-pill-finish.png") });
    await finishPopover.getByRole("button", { name: "Done", exact: true }).click();
    assert.equal(await templatePill.count(), 0, "Done dismisses Finish in Dorico pill once template matches");
    // Out-of-date setup shows Template out of date pill and opens Chair Manager.
    await page.evaluate(() => window.__dispatchFromCpp({
        type: "setTemplateDirty",
        data: { known: true, dirty: true, newChairIds: ["chair-1"], changedChairIds: [], removedCount: 0 },
    }));
    await templatePill.waitFor({ state: "visible" });
    assert.match(await templatePill.innerText(), /Template out of date/);
    await templatePill.click();
    await page.getByRole("dialog", { name: /Playback template out of date/ }).getByRole("button", { name: "Chair Manager…", exact: true }).click();
    assert.deepEqual(await page.evaluate(() => window.fixtureMessages.at(-1)), { type: "showView", payload: ["chairs"] });
    await page.evaluate(() => window.__dispatchFromCpp({ type: "setTemplateDirty", data: { known: true, dirty: false } }));
    assert.equal(await templatePill.count(), 0, "returning to up-to-date hides pill");

    await page.getByRole("button", { name: "Audio performance", exact: true }).click();
    assert.ok(await page.evaluate(() => window.fixtureMessages.some(m => m.type === "showView" && m.payload[0] === "audio-performance")));
    assert.equal(await page.getByRole("dialog", { name: "Audio performance", exact: true }).count(), 0);
    const performancePage = await openTool("audio-performance");
    // Audio diagnostics use isolated fixtures, never the live server/device.
    await performancePage.evaluate(() => window.__dispatchFromCpp({ type: "setAudioDiagnostics", data: {
        running: true, ageMs: 0, load: 70, peakLoad: 88, sampleRate: 44100,
        blockSize: 512, buildConfiguration: "Release", returnFresh: true, returnSampleRate: 44100,
        returnProtocol: 2, requestedDelayMs: 1000, effectiveDelayMs: 1000,
        renderAhead: { enabled: true, idle: true, realtimeScheduling: true, queuedMs: 61.2, targetMs: 69.7,
            skippedFrames: 0, hostClockAgeMs: 2.1 },
        device: { name: "Fixture audio interface", type: "Test audio", sampleRate: 44100, bufferSize: 512 },
        plugins: Array.from({ length: 30 }, (_, i) => ({
            id: `slot-${i}`, owner: `Violin ${i + 1} / A long library name`, kind: "Instrument",
            plugin: "Vienna Synchron Player", averageMs: i / 10, peakMs: 3, maxMs: 5,
            ageMs: 100, blockSize: 512, sampleRate: 44100,
        })),
    } }));
    const performance = performancePage.getByRole("dialog", { name: "Audio performance", exact: true });
    await performance.waitFor({ state: "visible" });
    assert.match(await performance.innerText(), /61.2 ms queued · 69.7 ms target/);
    assert.match(await performance.innerText(), /Render-ahead reserve · Idle/);
    assert.match(await performance.innerText(), /1000 ms effective \/ 1000 ms requested/);
    assert.doesNotMatch(await performance.innerText(), /Long callback gaps/);
    assert.equal(await performance.getByRole("slider").count(), 0,
        "Audio Performance must not contain settings controls");
    assert.equal(await performance.getByRole("combobox").count(), 0,
        "render-worker selection belongs in Settings");
    assert.equal(await performance.locator("tbody tr").count(), 30);
    assert.match(await performance.locator("tbody tr").first().innerText(), /Violin 30/);
    for (const name of ["Close", "Mark crackle", "Copy report"]) {
        const rect = await performance.getByRole("button", { name, exact: true }).boundingBox();
        assert.ok(rect && rect.y >= 0 && rect.y + rect.height <= 780, `${name} must stay visible with many plugins`);
    }
    await performance.getByRole("button", { name: "Mark crackle", exact: true }).click();
    await performance.getByRole("button", { name: "Copy report", exact: true }).click();
    const copied = await performancePage.evaluate(() => window.fixtureMessages.findLast(x => x.type === "copyAudioDiagnosticsReport"));
    assert.ok(copied, "copy button must dispatch a diagnostic report");
    const report = JSON.parse(copied.payload[0]);
    assert.equal(report.marks.length, 1);
    assert.equal(report.marks[0].snapshot.plugins.length, 30);
    assert.equal(report.samples[0].device.bufferSize, 512);
    assert.equal(report.samples[0].renderAhead.targetMs, 69.7);
    if (process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR)
        await performancePage.screenshot({ path: path.join(process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR, "audio-performance.png") });
    await performance.locator("tbody tr").first().scrollIntoViewIfNeeded();
    if (process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR)
        await performancePage.screenshot({ path: path.join(process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR, "audio-plugin-timings.png") });
    await performance.getByRole("button", { name: "Close", exact: true }).click();
    assert.deepEqual(await performancePage.evaluate(() => window.fixtureMessages.at(-1)), { type: "hideToolWindow", payload: ["audio-performance"] });
    await performancePage.close();
    await viewButton.click();
    await page.getByRole("button", { name: "Settings…", exact: true }).click();
    assert.deepEqual(await page.evaluate(() => window.fixtureMessages.at(-1)),
        { type: "showView", payload: ["settings"] });
    // A locked three-layer chair ("Keep blend level"): cross the blend target,
    // restore from a serialized snapshot while siblings are silent, then lower
    // the layer and recover the blend. The fixture only applies bridge
    // messages; all compensation runs in the UI. The chair fader is separate.
    const installLockFixture = async (targetPage, snapshot) => targetPage.evaluate(snapshot => {
        window.lockFixture = snapshot;
        window.fixtureMessages = [];
        const publish = () => {
            window.__dispatchFromCpp({ type: "setChairState", data: [snapshot.chair] });
            window.__dispatchFromCpp({ type: "setProjectSettings", data: structuredClone(snapshot.settings) });
            window.__dispatchFromCpp({ type: "setMixerState", data: structuredClone(snapshot.strips) });
            window.__dispatchFromCpp({ type: "setChairBusState", data: [structuredClone(snapshot.chairBus)] });
        };
        window.__JUCE__ = { backend: { emitEvent: (_event, request) => {
            const message = request.params[0];
            window.fixtureMessages.push(message);
            if (message.type === "setGroupBusGain") {
                snapshot.chairBus.gainDb = message.payload[1];
                queueMicrotask(publish);
            }
            if (message.type !== "setMixerControls") return;
            const [changes, , levels = []] = message.payload;
            snapshot.strips = snapshot.strips.map(s => ({ ...s, ...changes.find(c => c.id === s.id) }));
            for (const level of levels) snapshot.settings.chairLevels[level.id] = level;
            queueMicrotask(publish);
        } } };
        publish();
    }, snapshot);
    const lockedSnapshot = {
        chair: { id: "locked", name: "Locked blend", family: "wind", role: "solo", port: 0, channel: 0, ordinal: 1, flatIndex: 0 },
        chairBus: { id: "chair:locked", role: "chair", chairId: "locked", gainDb: 0, muted: false, soloed: false,
            directOutputBusId: "", sends: [], audio: { balance: 0 } },
        strips: [0.5, 0.3, 0.2].map((power, i) => ({
            id: `blend-${i}`, chairId: "locked", chairBusId: "chair:locked", family: "wind", layerName: `Layer ${i + 1}`,
            library: "Blend", inputPort: 0, inputChannel: 0, gainDb: 10 * Math.log10(power),
            active: true, muted: false, soloed: false, pluginUid: 0,
        })),
        settings: { playbackDelayMs: 1000, lockedChairIds: ["locked"],
            chairLevels: { locked: { targetDb: 0, weights: { "blend-0": 0.5, "blend-1": 0.3, "blend-2": 0.2 } } } },
    };
    await installLockFixture(page, lockedSnapshot);
    const chairSlider = page.getByRole("slider", { name: "Locked blend chair level", exact: true });
    const chairPosition = await chairSlider.inputValue();
    const blendLevel = page.locator(".chair-strip .blend-level");
    const lockButton = page.getByRole("button", { name: "Keep blend level for Locked blend", exact: true });
    assert.equal(await lockButton.getAttribute("aria-pressed"), "true");
    assert.equal(await blendLevel.innerText(), "Σ +0.0");
    const layerGain = page.locator('.channel-strip input[type="number"]').first();
    await layerGain.fill("3");
    await layerGain.press("Enter");
    assert.equal(await chairSlider.inputValue(), chairPosition, "layer edits never move the chair fader");
    assert.equal(await blendLevel.innerText(), "Σ +3.0");
    assert.ok(await blendLevel.evaluate((element) => element.classList.contains("off-target")));
    assert.match(await blendLevel.getAttribute("title"), /\+3.0 dB can't reach its locked level \+0.0 dB/);
    const savedExcess = await page.evaluate(() => JSON.parse(JSON.stringify(window.lockFixture)));
    assert.deepEqual(savedExcess.strips.slice(1).map(s => s.gainDb), [-120, -120]);
    assert.equal(savedExcess.settings.chairLevels.locked.targetDb, 0);
    if (process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR)
        await page.screenshot({ path: path.join(process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR, "locked-chair-excess.png") });
    await page.reload();
    await page.waitForSelector(".mixer-container");
    await installLockFixture(page, savedExcess);
    assert.equal(await chairSlider.inputValue(), chairPosition);
    await layerGain.fill("-3");
    await layerGain.press("Enter");
    assert.equal(await page.locator(".blend-level.off-target").count(), 0);
    assert.equal(await blendLevel.innerText(), "Σ +0.0");
    const recovered = await page.evaluate(() => window.lockFixture);
    const powers = recovered.strips.map(s => Math.pow(10, s.gainDb / 10));
    assert.ok(Math.abs(powers.reduce((a, b) => a + b, 0) - 1) < 1e-9);
    assert.ok(Math.abs(powers[1] / powers[2] - 1.5) < 1e-9);
    // The chair fader raises the whole chair after the blend: layer gains and
    // the blend target stay put.
    const gainsBefore = recovered.strips.map((strip) => strip.gainDb);
    await page.evaluate(() => { window.fixtureMessages = []; });
    await chairSlider.focus();
    await page.keyboard.press("PageDown");
    await chairSlider.blur();
    const afterFader = await page.evaluate(() => window.lockFixture);
    assert.ok(afterFader.chairBus.gainDb < 0);
    assert.deepEqual(afterFader.strips.map((strip) => strip.gainDb), gainsBefore);
    assert.equal(afterFader.settings.chairLevels.locked.targetDb, 0);
    assert.equal(await page.evaluate(() => window.fixtureMessages.filter((m) => m.type === "setMixerControls").length), 0);
    // Authoritative Undo state replaces the fader shadow.
    await installLockFixture(page, { ...recovered, chairBus: { ...recovered.chairBus, gainDb: 0 } });
    assert.equal(await chairSlider.inputValue(), chairPosition);
    assert.equal(await page.locator(".blend-level.off-target").count(), 0);
    await lockButton.click();
    assert.deepEqual(await page.evaluate(() => window.fixtureMessages.at(-1)),
        { type: "setChairLevelLock", payload: ["locked", false] });

    // The standalone Debug window must render from index.html and honor both
    // its initial tab and later native focus requests.
    const debugPage = await context.newPage();
    debugPage.setDefaultTimeout(10000);
    debugPage.on("pageerror", error => errors.push(error.message));
    await debugPage.goto(`http://127.0.0.1:${server.address().port}/index.html?mode=debug&tab=plugins`);
    await debugPage.locator(".tab-nav").waitFor();
    assert.equal(await debugPage.getByRole("button", { name: "Plugins", exact: true }).evaluate(button => button.classList.contains("active")), true);
    await debugPage.evaluate(() => window.__dispatchFromCpp({ type: "showDebugTab", data: "capture" }));
    assert.equal(await debugPage.getByRole("button", { name: "MIDI Capture", exact: true }).evaluate(button => button.classList.contains("active")), true);
    assert.equal(await debugPage.getByRole("button", { name: "Plugins", exact: true }).evaluate(button => button.classList.contains("active")), false);
    assert.equal(await debugPage.locator(".tab-nav button.active").count(), 1);
    await debugPage.evaluate(() => window.__dispatchFromCpp({ type: "setDebugBatch", data: {
        reset: true, dropped: 42,
        messages: [{ type: "pushMidiEvent", data: { type: 5, channel: 1, port: 0, cc: 11, value: 73, timestamp: 44100 } }],
    } }));
    assert.match(await debugPage.locator(".debug-feed-status").innerText(), /42 display updates skipped/);
    await debugPage.getByRole("button", { name: "Event Log", exact: true }).click();
    assert.match(await debugPage.locator(".panel-eventlog").innerText(), /73/);
    await debugPage.getByRole("button", { name: "MIDI Capture", exact: true }).click();
    if (process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR)
        await debugPage.screenshot({ path: path.join(process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR, "debug-midi-capture.png") });
    await debugPage.close();

    // Use the real Library Manager in its own window mode.
    const libraryPage = await browser.newPage({ viewport: { width: 1440, height: 1000 } });
    libraryPage.setDefaultTimeout(10000);
    libraryPage.on("pageerror", error => errors.push(error.message));
    await libraryPage.goto(`http://127.0.0.1:${server.address().port}/?view=library`);
    await libraryPage.waitForSelector(".lm-root");
    await libraryPage.evaluate(() => {
        window.fixtureMessages = [];
        window.__JUCE__ = { backend: { emitEvent: (_event, request) => {
            window.fixtureMessages.push(request.params[0]);
        } } };
        window.__dispatchFromCpp({ type: "setLibraryData", data: {
            id: "test-library", name: "Test library", patches: [
                { id: "used", name: "Linked patch", usageCount: 2 },
                { id: "unused", name: "Unused patch", usageCount: 0 },
            ],
        } });
    });
    const libraryEditor = libraryPage.getByRole("dialog", { name: "VST LIBRARY EDITOR" });
    const linked = libraryEditor.locator(".inst-row").first();
    // The player selector and the expression and percussion map pickers
    // share one look; the player keeps its native drop-down arrow.
    const rowSelectLooks = await linked.locator("select.ir-select, .map-picker > .trigger").evaluateAll(controls => controls.map(control => {
        const style = getComputedStyle(control);
        return [style.height, style.backgroundColor, style.borderColor, style.borderRadius,
            style.color, style.fontSize].join(" ");
    }));
    assert.equal(rowSelectLooks.length, 3, "a patch row has player, expression and percussion selectors");
    assert.equal(new Set(rowSelectLooks).size, 1, `patch row selectors differ: ${rowSelectLooks.join(" / ")}`);
    assert.notEqual(await linked.locator("select.ir-select").evaluate(select => getComputedStyle(select).appearance), "none",
        "the player selector keeps its drop-down arrow");
    // Fiddle's maps (docs/maps.md) float over the page, opened from the
    // editor's header or the home page, and never move the patch list.
    const firstRowTop = await linked.evaluate(row => row.getBoundingClientRect().top);
    for (const title of ["Expression Maps", "Percussion Maps"]) {
        await libraryEditor.getByRole("button", { name: new RegExp(`^${title}`) }).click();
        const pane = libraryPage.getByRole("dialog", { name: title, exact: true });
        assert.ok(await pane.isVisible(), `${title} opens from the editor header`);
        assert.equal(await libraryPage.locator(".lmap").count(), 1, "one maps pane at a time");
        assert.equal(await linked.evaluate(row => row.getBoundingClientRect().top), firstRowTop,
            `${title} leaves the patch list where it was`);
        const gaps = await pane.evaluate(panel => {
            const box = panel.getBoundingClientRect();
            return [box.left, innerWidth - box.right, box.top, innerHeight - box.bottom].map(Math.round);
        });
        assert.ok(Math.abs(gaps[0] - gaps[1]) <= 1 && Math.abs(gaps[2] - gaps[3]) <= 1 && gaps[2] > 0,
            `${title} is centred in the window: ${gaps}`);
        assert.match(await pane.innerText(), /shared by every library/);
        await pane.getByRole("button", { name: `Close ${title}`, exact: true }).click();
    }
    await libraryEditor.getByRole("button", { name: /^Expression Maps/ }).click();
    await libraryPage.keyboard.press("Escape");
    assert.equal(await libraryPage.locator(".lmap").count(), 0, "Escape closes the maps pane");
    assert.ok(await libraryEditor.isVisible(), "Escape on the maps pane leaves the editor open");
    // A percussion map opens read-only from View, like an expression map.
    await libraryPage.evaluate(() => window.__dispatchFromCpp({ type: "setLibraryMaps", data: [{
        kind: "percussion", entityId: "drumkitmap.user.test", name: "Test snares", uses: [],
        map: { entityId: "drumkitmap.user.test", name: "Test snares", version: 2, entries: [
            { instrument: "instrument.orchestral.unpitched.snare.drum", techniques: ["pt.natural"], pitch: 36, keyswitches: [], name: "Snare", variant: "" },
            { instrument: "instrument.orchestral.unpitched.snare.drum", techniques: ["pt.tremolo", "pt.rim"], pitch: 38, keyswitches: [24], name: "Rim roll", variant: "" },
        ] },
    }] }));
    const percussionPicker = linked.locator(".ir-percussion .map-picker");
    assert.ok(await percussionPicker.getByRole("button", { name: "View", exact: true }).isDisabled(), "nothing to view without a map");
    await percussionPicker.locator(".trigger").click();
    await libraryPage.getByRole("listbox", { name: "Percussion Maps" }).getByRole("option", { name: /Test snares/ }).click();
    await percussionPicker.getByRole("button", { name: "View", exact: true }).click();
    const percussionViewer = libraryPage.getByRole("dialog", { name: "Test snares", exact: true });
    assert.match(await percussionViewer.innerText(), /drumkitmap\.user\.test · Version 2 · 2 entries · 1 instrument/);
    const viewerRows = percussionViewer.locator("tbody tr");
    assert.equal(await viewerRows.count(), 2);
    assert.match(await viewerRows.nth(1).innerText(), /2\s+snare drum\s+pt\.rim \+ pt\.tremolo\s+38 D1\s+24 \(C0\)\s+Rim roll/);
    await percussionViewer.getByRole("searchbox").fill("rim");
    assert.equal(await viewerRows.count(), 1);
    if (process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR)
        await libraryPage.screenshot({ path: path.join(process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR, "percussion-map-viewer.png") });
    await libraryPage.keyboard.press("Escape");
    assert.equal(await percussionViewer.count(), 0, "Escape closes the viewer");
    assert.ok(await libraryEditor.isVisible(), "closing the viewer leaves the editor open");
    await percussionPicker.locator(".trigger").click();
    await libraryPage.getByRole("listbox", { name: "Percussion Maps" }).getByRole("option", { name: "None", exact: true }).click();
    assert.match(await percussionPicker.locator(".trigger").innerText(), /^None/);

    // The expression map picker offers every library's maps: this patch's
    // first, favorites next, the rest by name. It searches, stars and takes
    // the keyboard; Escape closes only the list.
    const otherUse = { type: "patch", patchId: "elite-violin", libraryId: "elite", instrument: "instrument.strings.violin", label: "Elite / Violin" };
    await libraryPage.evaluate((otherUse) => window.__dispatchFromCpp({ type: "setLibraryMaps", data: [
        { kind: "expression", entityId: "x.mine", name: "Linked patch map", creator: "Me",
          uses: [{ type: "patch", patchId: "used", libraryId: "test-library", instrument: "", label: "Test library / Linked patch" }] },
        { kind: "expression", entityId: "x.elite", name: "Elite violins", sourcePath: "/maps/Elite.doricolib", uses: [otherUse] },
        { kind: "expression", entityId: "x.fav", name: "Zed favorite", favorite: true, uses: [] },
    ] }), otherUse);
    const expressionPicker = linked.locator(".ir-expr .map-picker");
    await expressionPicker.locator(".trigger").click();
    const list = libraryPage.getByRole("listbox", { name: "Expression Maps" });
    if (process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR)
        await libraryPage.screenshot({ path: path.join(process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR, "map-picker.png") });
    assert.deepEqual(await list.locator(".section").allInnerTexts(), ["SUGGESTED", "FAVORITES", "ALL MAPS"],
        "suggested, favorites, then the rest");
    assert.deepEqual(await list.locator(".row-name").allInnerTexts(), ["None", "Linked patch map", "Zed favorite", "Elite violins"]);
    assert.match(await list.getByRole("option", { name: /Linked patch map/ }).innerText(), /This patch/);
    await libraryPage.keyboard.type("elite");
    assert.deepEqual(await list.locator(".row-name").allInnerTexts(), ["None", "Elite violins"]);
    await list.getByRole("button", { name: "Add Elite violins to favorites", exact: true }).click();
    assert.ok(await libraryPage.evaluate(() => window.fixtureMessages.some(m => m.type === "setLibraryMapFavorite"
        && JSON.stringify(m.payload) === JSON.stringify(["expression", "x.elite", true]))), "the star is saved at once");
    assert.ok(await list.isVisible(), "starring leaves the list open");
    await libraryPage.keyboard.press("Enter");
    assert.equal(await list.count(), 0, "Enter chooses the highlighted map");
    assert.match(await expressionPicker.locator(".trigger").innerText(), /Elite violins/);
    await expressionPicker.locator(".trigger").click();
    await libraryPage.keyboard.press("Escape");
    assert.equal(await libraryPage.getByRole("listbox", { name: "Expression Maps" }).count(), 0, "Escape closes the list");
    assert.ok(await libraryEditor.isVisible(), "and leaves the editor open");
    // Enter on a focused filter presses it rather than choosing a map.
    await expressionPicker.locator(".trigger").click();
    await list.locator("xpath=..").getByRole("radio", { name: "Favorites", exact: true }).focus();
    await libraryPage.keyboard.press("Enter");
    assert.ok(await list.isVisible(), "the list stays open");
    assert.deepEqual(await list.locator(".section").allInnerTexts(), ["FAVORITES"]);
    assert.match(await expressionPicker.locator(".trigger").innerText(), /Elite violins/, "the map is unchanged");
    // The highlighted favorite is unstarred elsewhere and vanishes: Enter
    // then chooses nothing, rather than clearing the map.
    assert.match(await list.locator(".row.active").innerText(), /Zed favorite/);
    await libraryPage.evaluate((otherUse) => window.__dispatchFromCpp({ type: "setLibraryMaps", data: [
        { kind: "expression", entityId: "x.elite", name: "Elite violins", uses: [otherUse] },
        { kind: "expression", entityId: "x.fav", name: "Zed favorite", favorite: false, uses: [] },
    ] }), otherUse);
    assert.equal(await list.locator(".row.active").count(), 0, "nothing is highlighted");
    await list.locator("xpath=..").getByRole("searchbox").focus();
    await libraryPage.keyboard.press("Enter");
    assert.ok(await list.isVisible(), "Enter with nothing highlighted keeps the list open");
    assert.match(await expressionPicker.locator(".trigger").innerText(), /Elite violins/, "and keeps the map");
    await libraryPage.keyboard.press("Escape");
    // Cancelling the file chooser leaves import working: the next click asks again.
    await expressionPicker.locator(".trigger").click();
    const importRequests = () => libraryPage.evaluate(() =>
        window.fixtureMessages.filter(m => m.type === "chooseLibraryMapFiles").map(m => m.payload[1]));
    await libraryPage.getByRole("button", { name: "Import .doricolib…", exact: true }).click();
    const [firstRequest] = await importRequests();
    await libraryPage.evaluate((requestId) => window.__dispatchFromCpp({ type: "libraryMapImportCandidates",
        data: { kind: "expression", requestId, cancelled: true } }), firstRequest);
    await expressionPicker.locator(".trigger").click();
    await libraryPage.getByRole("button", { name: "Import .doricolib…", exact: true }).click();
    const requests = await importRequests();
    assert.equal(requests.length, 2, "a second import asks for files again");
    assert.notEqual(requests[1], firstRequest);
    await libraryPage.evaluate((requestId) => window.__dispatchFromCpp({ type: "libraryMapImportCandidates", data: {
        kind: "expression", requestId, origin: "file", errors: [], maps: [{ entityId: "x.elite", name: "Elite violins",
            version: 2, file: "/maps/Elite.doricolib", status: "newer", existingVersion: 1, references: 3 }] } }), requests[1]);
    const importDialog = libraryPage.getByRole("dialog", { name: "Import expression maps", exact: true });
    assert.match(await importDialog.innerText(), /Replaces Fiddle's copy for the 3 patches and layers using it/);
    await importDialog.getByRole("button", { name: "Cancel", exact: true }).click();
    assert.equal(await importDialog.count(), 0);
    // Classify Patch keeps its height while search results come and go.
    await libraryPage.evaluate(() => window.__dispatchFromCpp({ type: "setDoricoInstruments", data:
        ["Flute", "Alto Flute", "Bass Flute", "Oboe", "Clarinet", "Bassoon", "Horn", "Trumpet", "Trombone", "Tuba",
            "Violin", "Viola", "Cello", "Contrabass", "Harp", "Timpani"]
            .map(name => ({ name, entityID: `instrument.test.${name.toLowerCase().replace(" ", "-")}` })) }));
    await linked.getByRole("button", { name: "Classify Linked patch", exact: true }).click();
    const chooser = libraryEditor.getByRole("dialog", { name: "Classify Patch", exact: true });
    const chooserHeights = [];
    for (const query of ["", "fl", "flute", "a", "zzz"]) {
        await chooser.getByPlaceholder("Search Dorico instruments…").fill(query);
        chooserHeights.push(await chooser.evaluate(dialog => dialog.getBoundingClientRect().height));
    }
    assert.equal(new Set(chooserHeights).size, 1, `Classify Patch resizes while searching: ${chooserHeights}`);
    await chooser.getByRole("button", { name: "Cancel", exact: true }).click();
    assert.ok(await libraryEditor.isVisible(), "Escape on a maps pane leaves the editor open");
    // Layers pull library changes (Update from Library); the library never pushes.
    assert.equal(await libraryEditor.getByRole("button", { name: "Update Layers", exact: true }).count(), 0);
    await linked.getByRole("textbox", { name: "Patch name", exact: true }).fill("Unsaved draft");
    await libraryPage.evaluate(() => window.__dispatchFromCpp({ type: "setLibraryLayerStatus", data: [
        { patchId: "used", usageCount: 3 },
    ] }));
    assert.equal(await linked.getByRole("textbox", { name: "Patch name", exact: true }).inputValue(), "Unsaved draft",
        "a linkage status refresh must preserve the draft");

    // Draft history is local, including a text commit, delete/restore, batching,
    // player identity, save checkpoints and rejected saves.
    const undoDraft = libraryEditor.getByRole("button", { name: "Undo draft", exact: true });
    const redoDraft = libraryEditor.getByRole("button", { name: "Redo draft", exact: true });
    await linked.getByRole("textbox", { name: "Patch name", exact: true }).blur();
    await libraryPage.keyboard.press("Meta+z");
    assert.equal(await linked.getByRole("textbox", { name: "Patch name", exact: true }).inputValue(), "Linked patch");
    await libraryPage.keyboard.press("Meta+Shift+z");
    assert.equal(await linked.getByRole("textbox", { name: "Patch name", exact: true }).inputValue(), "Unsaved draft");
    await linked.getByRole("button", { name: "Delete", exact: true }).click();
    assert.equal(await libraryEditor.locator(".inst-row").count(), 1);
    await undoDraft.click();
    assert.equal(await libraryEditor.locator(".inst-row").count(), 2);
    await linked.getByRole("button", { name: "Duplicate", exact: true }).click();
    assert.equal(await libraryEditor.locator(".inst-row").count(), 3);
    await undoDraft.click();
    assert.equal(await libraryEditor.locator(".inst-row").count(), 2);
    await libraryPage.evaluate(() => window.__dispatchFromCpp({ type: "setPluginList", data: [
        { uid: 101, name: "Player A" }, { uid: 102, name: "Player B" },
    ] }));
    await linked.locator(".ir-vst select").selectOption("101");
    await linked.getByRole("button", { name: "⚙️" }).click();
    const firstPreview = await libraryPage.evaluate(() => window.fixtureMessages.findLast(x => x.type === "openLibraryPatchEditor").payload[0].previewId);
    await linked.locator(".ir-vst select").selectOption("102");
    await undoDraft.click();
    assert.equal(await linked.locator(".ir-vst select").inputValue(), "101");
    await linked.getByRole("button", { name: "⚙️" }).click();
    assert.equal(await libraryPage.evaluate(() => window.fixtureMessages.findLast(x => x.type === "openLibraryPatchEditor").payload[0].previewId), firstPreview);
    await libraryPage.evaluate(id => window.__dispatchFromCpp({ type: "libraryPatchPreviewChanged", data: id }), firstPreview);
    await libraryEditor.getByRole("button", { name: "Save", exact: true }).click();
    assert.equal(await libraryEditor.getByRole("button", { name: "Save", exact: true }).isDisabled(), true);
    await libraryPage.evaluate(() => window.__dispatchFromCpp({ type: "librarySaveResult", data: {
        id: "test-library", success: false, message: "Test save failure: draft kept",
    } }));
    assert.equal(await libraryEditor.isVisible(), true);
    await libraryEditor.getByRole("button", { name: "Save", exact: true }).waitFor();
    assert.equal(await libraryEditor.getByRole("button", { name: "Save", exact: true }).isEnabled(), true);
    await libraryEditor.getByRole("button", { name: "Save", exact: true }).click();
    await libraryPage.evaluate(() => window.__dispatchFromCpp({ type: "librarySaveResult", data: {
        id: "test-library", success: true,
    } }));
    await undoDraft.click();
    assert.equal(await libraryEditor.getByRole("button", { name: "Save", exact: true }).isEnabled(), true);
    await redoDraft.click();
    assert.equal(await libraryEditor.getByRole("button", { name: "Save", exact: true }).isDisabled(), true);
    await libraryPage.setViewportSize({ width: 1100, height: 700 });
    await libraryEditor.locator(".inst-content").evaluate(node => { node.scrollLeft = node.scrollWidth; });
    const actionBounds = await linked.getByRole("button", { name: "Delete", exact: true }).boundingBox();
    const panelBounds = await libraryEditor.boundingBox();
    assert.ok(actionBounds.x + actionBounds.width <= panelBounds.x + panelBounds.width,
        "right-hand patch actions must be reachable at the default window size");
    if (process.env.FIDDLE_LIBRARY_SCREENSHOT)
        await libraryPage.screenshot({ path: process.env.FIDDLE_LIBRARY_SCREENSHOT });
    await libraryPage.setViewportSize({ width: 1440, height: 1000 });
    await libraryEditor.locator(".inst-content").evaluate(node => { node.scrollLeft = 0; });
    // One quick-add ensemble is one undo step, irrespective of its row count.
    await libraryEditor.locator(".ens-card").first().click();
    assert.ok(await libraryEditor.locator(".inst-row").count() > 2);
    await undoDraft.click();
    assert.equal(await libraryEditor.locator(".inst-row").count(), 2);
    await libraryEditor.getByRole("button", { name: "+ Add Patch", exact: true }).click();
    await libraryEditor.getByRole("button", { name: "Close library editor", exact: true }).click();
    await libraryEditor.getByRole("button", { name: "Keep editing", exact: true }).click();
    assert.equal(await libraryEditor.locator(".inst-row").count(), 3);
    await libraryEditor.getByRole("button", { name: "Close library editor", exact: true }).click();
    await libraryPage.keyboard.press("Escape");
    assert.equal(await libraryEditor.isVisible(), true, "Escape must not accept the discard confirmation");
    await libraryEditor.getByRole("button", { name: "Discard changes", exact: true }).click();
    await libraryPage.evaluate(() => window.__dispatchFromCpp({ type: "setLibraryCatalogHistory", data: {
        canUndo: true, canRedo: false, undoDescription: "Save library: Test library",
    } }));
    await libraryPage.getByRole("button", { name: "Undo catalog", exact: true }).click();
    const libraryCommands = await libraryPage.evaluate(() => window.fixtureMessages);
    assert.ok(libraryCommands.some(x => x.type === "undoLibraryCatalog"));
    assert.equal(libraryCommands.some(x => x.type === "undo" || x.type === "redo"), false,
        "library operations must never dispatch project history");

    // Check for updates answers at once: the icon spins for a moment (the
    // button stays enabled), then a dated summary line reports the result.
    await libraryPage.evaluate(() => {
        window.__dispatchFromCpp({ type: "setLibraryList", data: [{ id: "checked-library", name: "Checked library" }] });
        window.__dispatchFromCpp({ type: "setLibraryMaps", data: [{ kind: "expression",
            entityId: "x.strings", name: "Strings", sourcePath: "/maps/strings.doricolib", references: [], uses: [] }] });
        window.__dispatchFromCpp({ type: "setLibraryData", data: { id: "checked-library", name: "Checked library", patches: [] } });
    });
    const checkedEditor = libraryPage.getByRole("dialog", { name: "VST LIBRARY EDITOR" });
    await checkedEditor.getByRole("button", { name: /^Expression Maps/ }).click();
    const mapsPane = libraryPage.getByRole("dialog", { name: "Expression Maps", exact: true });
    const checkButton = mapsPane.getByRole("button", { name: "Check for updates", exact: true });
    await checkButton.click();
    assert.equal(await checkButton.isEnabled(), true, "the button stays enabled while checking");
    assert.equal(await checkButton.getAttribute("aria-busy"), "true");
    assert.equal(await mapsPane.locator(".lmap-check-icon.spinning").count(), 1, "the icon spins while checking");
    assert.ok(await libraryPage.evaluate(() => window.fixtureMessages.some(m => m.type === "checkLibraryMapSources")));
    await libraryPage.evaluate(() => window.__dispatchFromCpp({ type: "libraryMapSourceStatus", data: {
        statuses: [{ kind: "expression", entityId: "x.strings", status: "newer", version: 3 }] } }));
    assert.equal(await mapsPane.locator(".lmap-check-icon.spinning").count(), 1, "an instant answer still shows the spinner briefly");
    await mapsPane.locator(".lmap-check-icon:not(.spinning)").waitFor();
    assert.match(await mapsPane.locator(".lmap-check-result").innerText(), /Checked .+ · 1 update available/);
    assert.match(await mapsPane.locator(".lmap-table").innerText(), /Newer version \(v3\)/);
    await libraryPage.close();
    // Percussion kits (docs/percussion-kits.md): one solo chair per
    // instrument, shown together under the kit in the mixer and Chair Manager.
    const block = (tail) => `instrument.percussion.other.wood.block.${tail}`;
    const kitChairs = [
        { id: "kit-high", entityID: block("high"), name: "Wood Block (High)", family: "wood", role: "solo",
          port: 1, channel: 0, ordinal: 1, displayOrder: 1, flatIndex: 16, scoreOrder: 10, kitId: "kit-a", kitName: "Wood Blocks" },
        { id: "snare", entityID: "instrument.orchestral.unpitched.snare.drum", name: "Snare", family: "wood", role: "solo",
          port: 1, channel: 1, ordinal: 1, displayOrder: 0, flatIndex: 17, scoreOrder: 11, kitId: "", kitName: "" },
        { id: "kit-low", entityID: block("low"), name: "Wood Block (Low)", family: "wood", role: "solo",
          port: 1, channel: 2, ordinal: 1, displayOrder: 2, flatIndex: 18, scoreOrder: 12, kitId: "kit-a", kitName: "Wood Blocks" },
    ];
    const kitInstruments = [
        { entityID: block("high"), name: "Wood Block", family: "wood" },
        { entityID: block("low"), name: "Wood Block", family: "wood" },
        { entityID: "instrument.orchestral.unpitched.snare.drum", name: "Snare Drum", family: "drum" },
        { entityID: "instrument.kit.wood.blocks", name: "Wood Block", family: "", kitInstruments: [block("high"), block("low")] },
    ];
    const kitMixer = await context.newPage();
    kitMixer.setDefaultTimeout(10000);
    kitMixer.on("pageerror", error => errors.push(error.message));
    await kitMixer.goto(`http://127.0.0.1:${server.address().port}/`);
    await kitMixer.waitForSelector(".mixer-container");
    await kitMixer.evaluate((chairs) => {
        window.kitMessages = [];
        window.__JUCE__ = { backend: { emitEvent: (_event, request) => window.kitMessages.push(request.params[0]) } };
        window.__dispatchFromCpp({ type: "setChairState", data: chairs });
        window.__dispatchFromCpp({ type: "setLayerCatalog", data: [
            { id: "blocks", name: "Woodblocks", libraryId: "sy", libraryName: "SY Perc", family: "percussion" }] });
        window.__dispatchFromCpp({ type: "setMixerState", data: chairs.map((chair) => ({
            id: `${chair.id}-layer`, chairId: chair.id, chairBusId: `chair:${chair.id}`, inputPort: chair.port,
            patchId: chair.kitId ? "blocks" : "snare-patch", libraryId: "sy",
            inputChannel: chair.channel, library: "SY Perc", layerName: chair.name, family: "wood", isSolo: true,
            active: true, gainDb: 0, muted: false, soloed: false, pluginUid: 0, hasPlugin: false })) });
    }, kitChairs);
    const kitBlock = kitMixer.locator(".kit-block");
    await kitBlock.waitFor();
    assert.equal(await kitBlock.count(), 1);
    assert.match(await kitBlock.locator(".kit-header").innerText(), /Wood Blocks\s*Kit · 2/);
    assert.deepEqual(await kitBlock.locator(".bridge-label").allInnerTexts(), ["Wood Block (High)", "Wood Block (Low)"],
        "the kit's chairs stay together, in kit order, though the snare sorts between them");
    assert.deepEqual(await kitMixer.locator(".folder-strips .bridge-label").allInnerTexts(),
        ["Wood Block (High)", "Wood Block (Low)", "Snare"]);
    const kitGeometry = await kitMixer.evaluate(() => {
        const box = (element) => element.getBoundingClientRect();
        const kit = document.querySelector(".kit-block");
        const headers = [...document.querySelectorAll(".folder-strips .bridge-header")].map((header) => Math.round(box(header).top));
        const bottoms = [...document.querySelectorAll(".folder-strips .inst-group")].map((group) => Math.round(box(group).bottom));
        const header = box(kit.querySelector(".kit-header")), chairs = box(kit.querySelector(".kit-chairs"));
        const next = kit.nextElementSibling;
        return { headerLeft: header.left, headerRight: header.right, chairsLeft: chairs.left, chairsRight: chairs.right,
            nextLeft: next ? box(next).left : null, nextDividerTop: next ? Math.round(box(next).top) : null,
            folderTop: Math.round(box(kit.parentElement).top),
            headers: [...new Set(headers)], bottoms: [...new Set(bottoms)] };
    });
    // The header spans its chairs and reaches the next chair's divider; that
    // divider (like every chair's) runs from the top.
    assert.ok(kitGeometry.headerLeft <= kitGeometry.chairsLeft + 1 && kitGeometry.headerRight >= kitGeometry.chairsRight,
        `kit header spans its chairs: ${JSON.stringify(kitGeometry)}`);
    assert.ok(Math.abs(kitGeometry.headerRight - kitGeometry.nextLeft) <= 1, `kit header meets the next divider: ${JSON.stringify(kitGeometry)}`);
    assert.equal(kitGeometry.nextDividerTop, kitGeometry.folderTop, `the next chair's divider runs to the top: ${JSON.stringify(kitGeometry)}`);
    assert.equal(kitGeometry.headers.length, 1, `chair headers line up with and without a kit: ${kitGeometry.headers}`);
    assert.equal(kitGeometry.bottoms.length, 1, `chairs end at the same height: ${kitGeometry.bottoms}`);
    if (process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR)
        await kitMixer.screenshot({ path: path.join(process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR, "kit-mixer.png") });
    // Kit layers: the same patch on the kit's chairs is linked.
    const kitMessage = () => kitMixer.evaluate(() => window.kitMessages.at(-1));
    await kitBlock.locator(".inst-group").first().getByRole("button", { name: "Edit details…", exact: true }).click();
    const kitDetails = kitMixer.getByRole("dialog", { name: /^Layer details for/ });
    assert.match(await kitDetails.innerText(), /Linked across the 2 chairs of Wood Blocks/);
    await kitDetails.getByRole("button", { name: "Delete from 2 kit chairs", exact: true }).click();
    assert.deepEqual(await kitMessage(), { type: "removeChairLayer", payload: ["kit-high-layer", true] });
    await kitBlock.locator(".inst-group").first().getByRole("button", { name: "Edit details…", exact: true }).click();
    await kitDetails.getByRole("button", { name: "Delete from this chair only", exact: true }).click();
    assert.deepEqual(await kitMessage(), { type: "removeChairLayer", payload: ["kit-high-layer"] });
    // The snare isn't in the kit: an ordinary layer.
    await kitMixer.locator(".folder-strips > .inst-group").getByRole("button", { name: "Edit details…", exact: true }).click();
    assert.doesNotMatch(await kitDetails.innerText(), /Linked across/);
    assert.equal(await kitDetails.getByRole("button", { name: "Delete layer", exact: true }).count(), 1);
    await kitDetails.getByRole("button", { name: "Close", exact: true }).click();
    // Adding a layer to a kit chair offers every chair in the kit.
    await kitBlock.getByRole("button", { name: "Add a layer to Wood Block (Low)", exact: true }).click();
    const kitPicker = kitMixer.getByRole("dialog", { name: "Add layer to Wood Block (Low)", exact: true });
    const kitScope = kitPicker.getByRole("checkbox", { name: /Add to every chair in Wood Blocks \(2 chairs\), linked/ });
    assert.equal(await kitScope.isChecked(), true);
    await kitPicker.getByRole("button", { name: /Woodblocks/ }).click();
    assert.deepEqual(await kitMessage(), { type: "assignPatchToChair", payload: [{ chairId: "kit-low", patchId: "blocks", kit: true }] });
    await kitBlock.getByRole("button", { name: "Add a layer to Wood Block (Low)", exact: true }).click();
    await kitScope.uncheck();
    await kitPicker.getByRole("button", { name: /Woodblocks/ }).click();
    assert.deepEqual(await kitMessage(), { type: "assignPatchToChair", payload: [{ chairId: "kit-low", patchId: "blocks" }] });
    await kitMixer.close();

    const kitManagerPage = await openTool("chairs");
    await kitManagerPage.evaluate(({ chairs, instruments }) => {
        window.__dispatchFromCpp({ type: "setChairState", data: chairs });
        window.__dispatchFromCpp({ type: "setDoricoInstruments", data: instruments });
    }, { chairs: kitChairs, instruments: kitInstruments });
    const kitManager = kitManagerPage.getByRole("dialog", { name: "Chair Manager", exact: true });
    const kitSection = kitManager.getByRole("region", { name: "Kit Wood Blocks", exact: true });
    assert.equal(await kitSection.locator("article.chair-row").count(), 2);
    assert.match(await kitSection.innerText(), /Kit · 2 instruments, each on its own channel/);
    assert.match(await kitSection.locator("article.chair-row").first().innerText(), /Solo player · in kit/);
    assert.equal(await kitSection.getByRole("combobox").count(), 0, "a kit's chairs are always solo players");
    assert.equal(await kitManager.getByRole("combobox", { name: "Player type for Snare", exact: true }).count(), 1);
    const lastMessage = () => kitManagerPage.evaluate(() => window.fixtureMessages.at(-1));
    const kitName = kitSection.getByRole("textbox", { name: "Name for kit Wood Blocks", exact: true });
    await kitName.fill("Blocks");
    await kitName.press("Enter");
    assert.deepEqual(await lastMessage(), { type: "renameKit", payload: [{ kitId: "kit-a", name: "Blocks" }] });
    await kitSection.getByRole("button", { name: "Delete Kit", exact: true }).click();
    await kitSection.getByRole("button", { name: "Delete 2 chairs", exact: true }).click();
    assert.deepEqual(await lastMessage(), { type: "deleteKit", payload: ["kit-a"] });
    // Add an instrument to the kit: a solo chair with the kit's ID and name.
    await kitSection.getByRole("button", { name: "Add Instrument", exact: true }).click();
    const addDialog = kitManager.getByRole("region", { name: "Add Chair", exact: true });
    assert.match(await addDialog.innerText(), /Add to Wood Blocks/);
    await addDialog.getByRole("searchbox").fill("snare");
    await addDialog.getByRole("button", { name: /Snare Drum/ }).click();
    assert.deepEqual(await lastMessage(), { type: "createChair", payload: [{
        entityID: "instrument.orchestral.unpitched.snare.drum", family: "wood", role: "solo",
        name: "Snare Drum", kitId: "kit-a", kitName: "Wood Blocks" }] });
    // A Dorico kit from the search is a preset: edit its instruments, then create.
    await kitManager.getByRole("button", { name: "Add Chair", exact: true }).click();
    await addDialog.getByRole("searchbox").fill("wood");
    const kitPreset = addDialog.getByRole("button", { name: /Kit · 2 instruments/ });
    assert.match(await kitPreset.innerText(), /Wood Block, Wood Block/);
    await kitPreset.click();
    assert.match(await addDialog.innerText(), /Add Kit/);
    assert.equal(await addDialog.getByRole("textbox", { name: "Kit name", exact: true }).inputValue(), "Wood Block");
    assert.deepEqual(await addDialog.locator(".kit-draft-row strong").allInnerTexts(), ["Wood Block (High)", "Wood Block (Low)"]);
    await addDialog.getByRole("searchbox").fill("snare");
    await addDialog.getByRole("button", { name: /Snare Drum/ }).click();
    await addDialog.getByRole("button", { name: "Remove Wood Block (Low)", exact: true }).click();
    await addDialog.getByRole("button", { name: "Create Kit · 2 chairs", exact: true }).click();
    assert.deepEqual(await lastMessage(), { type: "createKit", payload: [{ name: "Wood Block", family: "wood", instruments: [
        { entityID: block("high"), name: "Wood Block" },
        { entityID: "instrument.orchestral.unpitched.snare.drum", name: "Snare Drum" }] }] });
    // A custom kit starts empty.
    await kitManager.getByRole("button", { name: "Add Chair", exact: true }).click();
    await addDialog.getByRole("button", { name: "Make a custom kit", exact: true }).click();
    assert.equal(await addDialog.getByRole("button", { name: /^Create Kit/ }).isDisabled(), true);
    await addDialog.getByRole("button", { name: "Cancel", exact: true }).click();
    if (process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR)
        await kitManagerPage.screenshot({ path: path.join(process.env.FIDDLE_LAYOUT_SCREENSHOT_DIR, "kit-chairs.png") });
    await kitManagerPage.close();

    assert.deepEqual(errors, [], "no browser runtime errors");
    console.log("PASS: chair layout, mixer Undo, project settings, audio diagnostics, library status, and separate library history");
} finally {
    await browser?.close();
    await new Promise(resolve => server.close(resolve));
}
