"""Ragger context engine — Stage 1 probe.

Proves Hermes discovers and selects this engine, delivers the session id at
session start, and keeps one engine instance per session. Stage 1 compacts
nothing, calls no daemon, and never changes a message list.

The host imports ``ContextEngine`` before loading an engine module, so it is
imported directly here (never vendored or stubbed).
"""

import logging

from agent.context_engine import ContextEngine

logger = logging.getLogger(__name__)


class RaggerContextEngine(ContextEngine):
    """Stage 1 probe engine: observes the lifecycle, changes nothing."""

    def __init__(self):
        self.session_id = ""
        self.last_prompt_tokens = 0
        self.last_completion_tokens = 0
        self.last_total_tokens = 0
        self.threshold_tokens = 0
        self.context_length = 0
        self.compression_count = 0

    @property
    def name(self) -> str:
        return "ragger_context"

    def update_from_response(self, usage: dict) -> None:
        """Track the three token counts; missing keys keep the previous value,
        non-integer values are ignored (never raises)."""
        for key, attr in (("prompt_tokens", "last_prompt_tokens"),
                          ("completion_tokens", "last_completion_tokens"),
                          ("total_tokens", "last_total_tokens")):
            if key in usage and isinstance(usage[key], int):
                setattr(self, attr, usage[key])

    def should_compress(self, prompt_tokens: int | None = None) -> bool:
        # Stage 1 probe: never compress. Stage 2 replaces this with the real
        # threshold logic.
        return False

    def compress(self, messages, current_tokens=None, focus_topic=None,
                 force=False, memory_context="") -> list:
        # Stage 1 probe: return the messages untouched — nothing is compacted.
        logger.info("ragger_context compress() called (Stage 1 probe, no-op): "
                    "session_id=%s messages=%d", self.session_id, len(messages))
        return messages

    def on_session_start(self, session_id: str, **kwargs) -> None:
        self.session_id = session_id
        logger.info("ragger_context on_session_start: session_id=%s kwargs_keys=%s",
                    session_id, sorted(kwargs))


def register(ctx) -> None:
    """Construct a NEW engine per call — a shared instance would let the last
    session's on_session_start overwrite every other session's id."""
    ctx.register_context_engine(RaggerContextEngine())
