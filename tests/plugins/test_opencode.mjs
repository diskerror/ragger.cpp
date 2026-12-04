#!/usr/bin/env node
/**
 * X61: OpenCode V2 plugin + installer.
 *
 * Part A — plugin capture, driven by a fake `ctx` (session.hook /
 *   session.context / storage) against tests/plugins/fake_ragger.py. HOME
 *   points at a temp dir holding a fake ~/.ragger/token; the live HOME and a
 *   real Ragger are never touched.
 *     * prompt hook → 1 POST (role user, source_id = messageID);
 *     * experimental.idle with 2 assistant messages → 2 POSTs (text parts only,
 *       reasoning dropped, model + created_ms from the host message);
 *     * idle again → 0 new POSTs (the per-session cursor is the dedupe);
 *     * context() throws → no throw escapes the hook, no POSTs.
 *
 * Part B — installer in a temp HOME: twice-idempotent (one ragger MCP server,
 *   foreign MCP kept, plugin dir created, dated backup), then --uninstall
 *   removes exactly what install added.
 *
 * Runs under any node >= 22.6 that can import .ts (Node >= 23.6 strips types
 * natively; older builds re-exec under a TS flag — probed, never assumed).
 */
import { spawn, spawnSync } from "node:child_process";
import {
  mkdtempSync, mkdirSync, writeFileSync, readFileSync, existsSync, chmodSync, rmSync, readdirSync,
} from "node:fs";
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
  const r = spawnSync(process.execPath, [flag, "--no-warnings", SELF, ...process.argv.slice(2)], { stdio: "inherit" });
  process.exit(r.status ?? 1);
}

process.on("unhandledRejection", (err) => {
  console.error("FAIL: unhandled rejection:", err);
  process.exit(1);
});

const REPO = path.resolve(path.dirname(SELF), "..", "..");
const FAKE = path.join(REPO, "tests", "plugins", "fake_ragger.py");
const INSTALLER = path.join(REPO, "scripts", "install-opencode.sh");

// --- fake HOME before any plugin import (module scope reads $HOME) --------
const FAKE_HOME = mkdtempSync(path.join(os.tmpdir(), "x61-opencode-home-"));
mkdirSync(path.join(FAKE_HOME, ".ragger"));
writeFileSync(path.join(FAKE_HOME, ".ragger", "token"), "test-token\n");
process.env.HOME = FAKE_HOME;

// --- helpers --------------------------------------------------------------
let failures = 0;
function check(name, ok, detail) {
  if (ok) console.log(`ok: ${name}`);
  else { failures += 1; console.log(`FAIL: ${name}${detail ? ` — ${detail}` : ""}`); }
}

function freePort() {
  return new Promise((resolve, reject) => {
    const srv = net.createServer();
    srv.listen(0, "127.0.0.1", () => { const { port } = srv.address(); srv.close(() => resolve(port)); });
    srv.on("error", reject);
  });
}

async function waitForHealth(port, timeoutMs = 5000) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    try { if ((await fetch(`http://127.0.0.1:${port}/health`)).ok) return; } catch { /* not yet */ }
    await new Promise((r) => setTimeout(r, 100));
  }
  throw new Error(`fake_ragger did not start on port ${port}`);
}

function readPosts(logPath) {
  if (!existsSync(logPath)) return [];
  return readFileSync(logPath, "utf-8").split("\n").filter((l) => l.trim())
    .map((l) => JSON.parse(l)).filter((e) => e.method === "POST")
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

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

// Wait until `pred(posts)` is true over the full POST list.
async function waitFor(logPath, pred, timeoutMs = 5000) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    if (pred(readPosts(logPath))) return true;
    await sleep(50);
  }
  return false;
}

const fakes = [];
function startFake(port, logPath, fail) {
  const args = [FAKE, String(port), logPath];
  if (fail) args.push("--fail");
  const proc = spawn("python3", args, { stdio: "ignore" });
  fakes.push(proc);
  return proc;
}
function stopFakes() { for (const p of fakes) { try { p.kill("SIGTERM"); } catch { /* gone */ } } }

// --- fake ctx -------------------------------------------------------------
function makeCtx() {
  const hooks = new Map();
  const storage = new Map();
  let contextImpl = async () => [];
  // Controllable event bus: pushEvent() wakes the plugin's subscription loop.
  const eventQueue = [];
  let wake = null;
  const ctx = {
    session: {
      hook(name, callback) { hooks.set(name, callback); return Promise.resolve({ dispose: async () => {} }); },
      context(input) { return contextImpl(input); },
    },
    storage: {
      get: async (k) => storage.get(k),
      set: async (k, v) => { storage.set(k, v); },
      remove: async (k) => { storage.delete(k); },
      scan: async () => ({ items: [] }),
    },
    event: {
      subscribe({ signal } = {}) {
        return {
          [Symbol.asyncIterator]() {
            return {
              async next() {
                while (eventQueue.length === 0) {
                  if (signal && signal.aborted) return { done: true, value: undefined };
                  await new Promise((r) => { wake = r; });
                }
                if (signal && signal.aborted) return { done: true, value: undefined };
                return { done: false, value: eventQueue.shift() };
              },
            };
          },
        };
      },
    },
  };
  const pushEvent = (e) => {
    eventQueue.push(e);
    if (wake) { const w = wake; wake = null; w(); }
  };
  return { ctx, hooks, storage, setContext: (fn) => { contextImpl = fn; }, pushEvent };
}

// --- run ------------------------------------------------------------------
try {
  const { default: plugin } = await import(path.join(REPO, "opencode-plugin", "index.ts"));
  check("plugin default export has id + setup", plugin?.id === "ragger" && typeof plugin?.setup === "function",
    JSON.stringify({ id: plugin?.id, setup: typeof plugin?.setup }));

  const port = await freePort();
  const logPath = path.join(FAKE_HOME, "requests.log");
  startFake(port, logPath, false);
  await waitForHealth(port);
  process.env.RAGGER_URL = `http://127.0.0.1:${port}`;

  const { ctx, hooks, setContext, pushEvent } = makeCtx();
  plugin.setup(ctx);
  check("prompt + experimental.idle hooks registered",
    hooks.has("prompt") && hooks.has("experimental.idle"), `got [${[...hooks.keys()]}]`);

  const S = "ses_opencode_1";
  const T0 = 1700000000000;

  // 1. user prompt → 1 POST.
  await hooks.get("prompt")({ sessionID: S, messageID: "msg_u1", prompt: { text: "hello opencode" }, delivery: "steer" });
  check("prompt hook: 1 POST arrives", await waitForCount(logPath, 1), `got ${readPosts(logPath).length}`);
  let posts = readPosts(logPath).filter((p) => p.path === "/message");
  check("prompt POST is role user with right fields",
    posts.length === 1 && posts[0].body.role === "user" && posts[0].body.text === "hello opencode" &&
    posts[0].body.session_guid === S && posts[0].body.agent === "opencode" && posts[0].body.source_id === "msg_u1",
    JSON.stringify(posts.map((p) => p.body)));

  // empty prompt → no POST.
  await hooks.get("prompt")({ sessionID: S, messageID: "msg_u2", prompt: { text: "   " }, delivery: "steer" });
  await new Promise((r) => setTimeout(r, 300));
  check("empty prompt: no POST", readPosts(logPath).length === 1, `got ${readPosts(logPath).length}`);

  // 2. idle with 2 assistant messages → 2 POSTs (text parts only).
  const assistantMessages = [
    { id: "msg_a1", type: "assistant", content: [{ type: "text", text: "first reply" }],
      model: { id: "gpt-4o", providerID: "openai" }, time: { created: T0 } },
    { id: "msg_a2", type: "assistant",
      content: [{ type: "reasoning", text: "secret thinking" }, { type: "text", text: "second reply" }],
      time: { created: T0 + 1000 } },
  ];
  setContext(async () => assistantMessages);
  await hooks.get("experimental.idle")({ sessionID: S, background: [] });
  check("idle: 2 more POSTs arrive", await waitForCount(logPath, 3), `got ${readPosts(logPath).length}`);
  posts = readPosts(logPath).filter((p) => p.path === "/message");
  const [pA1, pA2] = posts.slice(1, 3);
  check("idle posts are role assistant, right order",
    pA1?.body.role === "assistant" && pA2?.body.role === "assistant",
    JSON.stringify(posts.slice(1, 3).map((p) => p.body.role)));
  check("assistant text parts only (reasoning dropped)",
    pA1?.body.text === "first reply" && pA2?.body.text === "second reply",
    JSON.stringify([pA1?.body.text, pA2?.body.text]));
  check("no reasoning text leaked to any POST",
    !readPosts(logPath).some((p) => JSON.stringify(p.body).includes("secret thinking")));
  check("assistant session_guid + agent",
    pA1?.body.session_guid === S && pA1?.body.agent === "opencode");
  check("assistant source_id = host message id",
    pA1?.body.source_id === "msg_a1" && pA2?.body.source_id === "msg_a2",
    JSON.stringify([pA1?.body.source_id, pA2?.body.source_id]));
  check("assistant model carried through (providerID/id)", pA1?.body.model === "openai/gpt-4o", String(pA1?.body.model));
  check("assistant created_ms from host timestamp",
    pA1?.body.created_ms === T0 && pA2?.body.created_ms === T0 + 1000,
    JSON.stringify([pA1?.body.created_ms, pA2?.body.created_ms]));

  // 3. idle again with the same messages → 0 new POSTs (cursor dedupe).
  const before = readPosts(logPath).length;
  await hooks.get("experimental.idle")({ sessionID: S, background: [] });
  await new Promise((r) => setTimeout(r, 400));
  check("idle again: no new POSTs (dedupe cursor)", readPosts(logPath).length === before,
    `got ${readPosts(logPath).length - before} new`);

  // 4. context() throws → no throw escapes, no POSTs.
  setContext(async () => { throw new Error("context exploded"); });
  let threw = false;
  try { await hooks.get("experimental.idle")({ sessionID: S, background: [] }); } catch { threw = true; }
  await new Promise((r) => setTimeout(r, 300));
  check("context() throws: hook does not throw out", !threw);
  check("context() throws: no new POSTs", readPosts(logPath).length === before,
    `got ${readPosts(logPath).length - before} new`);

  // 5. Boundary event shape (X71): fields nested under `data`.
  let b = readPosts(logPath).length;
  pushEvent({ type: "session.compaction.started", data: { sessionID: S, reason: "manual" } });
  check("manual compaction event -> one boundary POST",
    await waitFor(logPath, (ps) => ps.filter((p) => p.path === `/session/${S}/boundary`).length >= 1),
    `no boundary POST`);
  b = readPosts(logPath).length;
  pushEvent({ type: "session.compaction.started", data: { sessionID: S, reason: "auto" } });
  await sleep(300);
  check("auto compaction event -> no boundary", readPosts(logPath).length === b,
    `got ${readPosts(logPath).length - b} new`);
  b = readPosts(logPath).length;
  pushEvent({ type: "session.compaction.started", reason: "manual", sessionID: S }); // flat/wrong shape
  await sleep(300);
  check("flat (wrong-shape) compaction event -> no boundary", readPosts(logPath).length === b,
    `got ${readPosts(logPath).length - b} new`);

  // 6. Cursor survives compaction (X71): a1 disappears from context().
  const S2 = "ses_opencode_2";
  setContext(async () => [
    { id: "u1", type: "user", content: [{ type: "text", text: "q1" }], time: { created: 1000 } },
    { id: "a1", type: "assistant", content: [{ type: "text", text: "r1" }], time: { created: 1001 } },
  ]);
  let c2 = readPosts(logPath).length;
  await hooks.get("experimental.idle")({ sessionID: S2 });
  check("idle posts a1", await waitForCount(logPath, c2 + 1), `got ${readPosts(logPath).length - c2}`);
  setContext(async () => [
    { id: "sum", type: "summary", content: [{ type: "text", text: "summary" }], time: { created: 1002 } },
    { id: "u2", type: "user", content: [{ type: "text", text: "q2" }], time: { created: 1003 } },
    { id: "a2", type: "assistant", content: [{ type: "text", text: "r2" }], time: { created: 1004 } },
  ]);
  c2 = readPosts(logPath).length;
  await hooks.get("experimental.idle")({ sessionID: S2 });
  await sleep(300);
  let n2 = readPosts(logPath).slice(c2).filter((p) => p.path === "/message");
  check("after compaction posts only a2 (cursor by created_ms)",
    n2.length === 1 && n2[0].body.text === "r2", JSON.stringify(n2.map((p) => p.body.text)));
  c2 = readPosts(logPath).length;
  await hooks.get("experimental.idle")({ sessionID: S2 });
  await sleep(300);
  check("idle again after compaction -> 0 new", readPosts(logPath).length === c2,
    `got ${readPosts(logPath).length - c2} new`);

  // 7. Legacy string cursor not found -> 0 posts, then only newer replies.
  const S3 = "ses_opencode_3";
  await ctx.storage.set("ragger/last-posted/" + S3, "gone-id"); // X61 string cursor, id gone
  setContext(async () => [
    { id: "x1", type: "assistant", content: [{ type: "text", text: "old" }], time: { created: 2000 } },
  ]);
  let c3 = readPosts(logPath).length;
  await hooks.get("experimental.idle")({ sessionID: S3 });
  await sleep(300);
  check("legacy string cursor not found -> 0 posts", readPosts(logPath).length === c3,
    `got ${readPosts(logPath).length - c3} new`);
  setContext(async () => [
    { id: "x1", type: "assistant", content: [{ type: "text", text: "old" }], time: { created: 2000 } },
    { id: "x2", type: "assistant", content: [{ type: "text", text: "newer" }], time: { created: 2001 } },
  ]);
  c3 = readPosts(logPath).length;
  await hooks.get("experimental.idle")({ sessionID: S3 });
  await sleep(300);
  let n3 = readPosts(logPath).slice(c3).filter((p) => p.path === "/message");
  check("after legacy cursor, next idle posts only the newer reply",
    n3.length === 1 && n3[0].body.text === "newer", JSON.stringify(n3.map((p) => p.body.text)));

  // 8. created_ms from a DateTime-shaped { epochMillis } is sent as-is.
  const S4 = "ses_opencode_4";
  setContext(async () => [
    { id: "e1", type: "assistant", content: [{ type: "text", text: "epoch" }],
      time: { created: { epochMillis: 1234567890123 } } },
  ]);
  let c4 = readPosts(logPath).length;
  await hooks.get("experimental.idle")({ sessionID: S4 });
  check("epochMillis-shaped created -> a POST arrives", await waitForCount(logPath, c4 + 1));
  let ep = readPosts(logPath).slice(c4).find((p) => p.path === "/message");
  check("created_ms equals the epochMillis value",
    ep?.body.created_ms === 1234567890123, String(ep?.body.created_ms));

  stopFakes();
} catch (err) {
  failures += 1;
  console.error("FAIL: plugin test error:", err);
  stopFakes();
}

// --- Part B: installer idempotency + uninstall ----------------------------
try {
  const INST_HOME = mkdtempSync(path.join(os.tmpdir(), "x61-opencode-inst-"));
  const cfgDir = path.join(INST_HOME, ".config", "opencode");
  const cfgFile = path.join(cfgDir, "opencode.json");
  const pluginDst = path.join(cfgDir, "plugin", "ragger");

  mkdirSync(path.join(INST_HOME, ".local", "bin"), { recursive: true });
  const stub = path.join(INST_HOME, ".local", "bin", "ragger");
  writeFileSync(stub, "#!/bin/sh\nexit 0\n");
  chmodSync(stub, 0o755);

  // seed opencode.json with a foreign MCP server.
  mkdirSync(cfgDir, { recursive: true });
  writeFileSync(cfgFile, JSON.stringify({ mcp: { servers: { foreign: { type: "local", command: ["echo", "foreign"] } } } }, null, 2));

  const env = { ...process.env, HOME: INST_HOME };
  delete env.RAGGER_URL;
  const run1 = spawnSync("bash", [INSTALLER], { env, stdio: "ignore" });
  const run2 = spawnSync("bash", [INSTALLER], { env, stdio: "ignore" });
  check("installer run 1 exit 0", run1.status === 0, `status ${run1.status}`);
  check("installer run 2 exit 0", run2.status === 0, `status ${run2.status}`);

  const data = JSON.parse(readFileSync(cfgFile, "utf-8"));
  const servers = data.mcp?.servers ?? {};
  check("exactly one ragger MCP server after two installs",
    servers.ragger?.type === "local" && JSON.stringify(servers.ragger?.command) === JSON.stringify([stub, "mcp"]),
    JSON.stringify(servers.ragger));
  check("foreign MCP server kept", servers.foreign?.type === "local");
  check("plugin dir created with index.ts + package.json",
    existsSync(path.join(pluginDst, "index.ts")) && existsSync(path.join(pluginDst, "package.json")));
  const backups = readdirSync(cfgDir).filter((f) => f.startsWith("opencode.json.bak-"));
  check("a dated opencode.json backup exists", Array.isArray(backups) && backups.length >= 1,
    JSON.stringify(backups));

  const un = spawnSync("bash", [INSTALLER, "--uninstall"], { env, stdio: "ignore" });
  check("uninstall exit 0", un.status === 0, `status ${un.status}`);
  const data2 = JSON.parse(readFileSync(cfgFile, "utf-8"));
  const servers2 = data2.mcp?.servers ?? {};
  check("uninstall removed ragger MCP", !("ragger" in servers2), JSON.stringify(Object.keys(servers2)));
  check("uninstall kept foreign MCP", servers2.foreign?.type === "local");
  check("uninstall removed the plugin dir", !existsSync(pluginDst));

  rmSync(INST_HOME, { recursive: true, force: true });
} catch (err) {
  failures += 1;
  console.error("FAIL: installer test error:", err);
}

if (failures > 0) { console.log(`test_opencode.mjs: ${failures} failure(s)`); process.exit(1); }
console.log("test_opencode.mjs: all checks passed");
