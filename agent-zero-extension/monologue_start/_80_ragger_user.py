"""_80_ragger_user.py — capture the user message to Ragger (X62).

Installed by scripts/install-agent-zero.sh into
<agent-zero-root>/usr/extensions/python/monologue_start/.

On `monologue_start` (fired in agent.py: `call_extensions_async(
"monologue_start", self, loop_data=self.loop_data)`) this extension POSTs
the turn's user message (`loop_data.user_message`) to the Ragger daemon as
one `/message` with role=user. Fire-and-forget on the shared background
event-loop thread (`DeferredTask(THREAD_BACKGROUND)`), exactly like the
built-in memory extensions under plugins/_memory/extensions/python/.

Only the root agent is captured: subagent monologues fire the same
extension point, so everything with `agent.number != 0` is skipped.

Transport (Agent Zero usually runs inside Docker, where the Ragger Unix
socket cannot reach): `RAGGER_URL` env, default
http://host.docker.internal:8432; token from `RAGGER_TOKEN` or a mounted
token file (`RAGGER_TOKEN_FILE`, else ~/.ragger/token). No Unix socket.

Never breaks the host: every failure is caught and logged at debug level,
nothing is ever raised into Agent Zero, and nothing is printed.
"""

import asyncio
import json
import logging
import os
import time
import urllib.request

from helpers.extension import Extension
from helpers.defer import DeferredTask, THREAD_BACKGROUND

log = logging.getLogger("ragger.capture")

AGENT_NAME = "agent-zero"
DEFAULT_URL = "http://host.docker.internal:8432"
TIMEOUT_S = 4  # rule 4: capture never waits longer than 4 s


def _ragger_url():
    return (os.environ.get("RAGGER_URL") or "").strip() or DEFAULT_URL


def _ragger_token():
    token = (os.environ.get("RAGGER_TOKEN") or "").strip()
    if token:
        return token
    path = (os.environ.get("RAGGER_TOKEN_FILE") or "").strip()
    if not path:
        path = os.path.join(os.path.expanduser("~"), ".ragger", "token")
    try:
        with open(path, "r", encoding="utf-8") as f:
            return f.read().strip()
    except Exception:
        return ""


def _content_to_text(content):
    # MessageContent is str | list | dict (helpers/history.py). Keep plain
    # text only — raw message dicts and tool blocks are never captured.
    if content is None:
        return ""
    if isinstance(content, str):
        return content
    if isinstance(content, dict):
        if content.get("type") == "text":
            return str(content.get("text") or "")
        # dict-shaped user message, same pattern as
        # extensions/python/message_loop_prompts_after/_63_recall_relevant_skills.py
        inner = content.get("user_message")
        if inner is not None:
            return _content_to_text(inner)
        return ""
    if isinstance(content, (list, tuple)):
        return "\n".join(t for t in (_content_to_text(c) for c in content) if t)
    return ""


def _message_text(msg):
    if msg is None:
        return ""
    return _content_to_text(getattr(msg, "content", None)).strip()


def _session_id(agent):
    # Same id the session has always had: AgentContext.id (agent.py).
    return str(getattr(getattr(agent, "context", None), "id", "") or "")


def _session_name(agent):
    return str(getattr(getattr(agent, "context", None), "name", "") or "").strip()


def _post_blocking(payload):
    req = urllib.request.Request(
        _ragger_url().rstrip("/") + "/message",
        data=json.dumps(payload).encode("utf-8"),
        headers={"Content-Type": "application/json"},
        method="POST",
    )
    token = _ragger_token()
    if token:
        req.add_header("Authorization", "Bearer " + token)
    with urllib.request.urlopen(req, timeout=TIMEOUT_S) as resp:
        resp.read()


class RaggerCaptureUser(Extension):
    """POST the user message of every root-agent monologue to Ragger."""

    def execute(self, loop_data=None, **kwargs):
        try:
            agent = self.agent
            if agent is None:
                return
            if getattr(agent, "number", None) != 0:
                return  # subagents fire this extension point too

            user_message = getattr(loop_data, "user_message", None)
            text = _message_text(user_message)
            if not text:
                return  # empty text is never sent

            payload = {
                "role": "user",
                "text": text,
                "session_guid": _session_id(agent),
                "agent": AGENT_NAME,
                "created_ms": int(time.time() * 1000),
            }
            source_id = getattr(user_message, "id", None)
            if source_id:
                payload["source_id"] = str(source_id)
            name = _session_name(agent)
            if name:
                payload["session_name"] = name
                payload["name_source"] = "agent_zero_name"

            # off-thread, like the built-in memory extensions
            task = DeferredTask(thread_name=THREAD_BACKGROUND)
            task.start_task(self._send, payload)
        except Exception:  # never break the host
            log.debug("ragger user capture failed", exc_info=True)

    async def _send(self, payload):
        try:
            await asyncio.to_thread(_post_blocking, payload)
        except Exception:  # daemon down / network — swallow, debug only
            log.debug("ragger POST /message (user) failed", exc_info=True)
