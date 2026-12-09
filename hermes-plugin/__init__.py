"""Ragger memory plugin — MemoryProvider interface for Hermes Agent.

Connects to the Ragger HTTP server (localhost:8432 by default) for local
semantic memory with hybrid vector + BM25 search. No pip dependencies —
uses stdlib urllib throughout.

Prerequisites:
    ragger start        # bring the daemon up (install-bin.sh sets this up)

Configuration is resolved live from the running daemon over its
pre-authenticated Unix socket (GET /config), falling back to the DB settings
table when the daemon is down, then to built-in defaults. No config file is
read — a gateway restart re-learns host/port/socket/auto_recall automatically.

To activate in Hermes, set in ~/.hermes/config.yaml:
    memory:
      provider: ragger
"""

from __future__ import annotations

import json
import logging
import os
import re
import threading
import uuid
import http.client
import socket
import urllib.error
import urllib.request
from pathlib import Path
from typing import Any, Dict, List, Optional

from agent.memory_provider import MemoryProvider

logger = logging.getLogger(__name__)

_CIRCUIT_THRESHOLD = 5
_CIRCUIT_COOLDOWN = 120.0   # seconds before auto-reset
# Messages that could not be delivered (daemon down / breaker open) are
# appended here as JSON lines and replayed, oldest first, after the next
# successful POST. Each line is tagged with the path it was meant for
# ("path": "/message", X57) and keeps its created_ms, so a replay keeps the
# original time order. Lines without a path tag are legacy /turn payloads
# and still replay to /turn.
_SPOOL_PATH = Path.home() / ".ragger" / "spool" / "hermes-turns.jsonl"

# Threading-local flag: set .flag = True before triggering a programmatic
# compaction (step 8) so the post_compaction hook's _boundary_on_compaction
# knows it was self-initiated and skips the double-close.
# Use getattr(_self_triggered, 'flag', False) to read; default is False.
_self_triggered = threading.local()


def _int_or_error(value, name):
    """int() that reports instead of raising (PHASE9B step 9): a bad argument
    is a validation error returned to the tool caller, never an exception out
    of handle_tool_call. Returns (value, None) or (None, message)."""
    try:
        return int(value), None
    except (TypeError, ValueError):
        return None, f"{name} must be an integer"


# ---------------------------------------------------------------------------
# Unix domain socket HTTP transport
# ---------------------------------------------------------------------------

class _UnixSocketHTTPConnection(http.client.HTTPConnection):
    """http.client.HTTPConnection that dials a Unix domain socket instead of TCP."""

    def __init__(self, socket_path: str, timeout: float = 5.0):
        super().__init__("localhost", timeout=timeout)
        self._socket_path = socket_path

    def connect(self):
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sock.settimeout(self.timeout)
        sock.connect(self._socket_path)
        self.sock = sock


# ---------------------------------------------------------------------------
# Config reader
# ---------------------------------------------------------------------------

def _read_token() -> str:
    """Read the daemon bearer token from ~/.ragger/token (empty if absent).

    Needed only for TCP requests; the Unix socket is pre-authenticated.
    """
    try:
        return (Path.home() / ".ragger" / "token").read_text(encoding="utf-8").strip()
    except OSError:
        return ""


def _config_from_daemon(socket_path: str, token: str) -> Optional[dict]:
    """Fetch live settings from a running daemon over the Unix socket.

    The socket is deterministic (~/.ragger/ragger.sock) and pre-authenticated,
    so this needs no prior knowledge of host/port/token — it is the bootstrap
    channel an agent-framework gateway can hit on restart to learn Ragger's
    live config instead of reading a file. Returns None if the daemon is down.
    """
    if not Path(socket_path).exists():
        return None
    conn = _UnixSocketHTTPConnection(socket_path, timeout=2.0)
    try:
        headers = {"Authorization": f"Bearer {token}"} if token else {}
        conn.request("GET", "/config", headers=headers)
        resp = conn.getresponse()
        if resp.status >= 400:
            return None
        entries = json.loads(resp.read()).get("config", [])
    except Exception as exc:
        logger.debug("Ragger GET /config (socket): %s", exc)
        return None
    finally:
        conn.close()
    return {e["key"]: e.get("value", "") for e in entries if "key" in e}


def _config_from_db(db_path: Path) -> dict:
    """Read the settings table directly when the daemon is down.

    Offline fallback: the DB is the source of truth the daemon itself overlays,
    so reading it gives the same effective values without a running server.
    Missing rows simply fall through to built-in defaults. Never raises.
    """
    out: dict = {}
    if not db_path.exists():
        return out
    try:
        import sqlite3
        con = sqlite3.connect(f"file:{db_path}?mode=ro", uri=True, timeout=2.0)
        try:
            for key, value in con.execute("SELECT key, value FROM settings"):
                out[key] = value
        finally:
            con.close()
    except Exception as exc:
        logger.debug("Ragger settings DB read failed: %s", exc)
    return out


def _as_bool(value: str, default: bool) -> bool:
    v = str(value).split("#")[0].strip().lower()
    if v in ("true", "1", "yes", "on"):
        return True
    if v in ("false", "0", "no", "off"):
        return False
    return default


# ---------------------------------------------------------------------------
# Auto-recall modes (Ragger setting `auto_recall_mode`)
# ---------------------------------------------------------------------------
#
# A mode is a request builder plus a hit formatter; add a mode by adding one
# entry to _RECALL_MODES (and its value to the daemon's auto_recall_mode enum).
#   decisions: only active decisions, matched against the prompt (decisions
#              carry a trigger written as a future question); one line each:
#              "[knowledge:5] <trigger> → <ruling>", with the status appended
#              when it is not 'current'. Uses memory_search split mode: the
#              daemon returns only decisions whose raw vector similarity is at
#              least `auto_recall_min_similarity`; the `both` list (vector and
#              FTS agree) is injected before `vector_only`; `fts_only` is not
#              used (an FTS score has no portable threshold).
#   flat:      the legacy flat /search over everything: the bare text.
# A mode is (build_request(query, min_similarity) -> (path, payload),
#            format_lines(response_dict) -> [line]).
_DEFAULT_RECALL_MODE = "decisions"
_DEFAULT_MIN_SIMILARITY = 0.30
_RECALL_LIMIT = {"decisions": 3, "flat": 5}


def _recall_request_decisions(query: str, min_similarity: float) -> tuple:
    return "/memory/search", {"query": query, "layers": ["knowledge"],
                              "kinds": ["decision"], "status": "active",
                              "limit": _RECALL_LIMIT["decisions"],
                              "split": True,
                              "min_vector_score": max(0.0, float(min_similarity))}


def _recall_request_flat(query: str, min_similarity: float) -> tuple:
    return "/search", {"query": query, "limit": _RECALL_LIMIT["flat"]}


def _recall_lines_decisions(got: dict) -> list:
    groups = got.get("groups") if isinstance(got, dict) else None
    if isinstance(groups, dict):
        # Split response: `both` first (the two searches agree), then
        # `vector_only`; the daemon already applied the similarity minimum.
        hits = list(groups.get("both") or []) + list(groups.get("vector_only") or [])
        if got.get("vector_available") is False:
            logger.debug("Ragger recall: no embedder, nothing to inject")
    else:
        # An older daemon without split mode: the blended results, ungated.
        hits = got.get("results", []) if isinstance(got, dict) else []
    hits = hits[:_RECALL_LIMIT["decisions"]]
    lines = []
    for h in hits:
        if not isinstance(h, dict) or not h.get("snippet"):
            continue
        extra = h.get("extra") if isinstance(h.get("extra"), dict) else {}
        trigger = str(extra.get("trigger", "")).strip()
        status = str(extra.get("status", "")).strip()
        head = f"[{h.get('id', '')}] "
        body = f"{trigger} → {h['snippet']}" if trigger else h["snippet"]
        tail = f" ({status})" if status and status != "current" else ""
        lines.append(head + body + tail)
    return lines


def _recall_lines_flat(got: dict) -> list:
    hits = got.get("results", []) if isinstance(got, dict) else []
    return [h.get("text", "") for h in hits if isinstance(h, dict) and h.get("text")]


_RECALL_MODES = {
    "decisions": (_recall_request_decisions, _recall_lines_decisions),
    "flat": (_recall_request_flat, _recall_lines_flat),
}


def _recall_query(query: str, history: list) -> str:
    """The text to match against. A short prompt ("yes", "do it") has nothing
    to match, so it borrows the previous user messages. Kept as one function
    so the strategy can change without touching the callers."""
    query = (query or "").strip()
    if len(query.split()) >= 6:
        return query
    prior = [m for m in history if m and m != query][-2:]
    return " ".join(prior + [query]).strip()


def _load_ragger_config() -> dict:
    """Resolve the plugin's connection + behavior settings from the daemon.

    Source of truth is the running daemon, queried over the deterministic,
    pre-authenticated Unix socket (GET /config). This replaces the old
    settings.ini reader: an agent-framework gateway that restarts can re-learn
    Ragger's live config (host/port/socket/auto_recall) with no config file.

    Resolution order per value:
      1. Live daemon over the socket (GET /config)
      2. The DB settings table read directly (daemon down)
      3. Built-in defaults below

    The bearer token still comes from ~/.ragger/token (the socket path is
    pre-authed, so bootstrapping needs no token; token is for later TCP use).

    auto_recall gates the recall/injection side only (prefetch → the
    <memory-context> block). It never gates turn capture, which is always-on.
    """
    ragger_base = Path.home() / ".ragger"
    socket_path = str(ragger_base / "ragger.sock")
    token = _read_token()

    cfg = {
        "host": "127.0.0.1",
        "port": "8432",
        "auth_token": token,
        "auto_recall": True,
        "auto_recall_mode": _DEFAULT_RECALL_MODE,
        "auto_recall_min_similarity": _DEFAULT_MIN_SIMILARITY,
        "socket_enable": True,
        "socket_path": socket_path,
    }

    # Prefer the live daemon; fall back to the DB when it is down.
    settings = _config_from_daemon(socket_path, token)
    if settings is None:
        settings = _config_from_db(ragger_base / "memories.db")

    if settings:
        raw_port = str(settings.get("port", "")).split("#")[0].strip()
        if raw_port:
            cfg["port"] = raw_port
        raw_bind = str(settings.get("bind", "")).split("#")[0].strip()
        if raw_bind and raw_bind != "0.0.0.0":
            cfg["host"] = raw_bind
        cfg["auto_recall"] = _as_bool(settings.get("auto_recall", ""), True)
        mode = str(settings.get("auto_recall_mode", "")).split("#")[0].strip()
        if mode in _RECALL_MODES:
            cfg["auto_recall_mode"] = mode
        raw_sim = str(settings.get("auto_recall_min_similarity", "")).split("#")[0].strip()
        try:
            if raw_sim:
                cfg["auto_recall_min_similarity"] = max(0.0, float(raw_sim))
        except ValueError:
            pass   # keep the default
        cfg["socket_enable"] = _as_bool(settings.get("socket_enable", ""), True)

    return cfg


# ---------------------------------------------------------------------------
# Shared instructions file (single source of truth across all Ragger hosts)
# ---------------------------------------------------------------------------
#
# docs/agent-memory-instructions.md is the canonical policy doc — installers
# copy it to ~/.ragger/agent-memory-instructions.md and `ragger mcp` also
# serves it to MCP clients via the `initialize` response. Rather than
# duplicating its wording in this schema's description (which drifts), we
# load the file at import time and extract the decision-capture-policy
# section directly. Falls back to a short static string if the file is
# missing so the plugin still works standalone.

_INSTRUCTIONS_PATH = Path.home() / ".ragger" / "agent-memory-instructions.md"
_DECISION_POLICY_FALLBACK = (
    "For 'decision' entries: capture generously (including generalized "
    "reusable takeaways, not just narrow pivots), leading with a punchy "
    "conclusion line, then rationale/scope/source context when known. "
    "(Fallback text — full policy normally loaded from "
    "~/.ragger/agent-memory-instructions.md, which was not found.)"
)


def _load_decision_capture_policy() -> str:
    """Extract the decision-capture-policy section from the shared
    instructions file so this schema's description stays in sync with
    docs/agent-memory-instructions.md without copy-pasting text."""
    try:
        text = _INSTRUCTIONS_PATH.read_text(encoding="utf-8")
    except OSError:
        return _DECISION_POLICY_FALLBACK
    marker = '### Capture policy for `category: "decision"`'
    start = text.find(marker)
    if start == -1:
        return _DECISION_POLICY_FALLBACK
    # Section runs until the next "**Do not store" line or next "## " heading.
    rest = text[start:]
    end = len(rest)
    for stop_marker in ("\n**Do not store", "\n## "):
        idx = rest.find(stop_marker, len(marker))
        if idx != -1:
            end = min(end, idx)
    return rest[:end].strip()


_DECISION_CAPTURE_POLICY = _load_decision_capture_policy()

# ---------------------------------------------------------------------------
# Tool schemas exposed to the Hermes agent
# ---------------------------------------------------------------------------

SEARCH_SCHEMA = {
    "name": "ragger_search",
    "description": (
        "Search semantic memory for relevant facts, past context, decisions, and preferences. "
        "Uses hybrid vector + BM25 search. Call at conversation start or whenever "
        "prior context may be relevant."
    ),
    "parameters": {
        "type": "object",
        "properties": {
            "query": {
                "type": "string",
                "description": "What to search for — a question, topic, or keyword.",
            },
            "limit": {
                "type": "integer",
                "description": "Maximum number of results (default: the `default_search_limit` setting).",
            },
        },
        "required": ["query"],
    },
}

STORE_SCHEMA = {
    "name": "ragger_store",
    "description": (
        "Store a fact, decision, preference, or piece of context into semantic memory "
        "for future retrieval. Use for anything worth remembering across conversations: "
        "user preferences, project decisions, key facts, lessons learned.\n\n"
        + _DECISION_CAPTURE_POLICY
    ),
    "parameters": {
        "type": "object",
        "properties": {
            "text": {
                "type": "string",
                "description": "The text to store.",
            },
            "category": {
                "type": "string",
                "description": (
                    "Free-form label, not a database-enforced enum (Ragger does a plain "
                    "string match server-side — any string works, but stick to the "
                    "convention for consistent retrieval). Convention: 'fact', "
                    "'preference', or 'lesson'. Default: 'fact'. 'decision' is NOT "
                    "accepted here: a decision needs a trigger, so use memory_decision."
                ),
            },
        },
        "required": ["text"],
    },
}


DECISION_SCHEMA = {
    "name": "memory_decision",
    "description": (
        "Record a standing decision: a ruling plus the situation it applies to. "
        "`trigger` is REQUIRED and is written the way a FUTURE question would be "
        "asked (e.g. 'Use when choosing a full-text index strategy') -- search "
        "matches on it, so phrase it in the asker's words, not the conclusion's. "
        "To replace an earlier decision, pass its id in `supersedes`; the old one "
        "is kept and marked superseded, never overwritten. This is the ONLY "
        "way to store a decision: ragger_store(category='decision') is rejected. "
        "The result may carry `possible_supersedes`: other active decisions this "
        "one may be replacing (hint only — nothing was changed; review them)."
    ),
    "parameters": {
        "type": "object",
        "properties": {
            "text": {"type": "string", "description": "The ruling itself, imperative."},
            "trigger": {"type": "string",
                        "description": "When this applies, in the vocabulary of a future query."},
            "rationale": {"type": "string",
                          "description": "Why; alternatives considered and rejected."},
            "scope": {"type": "string", "description": "What this does NOT apply to."},
            "tags": {"type": "array", "items": {"type": "string"}},
            "status": {"type": "string", "enum": ["current", "provisional", "pending"],
                       "description": "Default current. provisional = agreed, not yet proven."},
            "supersedes": {"type": "integer", "description": "knowledge id this replaces (any kind)."},
            "evidence": {"type": "array",
                         "items": {"type": ["integer", "string"]},
                         "description": "episode ids (or \"episode:<id>\" handles) this rests on. Cite an episode you relied on; get ids from memory_search (layer 'episode') hits."},
        },
        "required": ["text", "trigger"],
    },
}


MEMORY_NOTE_SCHEMA = {
    "name": "memory_note",
    "description": (
        "Store a note (fact, preference, lesson) into memory. To scope a note "
        "to a project, tag it (e.g. `project:ragger`). The result may carry "
        "`possible_supersedes`: current "
        "decisions this note may contradict (hint only -- nothing was changed; "
        "review them and use memory_decision for a real ruling). Pass evidence "
        "(episode ids from search) when you are recording a synthesized "
        "insight; it is stored as an insight linked to those sources. "
        "`trigger` is only valid on an insight (with evidence); `session` is "
        "recorded on the stored row."
    ),
    "parameters": {
        "type": "object",
        "properties": {
            "text": {"type": "string", "description": "The note text."},
            "tags": {"type": "array", "items": {"type": "string"},
                     "description": "Optional tags (use `project:<name>` to scope)."},
            "evidence": {"type": "array",
                         "items": {"type": ["integer", "string"]},
                         "description": "episode ids (or \"episode:<id>\" handles) this note synthesizes; get ids from memory_search (layer 'episode') hits. When present the note is stored as an insight (response carries \"kind\":\"insight\") instead of a plain note."},
            "trigger": {"type": "string",
                        "description": "When this insight applies, in the vocabulary of a future query. Only valid together with evidence; on a plain note the server rejects it."},
            "session": {"type": "string",
                        "description": "Session GUID to record as provenance ('current' resolves to this Hermes session)."},
        },
        "required": ["text"],
    },
}


MEMORY_TIMELINE_SCHEMA = {
    "name": "memory_timeline",
    "description": (
        "What happened recently, as a deterministic newest-first list (no "
        "search ranking). granularity 'turn' = per-exchange summaries "
        "(falling back to raw user text), 'episode' = episode summaries "
        "(default), 'session' = one row per session (guid, name, turn span, "
        "episode count, newest episode text), 'knowledge' = stored knowledge "
        "rows newest first (id, kind, status). Filters: session GUID ('current' = this conversation), since/until "
        "('YYYY-MM-DD', 'YYYY-MM-DD HH:MM:SS', or relative '30d'/'12h'). "
        "Page through with the returned next_cursor; null means the end."
    ),
    "parameters": {
        "type": "object",
        "properties": {
            "session": {"type": "string", "description": "Only this session GUID ('current' = this one)."},
            "since": {"type": "string", "description": "Lower time bound."},
            "until": {"type": "string", "description": "Upper time bound (bare date = end of day)."},
            "granularity": {"type": "string", "enum": ["turn", "episode", "session", "knowledge"],
                            "description": "turn | episode | session | knowledge (default episode)."},
            "limit": {"type": "integer", "description": "Page size (default 20, max 100)."},
            "cursor": {"type": "string", "description": "Opaque next_cursor from the previous page."},
        },
    },
}


MEMORY_UPDATE_SCHEMA = {
    "name": "memory_update",
    "description": (
        "Curate one row's METADATA by typed handle: knowledge status (legal "
        "transitions only; 'superseded' is set only by storing a superseding "
        "row), tags (replaces the whole set). Agent notes accept tags; "
        "summarizer rollups and turn / turn_summary / document rows are not "
        "editable. Text is "
        "NEVER edited in place -- to change what something says, store a new "
        "decision (memory_decision with supersedes) or note. Returns the "
        "updated row."
    ),
    "parameters": {
        "type": "object",
        "properties": {
            "id": {"type": "string", "description": "Typed handle '<layer>:<rowid>'."},
            "status": {"type": "string",
                       "description": "Knowledge status: current | provisional | pending | retired."},
            "tags": {"type": ["array", "string"], "items": {"type": "string"},
                     "description": "Replacement tags (array) or comma-separated string; replaces the whole set."},
        },
        "required": ["id"],
    },
}




MEMORY_SEARCH_SCHEMA = {
    "name": "memory_search",
    "description": (
        "Layered search across the conversation and knowledge corpora (turn "
        "summaries, episodes, knowledge). Returns typed handles "
        "+ snippets only -- call memory_get with chosen handles for full text. "
        "Documents are NOT searched here -- use document_search. "
        "`layers` narrows by layer; omit for all. `kinds` narrows knowledge "
        "hits (decision, insight, note). Pass session='current' to search "
        "only this conversation, or exclude_session='current' to skip it. "
        "status: 'active' (default) hides superseded/retired knowledge; 'any' "
        "includes them. since/until: 'YYYY-MM-DD', 'YYYY-MM-DD HH:MM:SS', or "
        "relative ('30d', '12h')."
    ),
    "parameters": {
        "type": "object",
        "properties": {
            "query": {"type": "string", "description": "What to search for."},
            "layers": {"type": "array", "items": {"type": "string"},
                       "description": "Subset of: turn_summary, episode, knowledge. 'turn' is raw exchange text, searched only when named explicitly (prefer turn_summary/episode). 'session' matches session titles (FTS only, opt-in; hits are 'session:<guid>'). Documents use document_search. Legacy 'decision'/'insight' are accepted and mean knowledge of that kind."},
            "kinds": {"type": "array", "items": {"type": "string"},
                      "description": "Narrow knowledge hits: decision, insight, note."},
            "since": {"type": "string", "description": "Only results at/after this time."},
            "until": {"type": "string", "description": "Only results at/before this time."},
            "status": {"type": "string",
                       "description": "Knowledge only: active (default) | any | one exact status."},
            "session": {"type": "string",
                        "description": "Only this session GUID ('current' = this session)."},
            "exclude_session": {"type": "string",
                                "description": "Drop this session GUID ('current' = this session)."},
            "limit": {"type": "integer", "description": "Max results (default 10, max 50)."},
            "max_tokens": {"type": "integer",
                           "description": "Token budget (~chars/4) over snippets; 0 = none."},
            "mode": {"type": "string",
                     "description": "hybrid (default) | semantic (vector only; needs an embedder) | keyword (text index only)."},
            "tags": {"type": ["array", "string"], "items": {"type": "string"},
                     "description": "Knowledge rows must carry ALL listed tags (AND rule; trimmed, case-insensitive; `project:<name>` is just a tag). A comma string is accepted. Layers without tags are excluded."},
        },
        "required": ["query"],
    },
}


DOCUMENT_SEARCH_SCHEMA = {
    "name": "document_search",
    "description": (
        "Search imported documents (their own verb; memory_search does not "
        "cover them). Returns document:<N> handles + snippets -- call "
        "memory_get with chosen handles for full text. `source` narrows to "
        "paths containing this substring (case-insensitive)."
    ),
    "parameters": {
        "type": "object",
        "properties": {
            "query": {"type": "string", "description": "What to search for."},
            "source": {"type": "string",
                       "description": "Only documents whose stored source path contains this."},
            "limit": {"type": "integer", "description": "Max results (default 10, max 50)."},
            "mode": {"type": "string",
                     "description": "hybrid (default) | semantic (vector only; needs an embedder) | keyword (text index only)."},
        },
        "required": ["query"],
    },
}


MEMORY_GET_SCHEMA = {
    "name": "memory_get",
    "description": (
        "Read full memory rows by typed handles (from memory_search), or page "
        "through one session's conversation history. Exactly one mode per call: "
        "ids, or session (+optional after_turn/before_turn/limit). expand: none | "
        "context (neighbouring turns/chunks) | sources (one level down: a "
        "knowledge row's episodes, an episode's summaries, a summary's "
        "turn) | chain "
        "(a knowledge row's full supersede lineage, oldest to newest; may "
        "cross kinds). Pass session='current' for this conversation."
    ),
    "parameters": {
        "type": "object",
        "properties": {
            "ids": {"type": "array", "items": {"type": "string"},
                    "description": "Typed handles '<layer>:<rowid>' (mode 1)."},
            "expand": {"type": "string", "description": "none | context | sources | chain."},
            "session": {"type": "string",
                        "description": "Session GUID for history paging (mode 2; 'current' = this session)."},
            "after_turn": {"type": "integer",
                           "description": "History: turns with turn_id > this (0 = from start)."},
            "before_turn": {"type": "integer",
                            "description": "History: turns with turn_id < this (0 = to end)."},
            "limit": {"type": "integer", "description": "History page size (default 20, max 100)."},
        },
    },
}


# ---------------------------------------------------------------------------
# MemoryProvider implementation
# ---------------------------------------------------------------------------

class RaggerMemoryProvider(MemoryProvider):
    """Ragger local semantic memory via HTTP API."""

    def __init__(self):
        self._base_url = "http://127.0.0.1:8432"
        self._auth_token = ""
        self._auto_recall = True
        self._auto_recall_mode = _DEFAULT_RECALL_MODE
        self._auto_recall_min_similarity = _DEFAULT_MIN_SIMILARITY
        self._recent_user: List[str] = []     # last few user messages, for short-prompt recall
        self._flags_warned = False
        self._socket_enable = True
        self._socket_path = str(Path.home() / ".ragger" / "ragger.sock")
        self._model = ""
        self._session_id = ""   # Hermes session id; provenance for memory_decision
        self._turn_started = 0  # epoch when the current user prompt arrived (started_at)
        self._spool_lock = threading.Lock()
        # Circuit breaker. Touched from the gateway thread and the post-turn
        # async thread, so both accessors take one lock (PHASE9B step 9).
        import time as _time
        self._time = _time
        self._failures = 0
        self._breaker_until = 0.0
        self._breaker_lock = threading.Lock()

    @property
    def name(self) -> str:
        return "ragger"

    # ------------------------------------------------------------------
    # Circuit breaker helpers
    # ------------------------------------------------------------------

    def _breaker_open(self) -> bool:
        with self._breaker_lock:
            if self._failures < _CIRCUIT_THRESHOLD:
                return False
            if self._time.monotonic() >= self._breaker_until:
                self._failures = 0
                return False
            return True

    def _record_ok(self) -> None:
        with self._breaker_lock:
            self._failures = 0

    def _classify(self, got):
        """Shared classification of a _post_status() result.

        Returns (ok, payload):
          - got is None      -> (False, message) and a breaker FAILURE: the
            daemon never answered (socket error, timeout).
          - status >= 400    -> (False, server message) and a breaker OK:
            the daemon answered; a 4xx is the caller's mistake, so it must
            not trip the breaker (PHASE9B step 9).
          - otherwise        -> (True, parsed JSON body), breaker OK.
        """
        if got is None:
            self._record_fail()
            return False, "Ragger request failed. Is the daemon running? Try: ragger start"
        self._record_ok()
        status, body = got
        if status >= 400:
            return False, body.strip()
        try:
            return True, json.loads(body)
        except ValueError:
            return False, "Ragger returned a non-JSON reply: " + body[:200]

    def _agent_tool_result(self, got):
        """Shared result handling for the Phase 2 agent tools (memory_search /
        memory_get): _post_status returned None (daemon down) or a
        (status, body) pair. A 4xx body is the server's ERROR message."""
        ok, payload = self._classify(got)
        return json.dumps({"error": payload} if not ok else payload)

    def _record_fail(self) -> None:
        count = 0
        with self._breaker_lock:
            self._failures += 1
            if self._failures >= _CIRCUIT_THRESHOLD:
                self._breaker_until = self._time.monotonic() + _CIRCUIT_COOLDOWN
                # Log on the rising edge only. Before this, every failure
                # past the threshold logged again — a daemon that stayed down
                # turned each turn into another warning line.
                if self._failures == _CIRCUIT_THRESHOLD:
                    count = self._failures
        if count:
            logger.warning(
                "Ragger circuit breaker tripped after %d failures — "
                "pausing for %ds. Is 'ragger start' running?",
                count, int(_CIRCUIT_COOLDOWN),
            )

    # ------------------------------------------------------------------
    # HTTP helpers
    # ------------------------------------------------------------------

    def _headers(self) -> dict:
        h = {"Content-Type": "application/json"}
        if self._auth_token:
            h["Authorization"] = f"Bearer {self._auth_token}"
        return h

    def _get(self, path: str, timeout: float = 3.0) -> Optional[dict]:
        if self._socket_enable:
            return self._request_unix("GET", path, None, timeout)
        url = self._base_url + path
        req = urllib.request.Request(url, headers=self._headers())
        try:
            with urllib.request.urlopen(req, timeout=timeout) as resp:
                return json.loads(resp.read())
        except Exception as exc:
            logger.debug("Ragger GET %s: %s", path, exc)
            return None

    def _post(self, path: str, payload: dict, timeout: float = 5.0) -> Optional[dict]:
        if self._socket_enable:
            return self._request_unix("POST", path, payload, timeout)
        url = self._base_url + path
        data = json.dumps(payload).encode()
        req = urllib.request.Request(url, data=data, headers=self._headers(), method="POST")
        try:
            with urllib.request.urlopen(req, timeout=timeout) as resp:
                return json.loads(resp.read())
        except Exception as exc:
            logger.debug("Ragger POST %s: %s", path, exc)
            return None

    def _post_status(self, path: str, payload: dict, timeout: float = 5.0):
        """POST and return (http_status, body_text), or None on a TRANSPORT
        failure (daemon down, timeout). Unlike _post(), a 4xx comes back as a
        value: a validation error is the caller's mistake and must neither be
        reported as 'daemon down' nor trip the circuit breaker."""
        body = json.dumps(payload).encode()
        if self._socket_enable:
            conn = _UnixSocketHTTPConnection(self._socket_path, timeout=timeout)
            try:
                conn.request("POST", path, body=body, headers=self._headers())
                resp = conn.getresponse()
                return resp.status, resp.read().decode("utf-8", "replace")
            except Exception as exc:
                logger.debug("Ragger POST %s (socket): %s", path, exc)
                return None
            finally:
                conn.close()
        req = urllib.request.Request(self._base_url + path, data=body,
                                     headers=self._headers(), method="POST")
        try:
            with urllib.request.urlopen(req, timeout=timeout) as resp:
                return resp.status, resp.read().decode("utf-8", "replace")
        except urllib.error.HTTPError as exc:
            return exc.code, exc.read().decode("utf-8", "replace")
        except Exception as exc:
            logger.debug("Ragger POST %s: %s", path, exc)
            return None

    def _request_unix(self, method: str, path: str, payload: Optional[dict], timeout: float) -> Optional[dict]:
        """Send a request over the Ragger Unix domain socket."""
        conn = _UnixSocketHTTPConnection(self._socket_path, timeout=timeout)
        try:
            body = json.dumps(payload).encode() if payload is not None else None
            conn.request(method, path, body=body, headers=self._headers())
            resp = conn.getresponse()
            data = resp.read()
            if resp.status >= 400:
                logger.debug("Ragger %s %s: HTTP %d %s", method, path, resp.status, data[:200])
                return None
            return json.loads(data)
        except Exception as exc:
            logger.debug("Ragger %s %s (socket): %s", method, path, exc)
            return None
        finally:
            conn.close()

    # ------------------------------------------------------------------
    # MemoryProvider interface
    # ------------------------------------------------------------------

    def is_available(self) -> bool:
        """Return True when Ragger is installed, reachable or not.

        Hermes asks once per session and disables the provider for the WHOLE
        session on False. A daemon that is restarting or briefly down must not
        cost a session of capture: turns are spooled while it is unreachable
        (see _spool_turn) and the circuit breaker keeps recall cheap. Only a
        machine with no ~/.ragger at all reports unavailable.
        """
        if not (Path.home() / ".ragger").is_dir():
            return False
        if not self._daemon_reachable():
            logger.warning("Ragger daemon is not reachable; turns will be spooled to %s "
                           "and replayed when it is back.", _SPOOL_PATH)
        return True

    def _daemon_reachable(self) -> bool:
        """True if GET /health answers status ok."""
        cfg = _load_ragger_config()
        if cfg["socket_enable"]:
            conn = _UnixSocketHTTPConnection(cfg["socket_path"], timeout=2.0)
            try:
                headers = {}
                if cfg["auth_token"]:
                    headers["Authorization"] = f"Bearer {cfg['auth_token']}"
                conn.request("GET", "/health", headers=headers)
                resp = conn.getresponse()
                data = json.loads(resp.read())
                return data.get("status") == "ok"
            except Exception:
                return False
            finally:
                conn.close()
        url = f"http://{cfg['host']}:{cfg['port']}/health"
        req = urllib.request.Request(url)
        if cfg["auth_token"]:
            req.add_header("Authorization", f"Bearer {cfg['auth_token']}")
        try:
            with urllib.request.urlopen(req, timeout=2.0) as resp:
                data = json.loads(resp.read())
                return data.get("status") == "ok"
        except Exception:
            return False

    def initialize(self, session_id: str, **kwargs) -> None:
        self._session_id = session_id or ""
        cfg = _load_ragger_config()
        self._base_url = f"http://{cfg['host']}:{cfg['port']}"
        self._auth_token = cfg["auth_token"]
        self._auto_recall = cfg["auto_recall"]
        self._auto_recall_mode = cfg["auto_recall_mode"]
        self._auto_recall_min_similarity = cfg["auto_recall_min_similarity"]
        # Learn, once per session and off the gateway thread, whether the daemon
        # is capturing and summarizing; say so in the log if it is not.
        threading.Thread(target=self._check_daemon_flags, daemon=True,
                         name="ragger-flags").start()
        self._socket_enable = cfg["socket_enable"]
        self._socket_path = cfg["socket_path"]

    def system_prompt_block(self) -> str:
        # The full usage guidance, read at call time so an edit to the file
        # applies from the next session. Falls back to a short static block if
        # the file is missing (installer not run).
        try:
            text = _INSTRUCTIONS_PATH.read_text(encoding="utf-8").strip()
        except OSError:
            text = ""
        if text:
            return text
        return (
            "# Ragger Memory\n"
            "Local semantic memory is active. Use ragger_search to recall past context, "
            "facts, decisions, and preferences. Use ragger_store to save anything worth "
            "remembering across conversations."
        )

    def _check_daemon_flags(self) -> None:
        """Log once if the daemon is not capturing or not summarizing.

        Reads GET /health: capture_turns (bool), summarizer_model and
        summarizer_engine (strings; "" = not configured). Never raises."""
        if self._flags_warned:
            return
        try:
            health = self._get("/health", timeout=3.0)
        except Exception:
            return
        if not isinstance(health, dict):
            return
        self._flags_warned = True
        if health.get("capture_turns") is False:
            logger.warning("Ragger: capture_turns is off, so turns are NOT being recorded "
                           "(turn it on in the Ragger dashboard or `ragger config set capture_turns true`).")
        if "summarizer_model" in health:
            if not health.get("summarizer_model"):
                logger.warning("Ragger: no summarizer is configured, so captured turns will not be summarized.")
            elif not health.get("summarizer_engine"):
                logger.warning("Ragger: summarizer model '%s' is not served by any configured endpoint.",
                               health.get("summarizer_model"))
            elif health.get("summarizer_reachable") is False:
                logger.warning("Ragger: the summarizer endpoint '%s' is not answering, so turns are "
                               "captured but not summarized until it is back.",
                               health.get("summarizer_engine"))

    def queue_prefetch(self, query: str, *, session_id: str = "") -> None:
        """No-op placeholder.

        Recipe-based memory injection (0.17.1 step 6) will replace the
        former prefetch pipeline; until then there is nothing to do here.
        """
        return None

    @staticmethod
    def _message_text(content) -> str:
        """Plain text of one message's content; tool_use/tool_result blocks dropped."""
        if isinstance(content, str):
            return content
        if not isinstance(content, list):
            return ""
        out = []
        for part in content:
            if isinstance(part, str):
                out.append(part)
            elif isinstance(part, dict) and part.get("type") in (None, "text"):
                text = part.get("text")
                if isinstance(text, str):
                    out.append(text)
        return "\n".join(p for p in out if p)

    @classmethod
    def _assistant_text_for_turn(cls, messages, final_text: str) -> str:
        """Every assistant text block of the CURRENT turn, oldest first.

        Hermes passes `final_response` — the LAST assistant message only
        (run_agent.py, _sync_external_memory_for_turn). An answer that speaks,
        calls tools, then speaks again therefore reached Ragger with everything
        before the final block missing.

        `messages` is the agent's whole working list, not a per-turn slice, so
        scan back to the most recent user message and keep only what follows.
        Never raises: capture must not break a turn.
        """
        try:
            if not isinstance(messages, list) or not messages:
                return final_text
            start = 0
            for i in range(len(messages) - 1, -1, -1):
                msg = messages[i]
                if isinstance(msg, dict) and msg.get("role") == "user":
                    start = i + 1
                    break
            parts = []
            for msg in messages[start:]:
                if not isinstance(msg, dict) or msg.get("role") != "assistant":
                    continue
                text = cls._message_text(msg.get("content")).strip()
                if text:
                    parts.append(text)
            # The final response is usually the last block already; only append
            # it when the transcript does not end with it (held/rewritten turns).
            if final_text and final_text.strip():
                if not parts or parts[-1] != final_text.strip():
                    parts.append(final_text.strip())
            return "\n\n".join(parts) if parts else final_text
        except Exception:          # capture must never break the turn
            return final_text

    def post_turn_finalized(self, turn_data: dict, **kwargs) -> None:
        """Hook called after *every* turn finalization, including interrupted ones.
        
        This is the capture point that bypasses Hermes's skip-on-interrupt logic.
        X57: it posts the turn's messages through the same /message path as
        sync_turn, and ONLY for turns sync_turn did not already post — the
        guard lives in the registered hook (register(), _capture_interrupted_turn):
        Hermes fires sync_turn for completed turns and skips it when
        interrupted=True (run_agent.py, _sync_external_memory_for_turn), so the
        interrupted-only filter is exactly "sync_turn did not post this turn".
        Empty sides are skipped (no substance to capture); an interrupted
        turn's user text is posted as a plain user message so it stays
        searchable and Ragger can assemble the partial turn.
        
        turn_data format (from Hermes):
            {
                "user": str,
                "assistant": str,
                "model": str,
                "session_id": str,
                "interrupted": bool,
            }
        """
        # Skip if user content is missing — nothing to capture at all
        if not turn_data or not turn_data.get("user"):
            return

        user = turn_data["user"]
        assistant = turn_data.get("assistant", "")
        session_id = turn_data.get("session_id", "")

        # Post asynchronously so we don't block turn finalization
        def _post_async():
            self._post_messages(user, assistant, session_id=session_id)

        thread = threading.Thread(target=_post_async, daemon=True, name="ragger-post-turn")
        thread.start()

    def _get_session_title(self, session_id: str) -> str:
        """Look up the current Hermes session title from ~/.hermes/state.db.

        Hermes sets sessions.title once auto-titling completes (usually a few
        turns in), so early turns in a session will get empty/NULL back —
        that's expected, not an error. Best-effort: any failure (locked DB,
        missing file, etc.) returns "" rather than raising, since this must
        never block turn capture.
        """
        if not session_id:
            return ""
        try:
            import sqlite3
            state_db = Path.home() / ".hermes" / "state.db"
            conn = sqlite3.connect(f"file:{state_db}?mode=ro", uri=True, timeout=1.0)
            try:
                row = conn.execute(
                    "SELECT title FROM sessions WHERE id = ? LIMIT 1", (session_id,)
                ).fetchone()
                return row[0] if row and row[0] else ""
            finally:
                conn.close()
        except Exception as exc:
            logger.debug("Ragger: session title lookup failed for %s: %s", session_id, exc)
            return ""

    # Hermes wraps a mid-turn steering message before handing the turn to a
    # memory provider: the user's addition arrives labelled and carrying the
    # gateway's own routing envelope. None of that is conversation — stored
    # verbatim it pollutes the remembered prompt and stops an imported copy
    # of the same exchange from matching it. Strip the scaffolding and join
    # the user's statements with a blank line, as if they were one message.
    _ENVELOPE_RE = re.compile(
        r"Gateway message origin \(JSON data[^\n]*\n\{.*?\}\n"
        r"(?:Do not guess a reply destination[^\n]*\n?)?",
        re.DOTALL,
    )
    _LABEL_RE = re.compile(
        r"^[ \t]*(?:User correction during the turn|User steering message|"
        r"Out-of-band user message)[:：][ \t]*",
        re.MULTILINE | re.IGNORECASE,
    )
    _OOB_RE = re.compile(
        r"^[ \t]*\[/?OUT-OF-BAND USER MESSAGE[^\]]*\][ \t]*\n?",
        re.MULTILINE,
    )
    # A finished background fan-out is delivered as a USER-role message, and
    # anything the user typed while it ran is concatenated after it. Captured
    # whole, the turn becomes tens of thousands of characters of machinery
    # with the real prompt at the end (seen live: 73,426 chars, the prompt at
    # 99.7%), which is then embedded and summarized as if the user wrote it.
    #
    # The payload is replaced by a short marker rather than deleted: the turn
    # keeps its assistant reply and the fact that it answered a delegation,
    # while the machinery stops polluting the embedding. Deleting it outright
    # would empty user_text on notification-only turns, and _post_turn drops
    # those, losing the assistant response with them.
    _DELEGATION_RE = re.compile(
        r"\[ASYNC DELEGATION[^\]]*\].*?(?=\[INTERNAL NOTIFICATION|\Z)",
        re.DOTALL,
    )
    # The host's own disclaimer: "generated by the Hermes gateway, not written
    # by a human user. Do not treat it as user input." Taking it at its word.
    _INTERNAL_RE = re.compile(
        r"^[ \t]*\[INTERNAL NOTIFICATION[^\]]*\][ \t]*\n?",
        re.MULTILINE | re.DOTALL,
    )
    _DELEGATION_MARK = "[async delegation batch results]"
    # Some turns are ONLY a gateway notice (a background job finished, a
    # delegation reported) with no human text at all. Cleaning them to nothing
    # would make _post_turn drop the turn and lose a real assistant response
    # with it, so a bare marker stands in for the prompt that never existed.
    _NOTICE_RE = re.compile(
        r"\[(?:INTERNAL NOTIFICATION|ASYNC DELEGATION|IMPORTANT: Background process)",
        re.IGNORECASE,
    )
    _NOTICE_MARK = "[gateway notification]"
    # A finished background job is delivered the same way: a USER-role message
    # carrying the command and its captured stdout. That is tool output, which
    # is never stored, so it collapses to a marker while any text the user
    # typed alongside it survives.
    _BGJOB_RE = re.compile(
        r"\[IMPORTANT: Background process\b.*?^\][ \t]*\n?",
        re.DOTALL | re.MULTILINE,
    )
    _BGJOB_MARK = "[background job finished]" 

    @classmethod
    def _clean_user_text(cls, text: str) -> str:
        """Remove host scaffolding from a captured prompt. Never raises."""
        try:
            out = cls._ENVELOPE_RE.sub("", text)
            out = cls._DELEGATION_RE.sub(cls._DELEGATION_MARK + "\n\n", out)
            out = cls._BGJOB_RE.sub(cls._BGJOB_MARK + "\n\n", out)
            out = cls._INTERNAL_RE.sub("", out)
            out = cls._OOB_RE.sub("", out)
            out = cls._LABEL_RE.sub("", out)
            out = re.sub(r"\n{3,}", "\n\n", out).strip()
            # Never let cleaning empty a turn that really happened.
            if not out and cls._NOTICE_RE.search(text):
                return cls._NOTICE_MARK
            return out
        except Exception:          # capture must never break the turn
            return text

    def _post_messages(self, user_content: str, assistant_content: str, *,
                       session_id: str = "") -> None:
        """Internal: POST a turn as separate /message messages (X57), user first.

        Called from sync_turn (normal path) and post_turn_finalized (catch-all
        for interrupted turns). Each POST follows the message contract:
        role/text/session_guid/agent/created_ms (+ model, session_name and
        name_source when known). Empty sides are skipped; an empty session_id
        still posts (the server archives it without assembling a turn — we
        never invent or share a fallback id).
        """
        now_ms = int(self._time.time() * 1000)
        # The user message keeps its arrival time (on_turn_start, epoch
        # milliseconds) so a spooled copy replays in the original order.
        user_ms = (self._turn_started
                   if 0 < self._turn_started <= now_ms else now_ms)
        title = self._get_session_title(session_id)

        def build(role: str, text: str, created_ms: int) -> dict:
            msg = {"role": role, "text": text,
                   "session_guid": session_id or "",
                   "agent": "hermes", "created_ms": created_ms}
            if self._model:
                msg["model"] = self._model
            if title:
                msg["session_name"] = title
                msg["name_source"] = "hermes_title"
            return msg

        user_clean = self._clean_user_text(user_content) if user_content else ""
        if user_clean:
            self._send_capture("/message", build("user", user_clean, user_ms))
        if assistant_content:
            self._send_capture("/message", build("assistant", assistant_content, now_ms))

    def _send_capture(self, path: str, payload: dict) -> None:
        """POST one capture payload; spool it when delivery fails. Never raises.

        Transport failure and a 5xx both spool (the daemon could not take it —
        resending may fix it); a 4xx is a rejection of *this* payload, logged
        at debug and dropped, exactly as spool replay treats a rejected line.
        """
        if self._breaker_open():
            self._spool_turn(dict(payload, path=path))
            return
        got = self._post_status(path, payload, timeout=4.0)
        ok, detail = self._classify(got)
        if got is None or got[0] >= 500:
            self._spool_turn(dict(payload, path=path))
            return
        if not ok:
            logger.debug("Ragger message capture: %s", detail)
        if _SPOOL_PATH.exists():
            threading.Thread(target=self._replay_spool, daemon=True,
                             name="ragger-spool-replay").start()

    def session_boundary(self, session_guid: str) -> None:
        """Tell Ragger the user paused here (manual compaction, X55 verb):
        close the session's open turn and queue its episode close.

        Fire-and-forget: bounded at 4 s, all errors logged at debug, never
        raised into the host, never vetoes the compaction. Sends nothing back.
        """
        if not session_guid:
            logger.debug("Ragger boundary: no session id for this compaction; skipped")
            return
        try:
            got = self._post_status(f"/session/{session_guid}/boundary", {}, timeout=4.0)
            if got is None:
                logger.debug("Ragger boundary: daemon unreachable for %s", session_guid)
            elif got[0] >= 400:
                logger.debug("Ragger boundary rejected for %s: %s %s",
                             session_guid, got[0], got[1][:200])
        except Exception as exc:      # the boundary must never break the host
            logger.debug("Ragger boundary failed for %s: %s", session_guid, exc)

    def _boundary_async(self, session_guid: str) -> None:
        """Fire a session boundary off-thread (X71): the host hook returns
        immediately and a slow/unreachable daemon never blocks it. The POST
        itself stays bounded at 4 s inside session_boundary; errors are logged
        at debug there. A daemon thread never keeps the process alive."""
        if not session_guid:
            return
        threading.Thread(target=self.session_boundary, args=(session_guid,),
                         daemon=True, name="ragger-boundary").start()

    def on_session_switch(self, new_session_id: str, *,
                          parent_session_id: str = "", reset: bool = False,
                          rewound: bool = False, **kwargs) -> None:
        """Hermes reassigned the session id mid-process (memory_provider.py:200).

        A genuinely new conversation (``reset`` True — /new, /reset) ends the
        previous one: hard-close the OLD session (``parent_session_id``) through
        the X55 boundary verb, fire-and-forget. ``reset`` is False for /resume,
        /branch and compression (compression's boundary is the post_compaction
        hook instead), so nothing is sent for those — and never for the new
        session id, and never on a plain restart that resumes the same session
        (a restart calls initialize(), not on_session_switch).
        """
        if reset and parent_session_id:
            self._boundary_async(parent_session_id)

    # ------------------------------------------------------------------
    # Spool: turns the daemon could not take
    # ------------------------------------------------------------------

    def _spool_turn(self, payload: dict) -> None:
        """Append an undelivered message (or legacy turn) to the spool file.
        The payload carries its target path ("path" tag, X57). Never raises."""
        try:
            with self._spool_lock:
                _SPOOL_PATH.parent.mkdir(parents=True, exist_ok=True)
                with open(_SPOOL_PATH, "a", encoding="utf-8") as fh:
                    fh.write(json.dumps(payload, ensure_ascii=False) + "\n")
            logger.info("Ragger unreachable: turn spooled to %s", _SPOOL_PATH)
        except Exception as exc:
            logger.warning("Ragger: could not spool turn (%s); it is lost.", exc)

    def _replay_spool(self) -> None:
        """Send spooled payloads oldest first, each to the path it was tagged
        with (X57; an untagged legacy line replays to /turn). Stops at the
        first transport failure and keeps the rest; a payload the daemon
        rejects (4xx) is logged and dropped, since resending cannot fix it.
        Never raises."""
        try:
            with self._spool_lock:
                if not _SPOOL_PATH.exists():
                    return
                lines = _SPOOL_PATH.read_text(encoding="utf-8").splitlines()
                sent = 0
                for line in lines:
                    if not line.strip():
                        sent += 1
                        continue
                    try:
                        item = json.loads(line)
                    except ValueError:
                        logger.warning("Ragger spool: dropping unreadable line")
                        sent += 1
                        continue
                    path = item.pop("path", "/turn")
                    got = self._post_status(path, item, timeout=4.0)
                    if got is None:
                        self._record_fail()
                        break
                    if got[0] >= 400:
                        logger.warning("Ragger spool: daemon rejected a turn (%s): %s",
                                       got[0], got[1][:200])
                    sent += 1
                rest = lines[sent:]
                if rest:
                    _SPOOL_PATH.write_text("\n".join(rest) + "\n", encoding="utf-8")
                else:
                    _SPOOL_PATH.unlink()
                if sent:
                    logger.info("Ragger spool: replayed %d turn(s), %d left", sent, len(rest))
        except Exception as exc:
            logger.warning("Ragger spool replay failed: %s", exc)

    def get_tool_schemas(self) -> List[Dict[str, Any]]:
        return [SEARCH_SCHEMA, STORE_SCHEMA, DECISION_SCHEMA,
                MEMORY_SEARCH_SCHEMA, DOCUMENT_SEARCH_SCHEMA, MEMORY_GET_SCHEMA,
                MEMORY_NOTE_SCHEMA,
                MEMORY_TIMELINE_SCHEMA, MEMORY_UPDATE_SCHEMA]

    def handle_tool_call(self, tool_name: str, args: dict, **kwargs) -> str:
        """Tool entry point. Must never raise for bad arguments: anything the
        caller can pass that this code can't process comes back as an error
        JSON (PHASE9B step 9)."""
        try:
            return self._dispatch_tool_call(tool_name, args, **kwargs)
        except (TypeError, ValueError, AttributeError, KeyError) as exc:
            logger.debug("Ragger tool %s rejected arguments: %s", tool_name, exc)
            return json.dumps({"error": f"Invalid arguments for {tool_name}: {exc}"})

    def _dispatch_tool_call(self, tool_name: str, args: dict, **kwargs) -> str:
        if self._breaker_open():
            return json.dumps({
                "error": "Ragger temporarily unavailable (circuit breaker tripped). "
                         "Check that 'ragger start' is running. Will auto-retry."
            })

        if tool_name == "ragger_search":
            query = str(args.get("query", "")).strip()
            if not query:
                return json.dumps({"error": "Missing required parameter: query"})
            # X11 (M11): an omitted limit sends NO limit key so the server's
            # `default_search_limit` applies (the schema always said so; the
            # code used to hard-code 5). A passed limit keeps the old
            # coercion: int(), floored at 1, error JSON otherwise.
            payload: dict = {"query": query}
            if args.get("limit") is not None:
                try:
                    payload["limit"] = max(1, int(args["limit"]))
                except (TypeError, ValueError):
                    return json.dumps({"error": "limit must be an integer"})
            ok, result = self._classify(self._post_status("/search", payload))
            if not ok:
                return json.dumps({"error": result})
            hits = result.get("results", [])
            if not hits:
                return json.dumps({"result": "No relevant memories found."})
            items = [
                {"text": h.get("text", ""), "score": round(h.get("score", 0), 3)}
                for h in hits
            ]
            return json.dumps({"results": items, "count": len(items)})

        elif tool_name == "ragger_store":
            text = str(args.get("text", "")).strip()
            if not text:
                return json.dumps({"error": "Missing required parameter: text"})
            category = str(args.get("category", "fact")).strip() or "fact"
            if category == "decision":
                # The daemon rejects category=decision on /store (a decision
                # needs a trigger); say so here instead of a round trip.
                return json.dumps({"error": "a decision requires a trigger: use "
                                            "memory_decision (text + trigger), not "
                                            "ragger_store(category='decision')"})
            ok, result = self._classify(self._post_status(
                "/store",
                {
                    "text": text,
                    "metadata": {"category": category, "source": "hermes-agent"},
                },
            ))
            if not ok:
                return json.dumps({"error": result})
            return json.dumps({"result": "Stored.", "id": result.get("id", "")})

        elif tool_name == "memory_decision":
            text = str(args.get("text", "")).strip()
            trigger = str(args.get("trigger", "")).strip()
            if not text or not trigger:
                return json.dumps({"error": "memory_decision requires both text and trigger"})
            payload = {"text": text, "trigger": trigger, "session": self._session_id}
            # X73: name the producing model when the plugin knows it (the same
            # field the capture path posts); the server falls back to the
            # session's own model when this is absent.
            if self._model:
                payload['model'] = self._model
            for key in ("rationale", "scope", "status"):
                if args.get(key):
                    payload[key] = str(args[key])
            if args.get("tags"):
                payload["tags"] = [str(t) for t in args["tags"]]
            if args.get("supersedes") is not None:
                v, err = _int_or_error(args["supersedes"], "supersedes")
                if err:
                    return json.dumps({"error": err})
                payload["supersedes"] = v
            if args.get("evidence"):
                # LR S80: episode ids or "episode:<id>" handles; the server
                # parses both, so pass values through and only reject junk.
                ev = args["evidence"]
                if not isinstance(ev, list) or not all(
                        isinstance(x, int) or isinstance(x, str) for x in ev):
                    return json.dumps({"error": 'evidence must be a list of '
                                                'episode ids or "episode:<id>" handles'})
                payload["evidence"] = ev
            got = self._post_status("/decision", payload)
            if got is None:
                self._record_fail()
                return json.dumps({
                    "error": "Ragger store failed. Is the daemon running? Try: ragger start"
                })
            self._record_ok()   # the daemon answered, even if it said 400
            status, body = got
            if status >= 400:
                return json.dumps({"error": body.strip()})
            try:
                return json.dumps(json.loads(body))
            except ValueError:
                return json.dumps({"error": "Ragger returned a non-JSON reply: " + body[:200]})

        elif tool_name == "memory_search":
            query = str(args.get("query", "")).strip()
            if not query:
                return json.dumps({"error": "Missing required parameter: query"})
            payload: dict = {"query": query}
            for key in ("since", "until", "status", "mode"):
                if args.get(key):
                    payload[key] = str(args[key])
            if args.get("layers"):
                payload["layers"] = [str(x) for x in args["layers"]]
            if args.get("kinds"):
                payload["kinds"] = [str(x) for x in args["kinds"]]
            if args.get("tags"):
                t = args["tags"]
                payload["tags"] = [str(x) for x in t] if isinstance(t, list) else str(t)
            # 'current' resolves to this Hermes session before posting.
            if args.get("session"):
                s = str(args["session"])
                payload["session"] = self._session_id if s == "current" else s
            if args.get("exclude_session"):
                s = str(args["exclude_session"])
                payload["exclude_session"] = self._session_id if s == "current" else s
            for key in ("limit", "max_tokens"):
                if args.get(key) is not None:
                    v, err = _int_or_error(args[key], key)
                    if err:
                        return json.dumps({"error": err})
                    payload[key] = v
            got = self._post_status("/memory/search", payload)
            return self._agent_tool_result(got)

        elif tool_name == "document_search":
            query = str(args.get("query", "")).strip()
            if not query:
                return json.dumps({"error": "Missing required parameter: query"})
            payload = {"query": query}
            if args.get("source"):
                payload["source"] = str(args["source"])
            if args.get("mode"):
                payload["mode"] = str(args["mode"])
            if args.get("limit") is not None:
                v, err = _int_or_error(args["limit"], "limit")
                if err:
                    return json.dumps({"error": err})
                payload["limit"] = v
            got = self._post_status("/memory/documents", payload)
            return self._agent_tool_result(got)

        elif tool_name == "memory_note":
            text = str(args.get("text", "")).strip()
            if not text:
                return json.dumps({"error": "Missing required parameter: text"})
            # LR S59: session provenance the way memory_decision sends it;
            # 'current' resolves to this Hermes session.
            payload = {"text": text, "session": self._session_id}
            # X73: name the producing model when known (server falls back to
            # the session's own model otherwise).
            if self._model:
                payload['model'] = self._model
            if args.get("tags"):
                payload["tags"] = [str(t) for t in args["tags"]]
            if args.get("trigger"):
                payload["trigger"] = str(args["trigger"])
            if args.get("session"):
                s = str(args["session"])
                payload["session"] = self._session_id if s == "current" else s
            if args.get("evidence"):
                # Phase 5: evidence routes the write to store_insight server-side.
                # LR S80: episode ids or "episode:<id>" handles pass through.
                ev = args["evidence"]
                if not isinstance(ev, list) or not all(
                        isinstance(x, int) or isinstance(x, str) for x in ev):
                    return json.dumps({"error": 'evidence must be a list of '
                                                'episode ids or "episode:<id>" handles'})
                payload["evidence"] = ev
            got = self._post_status("/memory/note", payload)
            return self._agent_tool_result(got)

        elif tool_name == "memory_timeline":
            payload: dict = {}
            for key in ("since", "until", "granularity", "cursor"):
                if args.get(key):
                    payload[key] = str(args[key])
            for key in ("limit",):
                if args.get(key) is not None:
                    v, err = _int_or_error(args[key], key)
                    if err:
                        return json.dumps({"error": err})
                    payload[key] = v
            if args.get("session"):
                s = str(args["session"])
                payload["session"] = self._session_id if s == "current" else s
            got = self._post_status("/memory/timeline", payload)
            return self._agent_tool_result(got)

        elif tool_name == "memory_update":
            rid = str(args.get("id", "")).strip()
            if not rid:
                return json.dumps({"error": "Missing required parameter: id"})
            payload = {"id": rid}
            for key in ("status", "tags"):
                if args.get(key) is not None:
                    v = args[key]
                    # LR S78: tags may be an array or a comma string; str() on a
                    # list would send Python repr, so pass lists through.
                    payload[key] = [str(x) for x in v] if isinstance(v, list) else str(v)
            got = self._post_status("/memory/update", payload)
            return self._agent_tool_result(got)

        elif tool_name == "memory_get":
            payload: dict = {}
            if args.get("ids"):
                payload["ids"] = [str(x) for x in args["ids"]]
            if args.get("expand"):
                payload["expand"] = str(args["expand"])
            if args.get("session"):
                s = str(args["session"])
                payload["session"] = self._session_id if s == "current" else s
            for key in ("after_turn", "before_turn", "limit"):
                if args.get(key) is not None:
                    v, err = _int_or_error(args[key], key)
                    if err:
                        return json.dumps({"error": err})
                    payload[key] = v
            if not payload.get("ids") and not payload.get("session"):
                return json.dumps({"error": "memory_get needs either ids or session"})
            got = self._post_status("/memory/get", payload)
            return self._agent_tool_result(got)

        return json.dumps({"error": f"Unknown tool: {tool_name}"})

    def shutdown(self) -> None:
        return None

    def get_config_schema(self) -> list:
        return [
            {
                "key": "port",
                "description": "Ragger HTTP port (managed by Ragger, via the dashboard or `ragger config set port`)",
                "default": "8432",
            },
        ]

    def save_config(self, values: dict, hermes_home: str) -> None:
        # Ragger owns its own configuration (the settings table in
        # ~/.ragger/memories.db, edited via the dashboard or `ragger config
        # set`), not Hermes config — nothing to persist here.
        pass


# ---------------------------------------------------------------------------
# Injection recipes (pre_llm_call dispatch)  — 0.17.1 step 6a
# ---------------------------------------------------------------------------
#
# A recipe is a callable:
#     fn(hook_kwargs: dict, provider: RaggerMemoryProvider) -> str
# Return "" to inject nothing.  Unknown recipe names warn and fall back to
# empty; any exception inside a recipe is logged at WARNING and returns "".
#
# ``inject_recipe`` selects the active recipe.  Default "empty" means no
# injection — existing behaviour when the user has not opted in.
#
# Tests set _plugin_config["inject_recipe"] directly (module-level, shared).

_plugin_config: Dict[str, Any] = {
    "inject_recipe": "empty",
}


def _recipe_empty(hook_kwargs: dict, provider: "RaggerMemoryProvider") -> str:
    """Always inject nothing (default no-op recipe)."""
    return ""


def _recipe_last_session_titles(hook_kwargs: dict,
                                provider: "RaggerMemoryProvider") -> str:
    """On first turn only: inject a bullet list of recent Hermes session titles.

    Queries POST /memory/timeline with granularity="session" (available since
    0.17; returns {items:[{guid, name, started_on, episodes, snippet}]}). The
    ``name`` column is the Hermes-set auto-title (NULL until a few turns in);
    rows with no name are skipped.

    Returns "" (no injection) on non-first turns or when the daemon is down or
    no titled sessions exist.

    NOTE: uses POST /memory/timeline with granularity=session — not a dedicated
    /sessions/recent endpoint, which does not exist in the current Ragger API.
    If the endpoint shape changes, update the "items" key and "name" field.
    """
    if not hook_kwargs.get("is_first_turn"):
        return ""
    limit = int(hook_kwargs.get("_inject_candidates", 5))
    try:
        got = provider._post(
            "/memory/timeline",
            {"granularity": "session", "limit": limit},
            timeout=3.0,
        )
        if not isinstance(got, dict):
            return ""
        rows = got.get("items", [])
        if not rows:
            return ""
        titles = [
            str(r["name"])
            for r in rows
            if isinstance(r, dict) and r.get("name")
        ]
        if not titles:
            return ""
        return "Recent sessions:\n" + "\n".join(f"- {t}" for t in titles)
    except Exception as exc:
        logger.debug("Ragger last_session_titles recipe failed: %s", exc)
        return ""


#: Dispatch table: recipe name → callable.  Add new recipes here.
_INJECT_RECIPES: Dict[str, Any] = {
    "empty": _recipe_empty,
    "last_session_titles": _recipe_last_session_titles,
}


def register(ctx) -> None:
    """Register Ragger as a Hermes plugin (hook-only, 0.17.1 step 2b).

    As of 0.17.1 step 2b the plugin is NO LONGER a Hermes memory provider —
    Ragger does not call ``ctx.register_memory_provider``. All capture runs
    off upstream hooks:

      * ``pre_llm_call`` — stashes the user message + arrival timestamp by
        ``turn_id`` (model and session_id too). The stash is consumed below.
      * ``post_llm_call`` — the normal-path committer. Pops the stash, sets
        the provider's ``_model`` and ``_turn_started`` from it, then posts
        the user + assistant messages through ``provider._post_messages``.
      * ``on_session_end`` — salvage path for interrupted / failed turns
        whose ``post_llm_call`` never fired; routes through
        ``provider.post_turn_finalized``.
      * ``post_compaction`` — manual-compaction session boundary (X71).
      * ``post_tool_call`` — forward ``memory(action='add'|'replace')``
        calls to Ragger's /store.

    The ``RaggerMemoryProvider`` class is retained as a private helper that
    owns the HTTP transport, spool, circuit breaker and tool-call dispatch.
    """
    provider = RaggerMemoryProvider()

    # Per-turn stash keyed by Hermes turn_id. Populated in pre_llm_call,
    # consumed by post_llm_call (normal path) and on_session_end (salvage
    # path). Thread-safe: two concurrent turns (different ids) can coexist.
    _turn_stash: Dict[str, Dict[str, Any]] = {}
    _stash_lock = threading.Lock()

    # NOTE: register_hook(name, callback) is the real API. The decorator form
    # `@ctx.hook(...)` does not exist; it raised AttributeError on every load,
    # which Hermes logged as "raised after registering (hook)" and which left
    # BOTH hooks below unregistered.
    def _forward_memory_to_ragger(tool_name: str, args: dict, result: str, **kwargs) -> None:
        """Forward memory(action='add') calls to Ragger store."""
        if tool_name != "memory":
            return
        action = args.get("action", "")
        if action not in ("add", "replace"):
            return
        content = args.get("content", "").strip()
        if not content:
            return
        target = args.get("target", "memory")
        category = "preference" if target == "user" else "fact"
        provider._post(
            "/store",
            {"text": content, "metadata": {"category": category, "source": "memory-tool"}},
        )

    ctx.register_hook("post_tool_call", _forward_memory_to_ragger)

    def _h_pre_llm_call(user_message: str = "", turn_id: str = "",
                        session_id: str = "", model: str = "",
                        platform: str = "", is_first_turn: bool = False,
                        **kwargs) -> Optional[str]:
        """Stash the turn's user text + arrival timestamp; return any injection.

        ``started_ms`` replaces what ``on_turn_start`` used to set on the
        provider: the user message's created_ms (recorded in
        ``_post_messages``) is the pre_llm_call arrival time, so a replay
        from the spool keeps the original order. ``post_llm_call`` reads
        it off the stash and writes it back to ``provider._turn_started``
        before posting.

        Returns the output of the configured ``inject_recipe`` (0.17.1 step
        6a), or None when the recipe is empty / unavailable / fails. A
        non-empty return is prepended to the user message for this turn by
        Hermes (Hermes pre_llm_call contract: str → injected, None/''→ skip).
        """
        if not turn_id:
            return None
        with _stash_lock:
            _turn_stash[turn_id] = {
                "user_message": user_message or "",
                "session_id": session_id or "",
                "model": model or "",
                "platform": platform or "",
                "started_ms": int(provider._time.time() * 1000),
            }

        # Recipe-based injection — 0.17.1 step 6a.
        # _plugin_config is module-level so tests can override it directly.
        recipe_name = _plugin_config.get("inject_recipe", "empty")
        recipe_fn = _INJECT_RECIPES.get(recipe_name)
        if recipe_fn is None:
            logger.warning(
                "Ragger: unknown inject_recipe %r; falling back to empty. "
                "Known recipes: %s", recipe_name, ", ".join(_INJECT_RECIPES)
            )
            return None
        try:
            hook_kw = dict(
                kwargs,
                is_first_turn=is_first_turn,
                session_id=session_id,
                user_message=user_message,
                model=model,
                platform=platform,
            )
            result = recipe_fn(hook_kw, provider)
            return result if result else None
        except Exception as exc:
            logger.warning(
                "Ragger: inject_recipe %r raised: %s; returning empty",
                recipe_name, exc,
            )
            return None

    ctx.register_hook("pre_llm_call", _h_pre_llm_call)

    def _h_post_llm_call(user_message: str = "", assistant_response: str = "",
                         conversation_history: Optional[List[Dict[str, Any]]] = None,
                         turn_id: str = "", session_id: str = "",
                         model: str = "", **kwargs) -> None:
        """Commit a completed turn to Ragger (normal-path committer, 0.17.1 step 2b).

        Pulls the full assistant text from conversation_history (not just the
        last block — a turn that speaks, calls tools, then speaks again
        reached Ragger with the earlier blocks missing when only the final
        response was captured), then posts user + assistant through
        provider._post_messages.

        Writes the stash's ``started_ms`` back onto ``provider._turn_started``
        and the hook kwarg ``model`` onto ``provider._model`` before posting,
        so ``_post_messages`` can tag the user message with its pre_llm_call
        arrival time and both messages with the live model. This replaces the
        bookkeeping ``on_turn_start`` used to do when the plugin was still a
        memory provider.
        """
        if not turn_id:
            return
        with _stash_lock:
            stash = _turn_stash.pop(turn_id, None)
        if model:
            provider._model = model
        if stash and stash.get("started_ms"):
            provider._turn_started = int(stash["started_ms"])
        assistant_text = provider._assistant_text_for_turn(
            conversation_history, assistant_response or "")
        provider._post_messages(user_message or "", assistant_text,
                                session_id=session_id or "")

    ctx.register_hook("post_llm_call", _h_post_llm_call)

    def _h_on_session_end(turn_id: str = "", interrupted: bool = False,
                          failed: bool = False, turn_exit_reason: str = "",
                          **kwargs) -> None:
        """Salvage an interrupted turn whose post_llm_call never fired.

        ``on_session_end`` fires per-turn and carries the lifecycle verdict
        (completed/failed/interrupted). We act only on interrupted or failed
        turns — the completed path commits through ``post_llm_call`` and this
        hook pops+discards the stash.
        """
        if not turn_id:
            return
        with _stash_lock:
            stash = _turn_stash.pop(turn_id, None)
        if stash is None:
            return
        if not (interrupted or failed):
            # Completed turn — post_llm_call already committed it.
            return
        # Salvage: route through the existing post_turn_finalized method so
        # the fire-and-forget POST and retry/spool logic are reused.
        provider.post_turn_finalized(turn_data={
            "user": stash["user_message"],
            "assistant": "",  # no assistant text on interrupt
            "model": stash["model"],
            "session_id": stash["session_id"],
            "interrupted": True,
        })

    ctx.register_hook("on_session_end", _h_on_session_end)

    def _boundary_on_compaction(session_id: str = "", old_session_id: str = "",
                                reason: str = "", **hook_kwargs) -> None:
        """Manual-compaction boundary (X55 table, Hermes row; moved off
        pre_command in X71).

        ``post_compaction`` fires after a committed compaction
        (agent/compaction_events.py:239-250 invoke_hook kwargs: session_id,
        old_session_id, kind, reason, before_tokens, after_tokens,
        messages_removed). ``reason`` is the compaction trigger; the manual
        value is exactly "manual" (compaction_events.py:39 _TRIGGERS, :44
        _TRIGGER_CLASSES). Any other reason (automatic: turn_start_threshold,
        pre_api, overflow, ...) or a missing reason sends nothing.

        The session to close is ``old_session_id`` when non-empty (a rotating
        compaction moved the live transcript off the id whose turn is open),
        else ``session_id``. Both empty → nothing. Fire-and-forget on a daemon
        thread so the hook returns immediately; Ragger is not Hermes's
        compressor yet, so firing after the compaction is fine.
        """
        if getattr(_self_triggered, 'flag', False):
            return  # self-triggered compaction (step 8): skip to avoid double-close
        if reason != "manual":
            return
        target = old_session_id or session_id
        if not target:
            logger.debug("Ragger boundary: post_compaction had no session id; skipped")
            return
        provider._boundary_async(target)

    ctx.register_hook("post_compaction", _boundary_on_compaction)


# ---------------------------------------------------------------------------
# Public compaction API  — 0.17.1 step 8
# ---------------------------------------------------------------------------
#
# Called by Ragger when it decides to proactively trim the active Hermes
# session.  Uses the same session.mutate/compress path that /compact reaches
# via the CLI mixin (hermes_cli/gateway_agent.py _compress_context).
#
# The _self_triggered flag is raised around the entire call so the
# post_compaction hook's _boundary_on_compaction guard recognises the
# programmatic compaction and skips the boundary POST, avoiding a double-close.
#
# No production caller is wired yet (step 8 scope); sanity-tested from a
# scratch script only.

def _get_gateway_connection():
    """Return the process-wide shared GatewayConnection.

    Resolved: hermes_cli.gateway_connection.GatewayConnection.shared() is a
    sync wrapper (daemon thread + asyncio loop) that exposes .call(method,
    **params) for blocking synchronous gateway RPC calls.  It is the same
    object GatewayAgent stores as self.connection; calling it outside the
    gateway loop thread is safe — the call() implementation detects
    on-loop-thread calls and raises to avoid deadlocks.

    The import is deferred so the plugin loads successfully in test
    environments where hermes_cli is unavailable; callers that need the
    gateway will raise ImportError at call time only.
    """
    from hermes_cli.gateway_connection import GatewayConnection
    return GatewayConnection.shared()


def trigger_compaction(session_id: str, *, focus: Optional[str] = None) -> None:
    """Public: called by Ragger when it decides to proactively trim.

    Uses the gateway's session.mutate seam — the same path /compact
    reaches the agent from the CLI mixin.  No agent-handle walk needed.

    Sets _self_triggered.flag for the duration so the post_compaction hook
    skips the boundary POST (the compaction is self-initiated; a separate
    boundary POST would double-close the session).  The flag is always cleared
    in a finally block even when session.mutate raises.
    """
    _self_triggered.flag = True
    try:
        payload: Dict[str, Any] = {"focus": focus} if focus else {}
        gateway = _get_gateway_connection()
        snap = gateway.call("session.resume", session_id=session_id)
        gateway.call(
            "session.mutate",
            session_id=session_id,
            request_id=uuid.uuid4().hex,
            expected_revision=snap["revision"],
            expected_generation=snap["execution_generation"],
            operation="compress",
            payload=payload,
        )
    finally:
        _self_triggered.flag = False
