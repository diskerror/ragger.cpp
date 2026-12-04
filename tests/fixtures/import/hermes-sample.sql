-- X72 test fixture: a tiny fake Hermes state.db.
-- Synthetic data only (rule 2: never a copy of a real transcript).
-- The test applies this SQL to a scratch SQLite file, then imports the
-- scratch file with parse_hermes() opened read-only
-- (file:...?mode=ro&immutable=1).

CREATE TABLE sessions (
    id          TEXT PRIMARY KEY,
    source      TEXT,
    started_at  REAL,
    ended_at    REAL,
    model       TEXT,
    user_id     TEXT,
    session_key TEXT,
    chat_id     TEXT,
    chat_type   TEXT,
    title       TEXT
);

CREATE TABLE messages (
    id                   INTEGER PRIMARY KEY,
    session_id           TEXT,
    role                 TEXT,
    content              TEXT,
    tool_calls           TEXT,
    tool_name            TEXT,
    timestamp            REAL,
    token_count          INT,
    active               INT DEFAULT 1,
    compacted            INT DEFAULT 0,
    _compressed_summary  INT DEFAULT 0,
    message_uid          TEXT,
    platform_message_id  TEXT,
    archived             INT DEFAULT 0,
    hidden               INT DEFAULT 0
);

-- Two-turn `cli` session (model set) and two-turn `telegram` session.
INSERT INTO sessions (id, source, started_at, ended_at, model, title) VALUES
    ('x72-sess-cli', 'cli', 1771634546.0, 1771634800.0, 'claude-test-model', 'CLI session'),
    ('x72-sess-tg',  'telegram', 1771720946.0, 1771721000.0, 'gemini-test-model', 'Telegram session');

-- x72-sess-cli: two real turns (ids 1-4).
INSERT INTO messages (id, session_id, role, content, timestamp, message_uid) VALUES
    (1, 'x72-sess-cli', 'user',      'Hermes cli prompt one',   1771634546.5, 'abc'),
    (2, 'x72-sess-cli', 'assistant', 'Hermes cli reply one',    1771634600.5, NULL),
    (3, 'x72-sess-cli', 'user',      'Hermes cli prompt two',   1771634700.5, NULL),
    (4, 'x72-sess-cli', 'assistant', 'Hermes cli reply two',    1771634800.5, NULL);

-- x72-sess-cli: the three rows the reader must filter out.
INSERT INTO messages (id, session_id, role, content, timestamp, message_uid, tool_name) VALUES
    (5, 'x72-sess-cli', 'tool', 'tool output that must not appear', 1771634601.5, NULL, 'terminal');
INSERT INTO messages (id, session_id, role, content, timestamp, message_uid, tool_calls) VALUES
    (6, 'x72-sess-cli', 'assistant', NULL, 1771634602.5, NULL, '[{"name":"terminal"}]');
INSERT INTO messages (id, session_id, role, content, timestamp, message_uid, _compressed_summary) VALUES
    (7, 'x72-sess-cli', 'assistant', 'synthetic compressed summary', 1771634603.5, NULL, 1);

-- x72-sess-tg: two real turns; the second user row is archived+hidden and
-- must still import (Reid: import Hermes messages liberally).
INSERT INTO messages (id, session_id, role, content, timestamp, message_uid, archived, hidden) VALUES
    (8,  'x72-sess-tg', 'user',      'Telegram prompt one', 1771720946.5, NULL, 0, 0),
    (9,  'x72-sess-tg', 'assistant', 'Telegram reply one',  1771720960.5, NULL, 0, 0),
    (10, 'x72-sess-tg', 'user',      'Telegram prompt two', 1771720980.5, NULL, 1, 1),
    (11, 'x72-sess-tg', 'assistant', 'Telegram reply two',  1771721000.5, NULL, 0, 0);
