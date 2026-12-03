"""_80_ragger_assistant.py — capture the final assistant response to Ragger (X62).

Installed by scripts/install-agent-zero.sh into
<agent-zero-root>/usr/extensions/python/monologue_end/.

On `monologue_end` (fired in agent.py: `call_extensions_async(
"monologue_end", self, loop_data=self.loop_data)`) this extension POSTs the
turn's final assistant response to the Ragger daemon as one `/message` with
role=assistant. The response text is `loop_data.last_response` — the field
agent.py maintains for the latest AI response (`hist_add_ai_response` sets
`self.loop_data.last_response = ...`; it is initialised in LoopData.__init__
and read the same way by extensions/python/message_loop_result/
_30_repeat_response.py). Fire-and-forget on the shared background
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


class RaggerCaptureAssistant(Extension):
    """POST the final assistant response of every root-agent monologue."""

    def execute(self, loop_data=None, **kwargs):
        try:
            agent = self.agent
            if agent is None:
                return
            if getattr(agent, "number", None) != 0:
                return  # subagents fire this extension point too

            text = getattr(loop_data, "last_response", "")
            text = text.strip() if isinstance(text, str) else ""
            if not text:
                return  # empty text is never sent

            payload = {
                "role": "assistant",
                "text": text,
                "session_guid": _session_id(agent),
                "agent": AGENT_NAME,
                "created_ms": int(time.time() * 1000),
            }
            name = _session_name(agent)
            if name:
                payload["session_name"] = name
                payload["name_source"] = "agent_zero_name"

            # off-thread, like the built-in memory extensions
            task = DeferredTask(thread_name=THREAD_BACKGROUND)
            task.start_task(self._send, payload)
        except Exception:  # never break the host
            log.debug("ragger assistant capture failed", exc_info=True)

    async def _send(self, payload):
        try:
            await asyncio.to_thread(_post_blocking, payload)
        except Exception:  # daemon down / network — swallow, debug only
            log.debug("ragger POST /message (assistant) failed", exc_info=True)
