#!/usr/bin/env node
/**
 * X58: OpenClaw plugin per-message capture.
 *
 * Runs under any node >= 22.6 that can import .ts: Node >= 23.6 strips
 * types natively (process.features.typescript); older builds get a re-exec
 * under --experimental-transform-types where supported (Node 22.7–25),
 * else --experimental-strip-types. Node 26 removed the transform flag, so
 * it is probed, never assumed. Never touches the live HOME or a real
 * Ragger — HOME points at a temp dir holding a fake ~/.ragger/token and
 * capture goes to tests/plugins/fake_ragger.py.
 *
 * Checks (X58):
 *  * agent_end with a user message, an assistant message (content parts,
 *    tool call included) and a toolResult message -> exactly 2 POSTs to
 *    /message, right roles, same session_guid, agent "openclaw",
 *    created_ms from the host timestamps, no /turn;
 *  * firing again with the same messages -> no new POSTs (dedup);
 *  * a second run's new messages -> 2 more POSTs under its own session;
 *  * incognito shape (messages: []) -> no POSTs;
 *  * fake --fail -> no exception escapes the handler, no unhandled
 *    rejection.
 */
import { spawn, spawnSync } from "node:child_process";
import { mkdtempSync, mkdirSync, writeFileSync, readFileSync, existsSync } from "node:fs";
import http from "node:http";
import net from "node:net";
import os from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";

const SELF = fileURLToPath(import.meta.url);

// --- TS gate: ensure this process can import .ts --------------------------
if (!process.features?.typescript) {
  const accepts = (flag) =>
    spawnSync(process.execPath, [flag, "-e", ""], { stdio: "ignore" }).status === 0;
  const flag = ["--experimental-transform-types", "--experimental-strip-types"].find(accepts);
  if (!flag) {
    console.error("FAIL: this node build cannot run TypeScript (need node >= 22.6)");
    process.exit(1);
  }
  const r = spawnSync(
    process.execPath,
    [flag, "--no-warnings", SELF, ...process.argv.slice(2)],
    { stdio: "inherit" },
  );
  process.exit(r.status ?? 1);
}

process.on("unhandledRejection", (err) => {
  console.error("FAIL: unhandled rejection:", err);
  process.exit(1);
});

const REPO = path.resolve(path.dirname(SELF), "..", "..");
const FAKE = path.join(REPO, "tests", "plugins", "fake_ragger.py");

// --- fake HOME before any plugin import (module scope reads $HOME) ------
const FAKE_HOME = mkdtempSync(path.join(os.tmpdir(), "x58-openclaw-home-"));
mkdirSync(path.join(FAKE_HOME, ".ragger"));
writeFileSync(path.join(FAKE_HOME, ".ragger", "token"), "test-token\n");
process.env.HOME = FAKE_HOME;

// --- helpers -------------------------------------------------------------
let failures = 0;
function check(name, ok, detail) {
  if (ok) {
    console.log(`ok: ${name}`);
  } else {
    failures += 1;
    console.log(`FAIL: ${name}${detail ? ` — ${detail}` : ""}`);
  }
}

function freePort() {
  return new Promise((resolve, reject) => {
    const srv = net.createServer();
    srv.listen(0, "127.0.0.1", () => {
      const { port } = srv.address();
      srv.close(() => resolve(port));
    });
    srv.on("error", reject);
  });
}

async function waitForHealth(port, timeoutMs = 5000) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    try {
      const r = await fetch(`http://127.0.0.1:${port}/health`);
      if (r.ok) return;
    } catch {
      /* not up yet */
    }
    await new Promise((r) => setTimeout(r, 100));
  }
  throw new Error(`fake_ragger did not start on port ${port}`);
}

function readPosts(logPath) {
  if (!existsSync(logPath)) return [];
  return readFileSync(logPath, "utf-8")
    .split("\n")
    .filter((l) => l.trim())
    .map((l) => JSON.parse(l))
    .filter((e) => e.method === "POST")
    .map((e) => ({ path: e.path, body: JSON.parse(e.body || "{}") }));
}

async function waitForCount(logPath, n, timeoutMs = 5000) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    if (readPosts(logPath).length >= n) return true;
    await new Promise((r) => setTimeout(r, 50));
  }
  return false;
}

async function waitFor(logPath, pred, timeoutMs = 5000) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    if (pred(readPosts(logPath))) return true;
    await new Promise((r) => setTimeout(r, 50));
  }
  return false;
}

function waitForPort(port, timeoutMs = 5000) {
  const deadline = Date.now() + timeoutMs;
  return new Promise((resolve, reject) => {
    const tryOnce = () => {
      const sock = net.connect(port, "127.0.0.1");
      sock.once("connect", () => { sock.end(); resolve(); });
      sock.once("error", () => {
        if (Date.now() > deadline) reject(new Error(`port ${port} never opened`));
        else setTimeout(tryOnce, 100);
      });
    };
    tryOnce();
  });
}

const fakes = [];
function startFake(port, logPath, fail) {
  const args = [FAKE, String(port), logPath];
  if (fail) args.push("--fail");
  const proc = spawn("python3", args, { stdio: "ignore" });
  fakes.push(proc);
  return proc;
}
function stopFakes() {
  for (const p of fakes) {
    try { p.kill("SIGTERM"); } catch { /* already gone */ }
  }
}

// --- fake plugin api ------------------------------------------------------
const handlers = new Map();
const registeredTools = new Map();
let registeredService = null;
const api = {
  pluginConfig: {},
  logger: { info() {}, warn() {}, error() {} },
  registerTool(tool) { registeredTools.set(tool.name, tool); },
  registerService(svc) { registeredService = svc; },
  on(name, handler) { handlers.set(name, handler); },
};

// --- run ------------------------------------------------------------------
try {
  const { default: plugin } = await import(
    path.join(REPO, "openclaw-plugin", "index.ts")
  );

  const port = await freePort();
  const logPath = path.join(FAKE_HOME, "requests.log");
  startFake(port, logPath, false);
  await waitForHealth(port);

  api.pluginConfig = { serverUrl: `http://127.0.0.1:${port}`, transport: "http" };
  plugin.register(api);
  check("hooks registered (before_prompt_build + agent_end)",
    handlers.has("before_prompt_build") && handlers.has("agent_end"),
    `got [${[...handlers.keys()]}]`);
  await registeredService.start();

  const agentEnd = handlers.get("agent_end");
  const T0 = 1700000000000;
  const event1 = {
    success: true,
    runId: "run-1",
    messages: [
      { role: "user", content: "hello openclaw", timestamp: T0 },
      {
        role: "assistant",
        content: [
          { type: "thinking", thinking: "hmm" },
          { type: "text", text: "hi there" },
          { type: "toolCall", id: "tc1", name: "bash", arguments: { cmd: "ls" } },
        ],
        model: "some-model",
        timestamp: T0 + 1000,
      },
      {
        role: "toolResult",
        toolCallId: "tc1",
        toolName: "bash",
        content: [{ type: "text", text: "tool output" }],
        isError: false,
        timestamp: T0 + 1500,
      },
    ],
  };

  await agentEnd(event1);
  check("first agent_end: 2 POSTs arrive", await waitForCount(logPath, 2),
    `got ${readPosts(logPath).length}`);

  let posts = readPosts(logPath).filter((p) => p.path === "/message");
  check("exactly 2 POSTs to /message, none to /turn",
    posts.length === 2 && readPosts(logPath).every((p) => p.path !== "/turn"),
    JSON.stringify(readPosts(logPath).map((p) => p.path)));
  const [pUser, pAsst] = posts;
  check("roles user then assistant",
    pUser?.body.role === "user" && pAsst?.body.role === "assistant",
    JSON.stringify(posts.map((p) => p.body.role)));
  check("texts: user raw, assistant text parts only",
    pUser?.body.text === "hello openclaw" && pAsst?.body.text === "hi there",
    JSON.stringify(posts.map((p) => p.body.text)));
  check("same session_guid on both",
    pUser?.body.session_guid === "run-1" && pAsst?.body.session_guid === "run-1");
  check("agent is openclaw",
    pUser?.body.agent === "openclaw" && pAsst?.body.agent === "openclaw");
  check("created_ms from host timestamps",
    pUser?.body.created_ms === T0 && pAsst?.body.created_ms === T0 + 1000,
    JSON.stringify(posts.map((p) => p.body.created_ms)));
  check("assistant model carried through", pAsst?.body.model === "some-model",
    String(pAsst?.body.model));
  check("toolResult message not posted",
    !posts.some((p) => JSON.stringify(p.body).includes("tool output")));

  // Re-fire the same event: dedup posts nothing twice.
  await agentEnd(event1);
  await new Promise((r) => setTimeout(r, 400));
  check("re-fired agent_end with same messages: no new POSTs",
    readPosts(logPath).length === 2, `got ${readPosts(logPath).length}`);

  // A second run posts its own new messages under its own session id.
  const event2 = {
    success: true,
    runId: "run-2",
    messages: [
      { role: "user", content: "again", timestamp: T0 + 5000 },
      { role: "assistant", content: [{ type: "text", text: "done" }], timestamp: T0 + 6000 },
    ],
  };
  await agentEnd(event2);
  check("second run: 2 more POSTs", await waitForCount(logPath, 4),
    `got ${readPosts(logPath).length}`);
  posts = readPosts(logPath);
  check("second run uses its own session_guid",
    posts.slice(2, 4).every((p) => p.body.session_guid === "run-2"));

  // Incognito (host strips messages): post nothing.
  const before = readPosts(logPath).length;
  await agentEnd({ success: true, runId: "run-3", messages: [] });
  await new Promise((r) => setTimeout(r, 300));
  check("incognito (messages: []): no POSTs",
    readPosts(logPath).length === before);

  // X73: memory_note / memory_decision carry the last-seen model. agent_end
  // (event1) set lastModel = "some-model" (the assistant message's model);
  // event2/incognito left it unchanged. Placed after the capture count checks
  // so these two extra POSTs do not shift them.
  const noteTool = registeredTools.get("memory_note");
  const decTool = registeredTools.get("memory_decision");
  check("memory_note + memory_decision tools registered",
    !!noteTool && !!decTool, `tools=[${[...registeredTools.keys()]}]`);
  if (noteTool) {
    await noteTool.execute("tc-note", { text: "x73 note", session: "run-1" });
    check("x73_memory_note_includes_model",
      await waitFor(logPath, (ps) => ps.some(
        (p) => p.path === "/memory/note" && p.body.model === "some-model")),
      JSON.stringify(readPosts(logPath).filter((p) => p.path === "/memory/note")));
  }
  if (decTool) {
    await decTool.execute("tc-dec",
      { text: "x73 decision", trigger: "when x", session: "run-1" });
    check("x73_memory_decision_includes_model",
      await waitFor(logPath, (ps) => ps.some(
        (p) => p.path === "/decision" && p.body.model === "some-model")),
      JSON.stringify(readPosts(logPath).filter((p) => p.path === "/decision")));
  }

  // X71: session_end boundary — only a genuine switch (new/reset) hard-closes.
  const sessionEnd = handlers.get("session_end");
  check("session_end hook registered", typeof sessionEnd === "function",
    `keys=[${[...handlers.keys()]}]`);
  await sessionEnd({ sessionId: "oc-new", reason: "new" });
  check("session_end(new) posts one boundary",
    await waitFor(logPath, (ps) => ps.some((p) => p.path === "/session/oc-new/boundary")),
    "no boundary POST");
  await sessionEnd({ sessionId: "oc-reset", reason: "reset" });
  check("session_end(reset) posts one boundary",
    await waitFor(logPath, (ps) => ps.some((p) => p.path === "/session/oc-reset/boundary")),
    "no boundary POST");
  let b0 = readPosts(logPath).length;
  await sessionEnd({ sessionId: "oc-shut", reason: "shutdown" });
  await sessionEnd({ sessionId: "oc-restart", reason: "restart" });
  await sessionEnd({ sessionId: "oc-idle", reason: "idle" });
  await sessionEnd({ sessionId: "oc-comp", reason: "compaction" });
  await new Promise((r) => setTimeout(r, 300));
  check("session_end(shutdown/restart/idle/compaction) sends no boundary",
    readPosts(logPath).length === b0, `got ${readPosts(logPath).length - b0} new`);

  // ===== OC2: model id from ctx, interrupted turns, ended-transcript repair =====

  // 2a: a captured message carries the model read from ctx.modelId.
  const T_OC = 1700010000000;
  await agentEnd(
    {
      success: true,
      runId: "run-ctx-model",
      messages: [{ role: "user", content: "ctx model probe", timestamp: T_OC }],
    },
    { modelId: "ctx-model-abc" },
  );
  check("oc2_model_from_ctx_modelId",
    await waitFor(logPath, (ps) => ps.some((p) =>
      p.path === "/message" && p.body.session_guid === "run-ctx-model" &&
      p.body.model === "ctx-model-abc")),
    JSON.stringify(readPosts(logPath).filter((p) => p.body?.session_guid === "run-ctx-model")));

  // 2b: run_stopped marks the run; a later agent_end for the same session
  // (success:false — an interrupted turn) is still captured, not suppressed.
  const runStopped = handlers.get("run_stopped");
  check("oc2_run_stopped_hook_registered", typeof runStopped === "function",
    `keys=[${[...handlers.keys()]}]`);
  if (runStopped) {
    const ret = runStopped({
      source: "client",
      sessions: [{ agentId: "agent-1", sessionKey: "sk-stopped" }],
      runIds: ["run-stopped-1"],
    });
    check("oc2_run_stopped_returns_no_promise",
      !(ret && typeof ret.then === "function"), String(ret));
    const beforeStopped = readPosts(logPath).length;
    await agentEnd({
      success: false,
      runId: "run-stopped-1",
      messages: [
        { role: "user", content: "interrupted prompt", timestamp: T_OC + 1000 },
        { role: "assistant", content: "cut off mid-sentence", timestamp: T_OC + 2000 },
      ],
    });
    check("oc2_run_stopped_then_agent_end_still_posts",
      await waitFor(logPath, (ps) => ps.some((p) =>
        p.path === "/message" && p.body.session_guid === "run-stopped-1")),
      `new=${readPosts(logPath).length - beforeStopped}`);
  }

  // 2c: ended-transcript repair path.
  // shutdown/restart share a 2-second drain: ZERO tail reads, no POST.
  let tailReads = 0;
  const shutdownCtx = {
    endedTranscript: {
      available: true,
      readTail: async () => {
        tailReads += 1;
        return { messages: [], totalMessages: 0, truncated: false };
      },
    },
  };
  await sessionEnd({ sessionId: "oc-shut-tail", reason: "shutdown" }, shutdownCtx);
  await sessionEnd({ sessionId: "oc-restart-tail", reason: "restart" }, shutdownCtx);
  await new Promise((r) => setTimeout(r, 200));
  check("oc2_shutdown_restart_zero_tail_reads", tailReads === 0, `tailReads=${tailReads}`);

  // available:false is an explicit non-result: throws nothing, POSTs nothing.
  const beforeUnavail = readPosts(logPath).length;
  let threwUnavail = false;
  try {
    await sessionEnd(
      { sessionId: "oc-unavail", reason: "idle" },
      { endedTranscript: { available: false, reason: "conversation-access-required" } },
    );
  } catch (err) {
    threwUnavail = true;
  }
  await new Promise((r) => setTimeout(r, 200));
  check("oc2_endedTranscript_unavailable_no_throw_no_post",
    !threwUnavail && readPosts(logPath).length === beforeUnavail,
    `threw=${threwUnavail} new=${readPosts(logPath).length - beforeUnavail}`);

  // available:true: readTail is awaited with positive bounds and only unseen
  // messages POST. Seed the cursor with one message via agent_end (keyed by
  // sessionId) so the repair must skip it and post only the unseen one.
  await agentEnd(
    {
      success: true,
      sessionId: "oc-repair",
      messages: [{ id: "repair-1", role: "user", content: "seen user msg", timestamp: T_OC + 9000 }],
    },
    { modelId: "ctx-model-abc" },
  );
  await waitFor(logPath, (ps) => ps.some((p) => p.body?.session_guid === "oc-repair"));
  let repairBounds = null;
  const repairCtx = {
    endedTranscript: {
      available: true,
      readTail: async (opts) => {
        repairBounds = opts;
        return {
          messages: [
            { id: "repair-1", role: "user", content: "seen user msg", timestamp: T_OC + 9000 },
            { id: "repair-2", role: "assistant", content: "missed assistant msg", timestamp: T_OC + 9500 },
          ],
          totalMessages: 2, truncated: false,
        };
      },
    },
  };
  await sessionEnd({ sessionId: "oc-repair", reason: "new" }, repairCtx);
  check("oc2_readTail_called_with_positive_bounds",
    typeof repairBounds?.maxMessages === "number" && repairBounds.maxMessages > 0 &&
    typeof repairBounds?.maxBytes === "number" && repairBounds.maxBytes > 0,
    JSON.stringify(repairBounds));
  check("oc2_repair_posts_only_unseen",
    await waitFor(logPath, (ps) => ps.filter((p) =>
      p.path === "/message" && p.body?.session_guid === "oc-repair").length === 2),
    JSON.stringify(readPosts(logPath).filter((p) => p.body?.session_guid === "oc-repair")));

  // ===== OC3: memory capability (provider runtime) =====

  // Old-host compatibility: the `api` stub used for every check above has NO
  // registerMemoryCapability, and register() completed anyway — tools, hooks
  // and the service all registered (rule 5: feature-detect, never throw).
  check("oc3_old_host_without_capability_api_still_registers",
    !("registerMemoryCapability" in api) &&
    registeredTools.size >= 9 &&
    handlers.has("before_prompt_build") && handlers.has("agent_end") &&
    typeof registeredService?.start === "function",
    `tools=${registeredTools.size} hooks=[${[...handlers.keys()]}]`);

  // The provider-runtime section needs per-route canned responses (scored
  // search hits, a degraded health body, a 500 on one get). fake_ragger.py
  // answers every route with one payload and is shared by other plugin tests,
  // so this section is served by a tiny in-test server instead.
  const canned = { healthMode: "ok", storePosts: 0, searchCalls: 0 };
  const cannedServer = http.createServer((req, res) => {
    let body = "";
    req.on("data", (c) => (body += c));
    req.on("end", () => {
      const send = (status, obj) => {
        const payload = JSON.stringify(obj);
        res.writeHead(status, { "Content-Type": "application/json" });
        res.end(payload);
      };
      const url = req.url || "";
      if (url === "/health")
        return send(200, canned.healthMode === "degraded"
          ? { status: "ok", degraded: true, memories: 3 }
          : { status: "ok", degraded: false, memories: 3 });
      if (url === "/memory/search") {
        canned.searchCalls += 1;
        return send(200, { results: [
          { id: "knowledge:1", layer: "knowledge", score: 0.91, snippet: "high scoring hit" },
          { id: "knowledge:2", layer: "knowledge", score: 0.12, snippet: "low scoring hit" },
        ] });
      }
      if (url === "/memory/get") {
        const ids = (JSON.parse(body || "{}").ids) ?? [];
        const ref = String(ids[0] ?? "");
        if (ref === "boom:1") return send(500, { error: "boom" });
        // The real daemon answers row reads with "items", not "results"
        // (src/sqlite/agent_read.cpp:1048) — mirror that exactly here, or
        // this mock will keep a broken get() green.
        if (ref === "knowledge:1")
          return send(200, { items: [{ id: "knowledge:1", layer: "knowledge", text: "full row text one" }] });
        return send(200, { items: [{ id: ref, error: "not found" }] });
      }
      if (url === "/store") {
        canned.storePosts += 1;
        return send(200, { id: "77", status: "stored", kind: "note" });
      }
      return send(200, { message_id: 1 });
    });
  });
  const capPort = await freePort();
  await new Promise((resolve, reject) => {
    cannedServer.once("error", reject);
    cannedServer.listen(capPort, "127.0.0.1", resolve);
  });

  // A second plugin instance against a modern-host stub api that DOES expose
  // registerMemoryCapability. The service must start so the provider shares
  // the initialized transport.
  let capability = null;
  let capService = null;
  const capApi = {
    pluginConfig: { serverUrl: `http://127.0.0.1:${capPort}`, transport: "http" },
    logger: { info() {}, warn() {}, error() {} },
    registerTool() {},
    registerService(svc) { capService = svc; },
    on() {},
    registerMemoryCapability(cap) { capability = cap; },
  };
  plugin.register(capApi);
  check("oc3_capability_registered_on_modern_host",
    !!capability?.providerRuntime && typeof capability.providerRuntime.open === "function",
    JSON.stringify(Object.keys(capability ?? {})));

  // The OC1 config flag lets an operator opt out of the native provider.
  let capabilityOff = null;
  plugin.register({
    pluginConfig: { serverUrl: `http://127.0.0.1:${capPort}`, transport: "http", registerMemoryCapability: false },
    logger: { info() {}, warn() {}, error() {} },
    registerTool() {},
    registerService() {},
    on() {},
    registerMemoryCapability(cap) { capabilityOff = cap; },
  });
  check("oc3_config_flag_off_skips_registration", capabilityOff === null);

  await capService.start();
  let assertCalls = 0;
  const callerCtx = {
    authority: {
      kind: "session", sessionKey: "sk-oc3", sandboxed: false,
      audience: { kind: "owner-private", agentId: "agent-oc3" },
    },
    assertCurrent() { assertCalls += 1; },
  };
  const opened = await capability.providerRuntime.open({ agentId: "agent-oc3", context: callerCtx });
  const provider = opened?.provider;
  check("oc3_open_returns_provider", !!provider, JSON.stringify(opened));

  // capabilities: exactly the five declared fields, with the declared values.
  const caps = provider?.capabilities ?? {};
  check("oc3_capabilities_exact_fields",
    JSON.stringify(Object.keys(caps).sort()) ===
      JSON.stringify(["candidates", "pagination", "projectFilter", "sources", "store"]) &&
    Array.isArray(caps.sources) && caps.sources.length === 1 && caps.sources[0] === "memory" &&
    caps.pagination === false &&
    Array.isArray(caps.candidates) && caps.candidates.length === 1 && caps.candidates[0] === "trigger" &&
    caps.projectFilter === false && caps.store === true,
    JSON.stringify(caps));

  // search drops a hit below minScore and maps the survivor to
  // {reference, excerpt, score}.
  const page = await provider.search({ query: "q", minScore: 0.5 });
  check("oc3_search_drops_hit_below_minScore",
    page?.hits?.length === 1 &&
    page.hits[0].reference?.providerId === "ragger" &&
    page.hits[0].reference?.id === "knowledge:1" &&
    page.hits[0].excerpt === "high scoring hit" &&
    page.hits[0].score === 0.91,
    JSON.stringify(page));
  check("oc3_search_calls_assertCurrent", assertCalls > 0, `assertCalls=${assertCalls}`);

  // get: full text on a known reference, not_found on an unknown one, and a
  // 500 throws (never an empty success).
  const got = await provider.get({ reference: { providerId: "ragger", id: "knowledge:1" } });
  check("oc3_get_returns_full_text",
    got?.status === "ok" && got.text === "full row text one" &&
    got.reference?.id === "knowledge:1",
    JSON.stringify(got));
  const miss = await provider.get({ reference: { providerId: "ragger", id: "knowledge:404" } });
  check("oc3_get_unknown_reference_not_found", miss?.status === "not_found", JSON.stringify(miss));
  let getThrew = false;
  try {
    await provider.get({ reference: { providerId: "ragger", id: "boom:1" } });
  } catch {
    getThrew = true;
  }
  check("oc3_get_500_throws", getThrew);

  // health maps all three states: ready, degraded (body flag), unavailable
  // (daemon unreachable — a separate instance whose transport never came up).
  const hReady = await provider.health();
  check("oc3_health_ready", hReady?.status === "ready", JSON.stringify(hReady));
  canned.healthMode = "degraded";
  const hDeg = await provider.health();
  check("oc3_health_degraded", hDeg?.status === "degraded", JSON.stringify(hDeg));
  canned.healthMode = "ok";

  // store: stored with a round-trippable "<layer>:<id>" reference; 70 KiB and
  // empty text rejected locally without a POST.
  const st = await provider.store({ text: "a durable fact", tags: ["oc3"] });
  check("oc3_store_stored_with_typed_reference",
    st?.status === "stored" && st.reference?.providerId === "ragger" &&
    st.reference?.id === "knowledge:77",
    JSON.stringify(st));
  const storePostsBefore = canned.storePosts;
  const big = await provider.store({ text: "x".repeat(70 * 1024) });
  check("oc3_store_70KiB_rejected_without_post",
    big?.status === "rejected" && typeof big.reason === "string" &&
    canned.storePosts === storePostsBefore,
    JSON.stringify({ status: big?.status, newPosts: canned.storePosts - storePostsBefore }));
  const empty = await provider.store({ text: "   " });
  check("oc3_store_empty_rejected_without_post",
    empty?.status === "rejected" && canned.storePosts === storePostsBefore,
    JSON.stringify(empty));

  // An audience naming another agent is rejected at open.
  const other = await capability.providerRuntime.open({
    agentId: "agent-oc3",
    context: {
      authority: { kind: "session", sessionKey: "sk-x", sandboxed: false,
                   audience: { kind: "owner-private", agentId: "someone-else" } },
      assertCurrent() {},
    },
  });
  check("oc3_audience_naming_other_agent_rejected",
    !other.provider && typeof other.error === "string", JSON.stringify(other));

  // close twice does not throw, and closing one lease must not stop the
  // shared service: a fresh lease still searches through the same transport.
  let closeThrew = false;
  try {
    await provider.close();
    await provider.close();
  } catch {
    closeThrew = true;
  }
  check("oc3_close_twice_does_not_throw", !closeThrew);
  const reopened = await capability.providerRuntime.open({ agentId: "agent-oc3", context: callerCtx });
  const page2 = await reopened?.provider?.search({ query: "q" });
  check("oc3_close_does_not_stop_shared_service", page2?.hits?.length === 2,
    JSON.stringify(page2));

  // health: unreachable daemon -> unavailable (transport never initialized).
  const deadPort = await freePort();
  let deadCapability = null;
  let deadService = null;
  plugin.register({
    pluginConfig: { serverUrl: `http://127.0.0.1:${deadPort}`, transport: "http" },
    logger: { info() {}, warn() {}, error() {} },
    registerTool() {},
    registerService(svc) { deadService = svc; },
    on() {},
    registerMemoryCapability(cap) { deadCapability = cap; },
  });
  await deadService.start();
  const deadProvider = (await deadCapability.providerRuntime.open({
    agentId: "agent-oc3",
    context: { authority: { kind: "host", operation: "status" }, assertCurrent() {} },
  })).provider;
  const hDead = await deadProvider.health();
  check("oc3_health_unavailable_when_unreachable", hDead?.status === "unavailable",
    JSON.stringify(hDead));

  // ===== OC4: recall — tool names, trigger candidates, no double injection =====

  // 4a: the capability declares the read-only recall tools, never a writer.
  check("oc4_recallToolNames_read_only_only",
    Array.isArray(capability?.recallToolNames) &&
    JSON.stringify([...capability.recallToolNames].sort()) ===
      JSON.stringify(["document_search", "memory_get", "memory_search", "memory_timeline"]),
    JSON.stringify(capability?.recallToolNames));

  // 4b: capabilities.candidates now declares "trigger" (empty in OC3) and the
  // provider exposes a candidates() method.
  check("oc4_candidates_method_present_and_trigger_declared",
    typeof reopened?.provider?.candidates === "function" &&
    Array.isArray(reopened.provider.capabilities.candidates) &&
    reopened.provider.capabilities.candidates.length === 1 &&
    reopened.provider.capabilities.candidates[0] === "trigger",
    JSON.stringify(reopened?.provider?.capabilities?.candidates));

  // candidates({kind:"project"}) rejects — only "trigger" is declared.
  let projRejected = false;
  try { await reopened.provider.candidates({ kind: "project" }); }
  catch { projRejected = true; }
  check("oc4_candidates_project_kind_rejects", projRejected);

  // candidates({kind:"trigger"}) is accepted and returns a page (cannedServer
  // has no /memory/timeline route, so hits are empty — but it must not throw).
  let trigOk = false, trigErr = "";
  try {
    const page = await reopened.provider.candidates({ kind: "trigger" });
    trigOk = Array.isArray(page?.hits);
  } catch (e) { trigErr = String(e); }
  check("oc4_candidates_trigger_kind_accepted", trigOk, trigErr);

  // 4c: with the capability active, before_prompt_build injects NOTHING; with
  // the capability unavailable (old host) it injects as before. Two fresh
  // instances against cannedServer (which returns scored hits for /memory/search).
  function recallHarness(withCap) {
    const h = new Map();
    let svc = null;
    const a = {
      pluginConfig: { serverUrl: `http://127.0.0.1:${capPort}`, transport: "http" },
      logger: { info() {}, warn() {}, error() {} },
      registerTool() {},
      registerService(s) { svc = s; },
      on(name, handler) { h.set(name, handler); },
    };
    if (withCap) a.registerMemoryCapability = () => {};
    return { api: a, handlers: h, start: async () => { await svc.start(); } };
  }

  const capOn = recallHarness(true);
  plugin.register(capOn.api);
  await capOn.start();
  const capOnResult = await capOn.handlers.get("before_prompt_build")(
    { prompt: "what did we decide about full text indexes", currentUserMessage: "what did we decide about full text indexes" },
  );
  check("oc4_capability_active_no_prependContext",
    !capOnResult || capOnResult.prependContext === undefined,
    JSON.stringify(capOnResult));

  const capOff = recallHarness(false);
  plugin.register(capOff.api);
  await capOff.start();
  const capOffBpb = capOff.handlers.get("before_prompt_build");
  const capOffResult = await capOffBpb(
    { prompt: "what did we decide about full text indexes for the search feature" },
  );
  check("oc4_capability_unavailable_still_injects",
    typeof capOffResult?.prependContext === "string" &&
    capOffResult.prependContext.includes("relevant-memories"),
    JSON.stringify(capOffResult));

  // 4d: currentUserMessage:"" -> no injection AND no search call, even when a
  // non-empty prompt is present (the explicit empty string wins).
  const searchBefore = canned.searchCalls;
  const emptyRes = await capOffBpb(
    { prompt: "ignored prompt text that would otherwise search", currentUserMessage: "" },
  );
  check("oc4_currentUserMessage_empty_no_inject_no_search",
    (!emptyRes || emptyRes.prependContext === undefined) && canned.searchCalls === searchBefore,
    JSON.stringify({ res: emptyRes, newSearch: canned.searchCalls - searchBefore }));

  // ===== OC5: pre-compaction memory flush (tools arm) =====

  // The capability carries providerFlushPlanResolver (memoryFlush default on).
  check("oc5_flush_resolver_present_by_default",
    typeof capability?.providerFlushPlanResolver === "function",
    JSON.stringify(Object.keys(capability ?? {})));

  if (typeof capability?.providerFlushPlanResolver === "function") {
    const plan = capability.providerFlushPlanResolver({});
    // Tools arm: non-empty persistence, read-only lookup, zero overlap.
    const overlap = (plan?.persistenceToolNames ?? [])
      .filter((n) => (plan?.lookupToolNames ?? []).includes(n));
    check("oc5_plan_arms_nonempty_no_overlap",
      Array.isArray(plan?.persistenceToolNames) && plan.persistenceToolNames.length > 0 &&
      JSON.stringify([...plan.persistenceToolNames].sort()) ===
        JSON.stringify(["memory_decision", "memory_note", "memory_store"]) &&
      JSON.stringify([...(plan?.lookupToolNames ?? [])].sort()) ===
        JSON.stringify(["document_search", "memory_search"]) &&
      overlap.length === 0,
      JSON.stringify(plan && { p: plan.persistenceToolNames, l: plan.lookupToolNames }));

    // Every declared name is a tool this plugin registers, per OC1 contracts.
    const manifest = JSON.parse(
      readFileSync(path.join(REPO, "openclaw-plugin", "openclaw.plugin.json"), "utf-8"));
    const declared = new Set(manifest?.contracts?.tools ?? []);
    const names = [...(plan?.persistenceToolNames ?? []), ...(plan?.lookupToolNames ?? [])];
    check("oc5_plan_names_in_contracts_tools",
      names.length > 0 && names.every((n) => declared.has(n)),
      JSON.stringify({ names, missing: names.filter((n) => !declared.has(n)) }));

    // The tools arm sets no relativePath (and no writable workspace is needed).
    check("oc5_plan_tools_arm_no_relativePath",
      !!plan && plan.relativePath === undefined,
      JSON.stringify(plan && Object.keys(plan)));

    // The prompt asks for durable items, one batched persistence call, and
    // states the completion rule incl. the silent token NO_REPLY
    // (memory-and-context.md:142).
    check("oc5_prompt_batched_call_and_NO_REPLY",
      typeof plan?.prompt === "string" && plan.prompt.length > 0 &&
      plan.prompt.includes("NO_REPLY") && /once/i.test(plan.prompt) &&
      typeof plan?.systemPrompt === "string" && plan.systemPrompt.length > 0,
      JSON.stringify(plan?.prompt));
  }

  // memoryFlush:false -> capability registered WITHOUT the resolver.
  let flushOffCap = null;
  plugin.register({
    pluginConfig: { serverUrl: `http://127.0.0.1:${capPort}`, transport: "http", memoryFlush: false },
    logger: { info() {}, warn() {}, error() {} },
    registerTool() {},
    registerService() {},
    on() {},
    registerMemoryCapability(cap) { flushOffCap = cap; },
  });
  check("oc5_memoryFlush_false_skips_resolver",
    !!flushOffCap?.providerRuntime && flushOffCap.providerFlushPlanResolver === undefined,
    JSON.stringify(Object.keys(flushOffCap ?? {})));

  // Capture off (autoCapture:false) with the daemon reachable -> null: a flush
  // that cannot persist is wasted inference.
  let captureOffCap = null, captureOffSvc = null;
  plugin.register({
    pluginConfig: { serverUrl: `http://127.0.0.1:${capPort}`, transport: "http", autoCapture: false },
    logger: { info() {}, warn() {}, error() {} },
    registerTool() {},
    registerService(svc) { captureOffSvc = svc; },
    on() {},
    registerMemoryCapability(cap) { captureOffCap = cap; },
  });
  await captureOffSvc.start();
  check("oc5_capture_off_resolver_returns_null",
    typeof captureOffCap?.providerFlushPlanResolver === "function" &&
    captureOffCap.providerFlushPlanResolver({}) === null,
    JSON.stringify(captureOffCap?.providerFlushPlanResolver?.({})));

  // Daemon down: deadCapability's transport never initialized (deadPort was
  // never served) -> the resolver returns null.
  check("oc5_daemon_down_resolver_returns_null",
    typeof deadCapability?.providerFlushPlanResolver === "function" &&
    deadCapability.providerFlushPlanResolver({}) === null,
    JSON.stringify(deadCapability?.providerFlushPlanResolver?.({})));

  // ===== OC7: old-host regression pin (2026.5.20-shaped api) =====
  // Rule 5 pin: the same index.ts must still load on a 2026.5.20 host, which
  // exposed ONLY registerTool / on / registerService / logger — no
  // registerMemoryCapability, no registerContextEngine. A thrown error inside
  // register() blocks every other registration on OpenClaw (that is exactly
  // how registerCompactionProvider failed), so this section must fail loudly
  // if any future step calls a newer host API without a guard.
  const oldHandlers = new Map();
  const oldTools = new Map();
  const oldInfoLines = [];
  let oldService = null;
  const oldApi = {
    pluginConfig: { serverUrl: `http://127.0.0.1:${capPort}`, transport: "http" },
    logger: {
      info(msg) { oldInfoLines.push(String(msg)); }, warn() {}, error() {},
    },
    registerTool(tool) { oldTools.set(tool.name, tool); },
    registerService(svc) { oldService = svc; },
    on(name, handler) { oldHandlers.set(name, handler); },
  };
  check("oc7_stub_exposes_only_the_2026_5_20_surface",
    !("registerMemoryCapability" in oldApi) && !("registerContextEngine" in oldApi));

  let oldRegisterErr = null;
  try {
    plugin.register(oldApi);
  } catch (err) {
    oldRegisterErr = err;
  }
  check("oc7_register_returns_without_throwing", oldRegisterErr === null,
    String(oldRegisterErr));
  // Rule 5: skip the registration with one info line, never a throw.
  check("oc7_missing_capability_api_logged_info_once",
    oldInfoLines.filter((l) => l.includes("registerMemoryCapability")).length === 1,
    JSON.stringify(oldInfoLines));

  // Every tool the manifest declares (OC1 contracts.tools) still registers.
  const oldHostManifest = JSON.parse(readFileSync(
    path.join(REPO, "openclaw-plugin", "openclaw.plugin.json"), "utf-8"));
  const expectedTools = oldHostManifest?.contracts?.tools ?? [];
  check("oc7_all_contract_tools_register_on_old_host",
    expectedTools.length === 9 && expectedTools.every((n) => oldTools.has(n)),
    `expected=${JSON.stringify(expectedTools)} got=[${[...oldTools.keys()]}]`);

  // The hooks-only job still works: hooks register and before_prompt_build
  // injects memories (the fallback path for hosts without the capability API).
  check("oc7_hooks_register_on_old_host",
    oldHandlers.has("before_prompt_build") && oldHandlers.has("agent_end"),
    `hooks=[${[...oldHandlers.keys()]}]`);
  await oldService.start();
  const oldInject = await oldHandlers.get("before_prompt_build")(
    { prompt: "what did we decide about full text indexes for the search feature" },
  );
  check("oc7_before_prompt_build_injection_still_works",
    typeof oldInject?.prependContext === "string" &&
    oldInject.prependContext.includes("relevant-memories"),
    JSON.stringify(oldInject));

  // ===== OC8: cold-cache detection — per-session clock and cache observer =====
  // Observer-only state (no daemon calls): a harness whose service is never
  // started still registers the hooks and keeps the clock. Event shapes are
  // the host's (openclaw dist config-contracts d.ts:26750 llm_output,
  // :26729 model_call base): llm_output carries a REQUIRED sessionId;
  // model_call_* carry sessionId optional and outcome "completed"|"error".
  function coldCacheHarness(cfg = {}) {
    const h = new Map();
    const a = {
      pluginConfig: { serverUrl: `http://127.0.0.1:${capPort}`, transport: "http", ...cfg },
      logger: { info() {}, warn() {}, error() {} },
      registerTool() {},
      registerService() {},
      on(name, handler) { h.set(name, handler); },
    };
    plugin.register(a);
    return h;
  }
  const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

  const ccH = coldCacheHarness();
  const ccLlmOut = ccH.get("llm_output");
  check("oc8_llm_output_and_model_call_hooks_registered",
    typeof ccLlmOut === "function" &&
    typeof ccH.get("model_call_ended") === "function",
    `hooks=[${[...ccH.keys()]}]`);
  // model_call_started must NOT be observed: it fires before the request can
  // fail, so refreshing on it would advance the clock for a request that then
  // errored — OpenClaw's rule is that failed requests do not refresh it
  // (concepts/session-pruning.md:70). model_call_ended already covers the
  // embedded-provider path. Asserting non-registration is the real guarantee:
  // a hook the plugin never registers can never be delivered by the host.
  check("oc8_model_call_started_is_not_observed",
    ccH.get("model_call_started") === undefined,
    `hooks=[${[...ccH.keys()]}]`);
  check("oc8_verdict_probe_present",
    typeof ccLlmOut?.coldCacheVerdict === "function" &&
    typeof ccLlmOut?.coldCacheEntry === "function" &&
    typeof ccLlmOut?.coldCacheSize === "function");

  // 8a: llm_output with usage populates state keyed by sessionId. The event
  // deliberately carries prompt/assistantTexts — they must NOT be retained.
  await ccLlmOut({
    runId: "oc8-r1", sessionId: "oc8-s1", provider: "anthropic", model: "claude-x",
    prompt: "x".repeat(500), assistantTexts: ["y".repeat(500)],
    usage: { input: 30000, output: 120, cacheRead: 10, cacheWrite: 30000, total: 60130 },
  });
  const ccE1 = ccLlmOut.coldCacheEntry("oc8-s1");
  check("oc8_llm_output_populates_state_by_sessionId",
    !!ccE1 && typeof ccE1.lastRequestAt === "number" && ccE1.lastInput === 30000 &&
    ccE1.lastCacheRead === 10 && ccE1.lastModel === "claude-x" && ccE1.provider === "anthropic",
    JSON.stringify(ccE1));
  // The stored object holds exactly the five retained fields — no prompt, no
  // assistantTexts (both were present on the event above).
  check("oc8_state_holds_exactly_the_five_fields",
    !!ccE1 && JSON.stringify(Object.keys(ccE1).sort()) ===
      JSON.stringify(["lastCacheRead", "lastInput", "lastModel", "lastRequestAt", "provider"]) &&
    !("prompt" in ccE1) && !("assistantTexts" in ccE1),
    JSON.stringify(Object.keys(ccE1 ?? {})));

  // A second llm_output refreshes lastRequestAt.
  await sleep(10);
  await ccLlmOut({
    runId: "oc8-r2", sessionId: "oc8-s1", provider: "anthropic", model: "claude-x",
    usage: { input: 31000, output: 50, cacheRead: 30000, cacheWrite: 0, total: 61050 },
  });
  const ccE1b = ccLlmOut.coldCacheEntry("oc8-s1");
  check("oc8_second_llm_output_refreshes_lastRequestAt",
    ccE1b.lastRequestAt > ccE1.lastRequestAt,
    `${ccE1.lastRequestAt} -> ${ccE1b.lastRequestAt}`);

  // 8b: model_call_ended with outcome "error" does NOT refresh (failed
  // requests do not refresh the clock); "completed" does.
  const ccBeforeMc = ccLlmOut.coldCacheEntry("oc8-s1").lastRequestAt;
  await ccH.get("model_call_ended")({
    runId: "oc8-r3", callId: "c1", sessionId: "oc8-s1", provider: "anthropic",
    model: "claude-x", durationMs: 5, outcome: "error",
  });
  check("oc8_model_call_ended_error_does_not_refresh",
    ccLlmOut.coldCacheEntry("oc8-s1").lastRequestAt === ccBeforeMc);
  await sleep(10);
  await ccH.get("model_call_ended")({
    runId: "oc8-r4", callId: "c2", sessionId: "oc8-s1", provider: "anthropic",
    model: "claude-x", durationMs: 5, outcome: "completed",
  });
  check("oc8_model_call_ended_completed_refreshes",
    ccLlmOut.coldCacheEntry("oc8-s1").lastRequestAt > ccBeforeMc);

  // A whole FAILED round trip must leave the clock untouched. Before the fix
  // this regressed: model_call_started was observed and refreshed
  // unconditionally, so a request that started and then errored still
  // advanced the clock. Both events of the failed call are delivered here —
  // model_call_started only if the plugin actually registered it.
  await sleep(10);
  const ccBeforeFail = ccLlmOut.coldCacheEntry("oc8-s1").lastRequestAt;
  const ccStarted = ccH.get("model_call_started");
  if (ccStarted) await ccStarted({ runId: "oc8-r5", callId: "c3", sessionId: "oc8-s1" });
  await ccH.get("model_call_ended")({
    runId: "oc8-r5", callId: "c3", sessionId: "oc8-s1", provider: "anthropic",
    model: "claude-x", durationMs: 4, outcome: "error",
  });
  check("oc8_failed_round_trip_does_not_refresh",
    ccLlmOut.coldCacheEntry("oc8-s1").lastRequestAt === ccBeforeFail,
    `${ccBeforeFail} -> ${ccLlmOut.coldCacheEntry("oc8-s1").lastRequestAt}`);

  // 8c: a session with no observations reports NOT cold (never cold by default).
  const vUnseen = ccLlmOut.coldCacheVerdict("oc8-never-seen");
  check("oc8_unobserved_session_not_cold",
    vUnseen.cold === false && vUnseen.elapsed === false && vUnseen.seen === false,
    JSON.stringify(vUnseen));

  // Elapsed past cacheTtlSeconds reports cold with signal "elapsed" — even
  // while the observed signal says warm (observed never vetoes elapsed).
  const ccTtlH = coldCacheHarness({ cacheTtlSeconds: 0 });
  const ccTtlOut = ccTtlH.get("llm_output");
  await ccTtlOut({
    runId: "oc8-r5", sessionId: "oc8-ttl", provider: "p", model: "m",
    usage: { input: 100, output: 1, cacheRead: 90, cacheWrite: 0, total: 191 },
  });
  await sleep(10);
  const vTtl = ccTtlOut.coldCacheVerdict("oc8-ttl");
  check("oc8_elapsed_past_ttl_cold_with_signal_elapsed",
    vTtl.cold === true && vTtl.elapsed === true &&
    Array.isArray(vTtl.fired) && vTtl.fired.includes("elapsed") &&
    vTtl.observed === "warm",
    JSON.stringify(vTtl));

  // usage absent => observed is unknown (not false), nothing throws.
  let ccNoUsageThrew = false;
  let vNoUsage = null;
  try {
    await ccTtlOut({ runId: "oc8-r6", sessionId: "oc8-nousage", provider: "p", model: "m" });
    vNoUsage = ccTtlOut.coldCacheVerdict("oc8-nousage");
  } catch (err) { ccNoUsageThrew = true; }
  check("oc8_usage_absent_observed_unknown_no_throw",
    !ccNoUsageThrew && vNoUsage?.seen === true && vNoUsage?.observed === "unknown",
    JSON.stringify(vNoUsage));

  // 8d: session_end drops the entry.
  const ccSessEnd = ccH.get("session_end");
  await ccSessEnd({ sessionId: "oc8-s1", reason: "idle" });
  check("oc8_session_end_removes_entry",
    ccLlmOut.coldCacheEntry("oc8-s1") === undefined &&
    ccLlmOut.coldCacheVerdict("oc8-s1").seen === false);

  // LRU cap: never grows past coldCacheMaxSessions, and eviction follows
  // recency (re-firing a session spares it; the oldest untouched one goes).
  const ccCapH = coldCacheHarness({ coldCacheMaxSessions: 3 });
  const ccCapOut = ccCapH.get("llm_output");
  const ccFeed = async (id) => ccCapOut({
    runId: `oc8-cap-${id}`, sessionId: id, provider: "p", model: "m",
    usage: { input: 10, output: 1, cacheRead: 5, cacheWrite: 0, total: 16 },
  });
  for (const id of ["a", "b", "c", "d", "e"]) await ccFeed(id);
  check("oc8_lru_never_grows_past_cap", ccCapOut.coldCacheSize() <= 3,
    `size=${ccCapOut.coldCacheSize()}`);
  check("oc8_lru_evicts_least_recently_used",
    ccCapOut.coldCacheEntry("a") === undefined && ccCapOut.coldCacheEntry("b") === undefined &&
    !!ccCapOut.coldCacheEntry("c") && !!ccCapOut.coldCacheEntry("d") && !!ccCapOut.coldCacheEntry("e"),
    `size=${ccCapOut.coldCacheSize()}`);
  await ccFeed("a");   // a becomes MRU -> c (oldest untouched) is evicted
  await ccFeed("f");   // -> d evicted
  check("oc8_lru_recency_order",
    ccCapOut.coldCacheSize() === 3 &&
    !!ccCapOut.coldCacheEntry("a") && ccCapOut.coldCacheEntry("c") === undefined &&
    ccCapOut.coldCacheEntry("d") === undefined &&
    !!ccCapOut.coldCacheEntry("e") && !!ccCapOut.coldCacheEntry("f"),
    `size=${ccCapOut.coldCacheSize()}`);

  cannedServer.close();

  // Failed daemon: restart the fake with --fail on the SAME port (the
  // transport is already connected); no exception escapes the handler.
  const fake1 = fakes.shift();
  fake1.kill("SIGTERM");
  await new Promise((r) => fake1.once("exit", r));
  await new Promise((r) => setTimeout(r, 300));
  const failLog = path.join(FAKE_HOME, "requests-fail.log");
  startFake(port, failLog, true);
  await waitForPort(port);
  let threw = false;
  try {
    await agentEnd({
      success: true,
      runId: "run-fail",
      messages: [
        { role: "user", content: "will fail", timestamp: T0 + 9000 },
        { role: "assistant", content: "also fails", timestamp: T0 + 9500 },
      ],
    });
  } catch (err) {
    threw = true;
  }
  await new Promise((r) => setTimeout(r, 600));
  check("--fail fake: handler does not throw", !threw);
  check("--fail fake: POSTs were attempted (daemon answered 500)",
    readPosts(failLog).filter((p) => p.path === "/message").length === 2,
    `got ${readPosts(failLog).length}`);
} catch (err) {
  failures += 1;
  console.error("FAIL: test error:", err);
} finally {
  stopFakes();
}

if (failures > 0) {
  console.log(`test_openclaw.mjs: ${failures} failure(s)`);
  process.exit(1);
}
console.log("test_openclaw.mjs: all checks passed");
