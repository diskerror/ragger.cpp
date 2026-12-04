/**
 * Ragger — OpenCode plugin (X61: per-message capture).
 *
 * Captures every user message and every assistant reply as it happens and
 * POSTs each to Ragger's `/message` endpoint (Ragger assembles the turn).
 * Tool calls, tool results and reasoning are never sent.
 *
 * Host contract (verified against ~/WebstormProjects/opencode):
 *  * A plugin is a module whose default export is `{ id, effect }` or
 *    `{ id, setup }` (packages/core/src/plugin/module.ts:81-94,185). This
 *    plugin uses the promise `setup` API
 *    (packages/plugin/src/promise/plugin.ts:66-73) so the file imports only
 *    types from `@opencode/plugin` — no runtime host dependency.
 *  * User message: the `prompt` session hook (SessionHooks.prompt,
 *    packages/plugin/src/effect/session.ts:209). Read-only: the hook persists
 *    mutations, so this plugin never edits `input.prompt`.
 *  * Assistant message: the `experimental.idle` hook
 *    (session.ts:222, SessionIdle at :202-205) → `ctx.session.context()`
 *    (packages/client/src/effect/api/api.ts:290-292, returns
 *    ReadonlyArray<SessionMessage.Info>). It fires per idle, not per turn, so
 *    the per-session "last posted message id" cursor in `ctx.storage` is the
 *    dedupe contract.
 *  * Manual-compaction boundary: the `session.compaction.started` event carries
 *    `reason: "auto" | "manual"` (packages/schema/src/session-event.ts:599-607);
 *    a manual one POSTs `/session/<id>/boundary` (X55). Automatic compaction
 *    sends nothing.
 *
 * Known gap (stated in the README, not fixed here): `experimental.idle` does
 * not run after an interrupted or failed turn (session.ts:191-192), so that
 * turn's assistant text is not captured until the next idle, when the cursor
 * picks it up.
 *
 * Rule 4 (capture never breaks the host): every hook body is wrapped in
 * try/catch, every POST is bounded to <= 4 s, and no error is ever thrown back
 * into OpenCode — a thrown hook fails the whole session.
 */

import type { Plugin } from "@opencode/plugin";
import { existsSync, readFileSync } from "node:fs";
import { request as httpRequest } from "node:http";
import os from "node:os";
import path from "node:path";

const AGENT = "opencode";
const CAPTURE_TIMEOUT_MS = 4000;
const CURSOR_PREFIX = "ragger/last-posted/";

// --- Transport -------------------------------------------------------------
// Same transport the other Ragger plugins use (rule 6): RAGGER_URL override
// (tests / non-default daemon) → HTTP; else the Unix socket; else HTTP on the
// default port. The token comes from ~/.ragger/token. Every failure is
// swallowed — capture must never surface an error to the host.

const HOME = process.env.HOME || os.homedir();
const SOCKET_PATH = path.join(HOME, ".ragger", "ragger.sock");
const TOKEN_PATH = path.join(HOME, ".ragger", "token");

function readToken(): string {
  try {
    return readFileSync(TOKEN_PATH, "utf-8").trim();
  } catch {
    return "";
  }
}

/** POST `body` (or an empty body when undefined) to `reqPath`. Never rejects. */
function postJson(reqPath: string, body?: Record<string, unknown>): Promise<void> {
  const data = body === undefined ? "" : JSON.stringify(body);
  const token = readToken();
  const headers: Record<string, string> = { "Content-Type": "application/json" };
  if (token) headers["Authorization"] = `Bearer ${token}`;

  const base = process.env.RAGGER_URL;
  if (base) {
    return fetch(base + reqPath, {
      method: "POST",
      headers,
      body: data,
      signal: AbortSignal.timeout(CAPTURE_TIMEOUT_MS),
    })
      .then(() => undefined)
      .catch(() => undefined);
  }

  if (existsSync(SOCKET_PATH)) {
    return new Promise<void>((resolve) => {
      const req = httpRequest(
        { socketPath: SOCKET_PATH, method: "POST", path: reqPath, headers },
        (res) => {
          res.resume();
          res.on("end", () => resolve());
        },
      );
      req.setTimeout(CAPTURE_TIMEOUT_MS, () => req.destroy());
      req.on("error", () => resolve());
      req.end(data);
    });
  }

  return fetch("http://localhost:8432" + reqPath, {
    method: "POST",
    headers,
    body: data,
    signal: AbortSignal.timeout(CAPTURE_TIMEOUT_MS),
  })
    .then(() => undefined)
    .catch(() => undefined);
}

// --- Message helpers -------------------------------------------------------

/** Assistant text parts only (X61): reasoning and tool parts are dropped. */
function assistantText(message: { content?: unknown }): string {
  const parts = message.content;
  if (!Array.isArray(parts)) return "";
  return parts
    .filter(
      (p): p is { type: string; text: string } =>
        !!p &&
        typeof p === "object" &&
        (p as { type?: unknown }).type === "text" &&
        typeof (p as { text?: unknown }).text === "string",
    )
    .map((p) => p.text)
    .join("\n")
    .trim();
}

/** `Model.Ref` ({ id, providerID, variant? }) → "providerID/id". */
function modelRef(model: unknown): string | undefined {
  if (!model || typeof model !== "object") return undefined;
  const m = model as { id?: unknown; providerID?: unknown };
  if (typeof m.id !== "string") return undefined;
  return typeof m.providerID === "string" ? `${m.providerID}/${m.id}` : m.id;
}

/** Host timestamp (ms) when present, else wall clock at receipt.
 *
 * `time.created` is an Effect `DateTime.Utc` in the schema
 * (schema/src/session-message.ts:34 `time: Schema.Struct({ created:
 * DateTimeUtcFromMillis })`). The promise adapter encodes the context result
 * (plugin/src/promise/adapter.ts:316 `compiled.encode(result)`), and
 * `DateTimeUtcFromMillis` encodes via `DateTime.toEpochMillis`
 * (schema/src/schema.ts:36-40), so a plugin normally receives a NUMBER. Handle
 * number, a JS `Date`, and an un-encoded `{ epochMillis }` object defensively;
 * fall back to the wall clock only when none applies. */
function createdMs(time: unknown): number {
  if (time && typeof time === "object") {
    const created = (time as { created?: unknown }).created;
    if (typeof created === "number") return created;
    if (created instanceof Date) {
      const ms = created.getTime();
      if (!Number.isNaN(ms)) return ms;
    }
    if (created && typeof created === "object") {
      const em = (created as { epochMillis?: unknown }).epochMillis;
      if (typeof em === "number") return em;
    }
  }
  return Date.now();
}

// --- Plugin ----------------------------------------------------------------

const raggerPlugin: Plugin.Plugin = {
  id: "ragger",
  setup: (ctx) => {
    // 1. User message — the `prompt` hook. Read-only: never mutate the prompt.
    void ctx.session.hook("prompt", async (input) => {
      try {
        const text = (input.prompt?.text ?? "").trim();
        if (!text) return;
        const payload: Record<string, unknown> = {
          role: "user",
          text,
          session_guid: input.sessionID ?? "",
          agent: AGENT,
          created_ms: Date.now(),
        };
        if (input.messageID) payload.source_id = input.messageID;
        await postJson("/message", payload);
      } catch {
        // never throw into the host
      }
    });

    // 2. Assistant message — `experimental.idle` → context(), deduped by a
    //    per-session cursor. `ctx.session.context()` returns only the messages
    //    since the latest completed compaction (core/src/session/store.ts:206 →
    //    SessionHistory.load(db, sessionID, "latest")), so a bare id cursor
    //    breaks after a compaction drops that message. The cursor is therefore
    //    `{ id, created_ms }` of the last message seen:
    //      * no cursor            → post all (first idle);
    //      * id found in the list → post everything after it;
    //      * id gone (compaction) → post messages whose created_ms > the
    //        stored created_ms;
    //      * legacy string cursor → id-only: found → as now; not found → post
    //        nothing this idle (avoid a duplicate flood) and store the new form.
    void ctx.session.hook("experimental.idle", async (input) => {
      try {
        const sessionID = input.sessionID;
        if (!sessionID) return;
        type IdleMsg = {
          id: string;
          type?: string;
          time?: unknown;
          model?: unknown;
          content?: unknown;
        };
        const messages = (await ctx.session.context({ sessionID })) as IdleMsg[];
        const cursorKey = CURSOR_PREFIX + sessionID;
        const raw = await ctx.storage.get(cursorKey);

        let toPost: IdleMsg[];
        if (raw === undefined || raw === null) {
          toPost = messages;
        } else if (typeof raw === "string") {
          const idx = messages.findIndex((m) => m.id === raw);
          toPost = idx >= 0 ? messages.slice(idx + 1) : [];
        } else {
          const cur = raw as { id?: unknown; created_ms?: unknown };
          const idx =
            typeof cur.id === "string" ? messages.findIndex((m) => m.id === cur.id) : -1;
          if (idx >= 0) {
            toPost = messages.slice(idx + 1);
          } else {
            const since =
              typeof cur.created_ms === "number" ? cur.created_ms : Number.POSITIVE_INFINITY;
            toPost = messages.filter((m) => createdMs((m as { time?: unknown }).time) > since);
          }
        }

        for (const message of toPost) {
          if (message.type !== "assistant") continue;
          const text = assistantText(message);
          if (!text) continue;
          const payload: Record<string, unknown> = {
            role: "assistant",
            text,
            session_guid: sessionID,
            agent: AGENT,
            created_ms: createdMs((message as { time?: unknown }).time),
            source_id: message.id,
          };
          const model = modelRef((message as { model?: unknown }).model);
          if (model) payload.model = model;
          await postJson("/message", payload);
        }

        // Advance the cursor to the last message we saw this idle (new form).
        if (messages.length > 0) {
          const last = messages[messages.length - 1];
          await ctx.storage.set(cursorKey, {
            id: last.id,
            created_ms: createdMs((last as { time?: unknown }).time),
          });
        }
      } catch {
        // never throw into the host
      }
    });

    // 3. Manual-compaction boundary — `session.compaction.started` with
    //    reason "manual" closes the open turn (X55). Automatic compaction is
    //    ignored. Guarded so a host without an event domain is fine.
    //
    //    Bus events carry their fields under `data`: schema/src/event.ts:108-116
    //    `durable()` returns `{ id, created, metadata?, type, durable, location?,
    //    data }`, and the promise adapter re-encodes each event through the
    //    OpenCodeEvent schema (plugin/src/promise/adapter.ts:370-383), so the
    //    plugin reads `event.data.*` (the pattern core/src/plugin/goal.ts:296
    //    uses: `event.data.sessionID`). The compaction payload is
    //    `{ sessionID, reason: "auto"|"manual", inputID? }`
    //    (schema/src/session-event.ts:598-607 + Base at :29-31). Post
    //    fire-and-forget: one slow daemon must not delay later events.
    if (ctx.event && typeof ctx.event.subscribe === "function") {
      const controller = new AbortController();
      void (async () => {
        try {
          for await (const event of ctx.event.subscribe({
            types: ["session.compaction.started"],
            signal: controller.signal,
          })) {
            if (event.type !== "session.compaction.started") continue;
            const data = (event as { data?: { reason?: unknown; sessionID?: unknown } }).data;
            if (!data || data.reason !== "manual") continue;
            const sessionID = data.sessionID;
            if (typeof sessionID === "string" && sessionID) {
              void postJson(`/session/${sessionID}/boundary`);
            }
          }
        } catch {
          // subscription ended or failed — capture must never break the host
        }
      })();
      return () => {
        controller.abort();
      };
    }
  },
};

export default raggerPlugin;
