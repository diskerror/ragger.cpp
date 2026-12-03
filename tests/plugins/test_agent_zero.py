#!/usr/bin/env python3
"""test_agent_zero.py — X62: Agent Zero user extensions + installer.

Runs entirely in temp dirs (HOME is pointed at one, so the token-file
fallback never reads the real ~/.ragger) with tests/plugins/fake_ragger.py
as the daemon. The live HOME and the live daemon are never touched.

Checks:
  * both extension files import under stub helpers.extension / helpers.defer
    objects (no Agent Zero install needed);
  * agent.number == 0 → monologue_start + monologue_end produce exactly
    2 POSTs to /message: role/text/session_guid/agent=agent-zero/
    created_ms/source_id/session_name all correct;
  * agent.number == 1 → 0 new POSTs;
  * empty user text / empty last_response → 0 new POSTs;
  * fake down → execute() raises nothing;
  * installer into a temp tree with usr/: twice-idempotent (one copy of each
    file, foreign file in the same dir intact), uninstall removes exactly
    its two files, and a tree without usr/ is refused.
"""

import asyncio
import glob
import importlib.util
import json
import os
import socket
import subprocess
import sys
import tempfile
import time
import types

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
EXT_DIR = os.path.join(REPO, "agent-zero-extension")
INSTALLER = os.path.join(REPO, "scripts", "install-agent-zero.sh")
FAKE = os.path.join(REPO, "tests", "plugins", "fake_ragger.py")

WORK = tempfile.mkdtemp()

# Keep the token-file fallback away from the real ~/.ragger, and never let a
# real RAGGER_* env var leak into the extensions under test.
os.environ["HOME"] = WORK
for var in ("RAGGER_URL", "RAGGER_TOKEN", "RAGGER_TOKEN_FILE"):
    os.environ.pop(var, None)

FAKE_PID = None


def fail(msg):
    print(f"FAIL: {msg}", file=sys.stderr)
    cleanup()
    sys.exit(1)


def cleanup():
    global FAKE_PID
    if FAKE_PID:
        try:
            os.kill(FAKE_PID, 15)
        except OSError:
            pass
        FAKE_PID = None
    subprocess.run(["rm", "-rf", WORK], check=False)


# --- stub helpers.extension / helpers.defer ---------------------------------
class Extension:
    def __init__(self, agent=None, **kwargs):
        self.agent = agent
        self.kwargs = kwargs


class DeferredTask:
    """Test stand-in: runs the coroutine inline so POSTs are deterministic."""

    def __init__(self, thread_name="Background"):
        self.thread_name = thread_name

    def start_task(self, func, *args, **kwargs):
        asyncio.run(func(*args, **kwargs))
        return self


_helpers = types.ModuleType("helpers")
_ext_mod = types.ModuleType("helpers.extension")
_ext_mod.Extension = Extension
_defer_mod = types.ModuleType("helpers.defer")
_defer_mod.DeferredTask = DeferredTask
_defer_mod.THREAD_BACKGROUND = "Background"
_helpers.extension = _ext_mod
_helpers.defer = _defer_mod
sys.modules["helpers"] = _helpers
sys.modules["helpers.extension"] = _ext_mod
sys.modules["helpers.defer"] = _defer_mod


def load_ext(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


user_mod = load_ext(os.path.join(EXT_DIR, "monologue_start", "_80_ragger_user.py"),
                    "ragger_az_user")
asst_mod = load_ext(os.path.join(EXT_DIR, "monologue_end", "_80_ragger_assistant.py"),
                    "ragger_az_assistant")


# --- stub agent / loop_data --------------------------------------------------
class Ctx:
    def __init__(self, cid="sess-az-1", name="My chat"):
        self.id = cid
        self.name = name


class Agent:
    def __init__(self, number=0):
        self.number = number
        self.context = Ctx()


class Msg:
    def __init__(self, content, mid="msg-az-1"):
        self.content = content
        self.id = mid


class LoopData:
    def __init__(self, user_message=None, last_response=""):
        self.user_message = user_message
        self.last_response = last_response


# --- fake ragger ---------------------------------------------------------------
LOG = os.path.join(WORK, "requests.jsonl")


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def start_fake(port, *extra):
    global FAKE_PID
    proc = subprocess.Popen([sys.executable, FAKE, str(port), LOG, *extra])
    FAKE_PID = proc.pid
    for _ in range(100):
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.5):
                return port
        except OSError:
            time.sleep(0.05)
    fail("fake_ragger.py did not start")


def posts():
    if not os.path.exists(LOG):
        return []
    with open(LOG, encoding="utf-8") as f:
        return [json.loads(line) for line in f if line.strip()]


def wait_posts(want):
    for _ in range(100):
        if len([p for p in posts() if p["method"] == "POST"]) >= want:
            return
        time.sleep(0.05)
    fail(f"expected >= {want} POSTs, got {len([p for p in posts() if p['method'] == 'POST'])}")


# --- 1. number 0 → 2 POSTs, correct fields -----------------------------------
port = start_fake(free_port())
os.environ["RAGGER_URL"] = f"http://127.0.0.1:{port}"
os.environ["RAGGER_TOKEN"] = "test-token"

agent0 = Agent(number=0)
ld = LoopData(user_message=Msg("hello ragger", mid="msg-az-1"),
              last_response="hi back")

user_mod.RaggerCaptureUser(agent=agent0).execute(loop_data=ld)
asst_mod.RaggerCaptureAssistant(agent=agent0).execute(loop_data=ld)
wait_posts(2)

all_posts = [p for p in posts() if p["method"] == "POST"]
if len(all_posts) != 2:
    fail(f"expected exactly 2 POSTs for number 0, got {len(all_posts)}")
u, a = json.loads(all_posts[0]["body"]), json.loads(all_posts[1]["body"])
if all_posts[0]["path"] != "/message" or all_posts[1]["path"] != "/message":
    fail(f"both POSTs must go to /message, got {all_posts[0]['path']}, {all_posts[1]['path']}")
if u.get("role") != "user" or u.get("text") != "hello ragger":
    fail(f"user message wrong: {u}")
if a.get("role") != "assistant" or a.get("text") != "hi back":
    fail(f"assistant message wrong: {a}")
if u.get("session_guid") != "sess-az-1" or a.get("session_guid") != "sess-az-1":
    fail(f"session_guid must be agent.context.id: {u.get('session_guid')}, {a.get('session_guid')}")
if u.get("agent") != "agent-zero" or a.get("agent") != "agent-zero":
    fail(f"agent must be agent-zero: {u.get('agent')}, {a.get('agent')}")
if not isinstance(u.get("created_ms"), int) or not isinstance(a.get("created_ms"), int):
    fail(f"created_ms must be an int: {u.get('created_ms')}, {a.get('created_ms')}")
if u.get("source_id") != "msg-az-1":
    fail(f"user source_id must be the host message id: {u.get('source_id')}")
if "source_id" in a:
    fail(f"assistant message must not carry source_id: {a}")
if u.get("session_name") != "My chat" or a.get("session_name") != "My chat":
    fail(f"session_name from context.name: {u.get('session_name')}, {a.get('session_name')}")

# --- 2. number 1 → 0 new POSTs -------------------------------------------------
n_before = len(posts())
agent1 = Agent(number=1)
user_mod.RaggerCaptureUser(agent=agent1).execute(loop_data=ld)
asst_mod.RaggerCaptureAssistant(agent=agent1).execute(loop_data=ld)
time.sleep(0.5)
if len(posts()) != n_before:
    fail("subagent (number 1) must POST nothing")

# --- 3. empty text → 0 new POSTs -----------------------------------------------
n_before = len(posts())
user_mod.RaggerCaptureUser(agent=agent0).execute(loop_data=LoopData(user_message=None))
user_mod.RaggerCaptureUser(agent=agent0).execute(loop_data=LoopData(user_message=Msg("   ")))
asst_mod.RaggerCaptureAssistant(agent=agent0).execute(loop_data=LoopData(last_response=""))
time.sleep(0.5)
if len(posts()) != n_before:
    fail("empty-text messages must POST nothing")

# --- 4. fake down → no exception escapes ----------------------------------------
os.kill(FAKE_PID, 15)
os.waitpid(FAKE_PID, 0)
FAKE_PID = None
os.environ["RAGGER_URL"] = f"http://127.0.0.1:{free_port()}"  # nothing listens
user_mod.RaggerCaptureUser(agent=agent0).execute(loop_data=ld)
asst_mod.RaggerCaptureAssistant(agent=agent0).execute(loop_data=ld)

# --- 5. installer: temp tree with usr/, twice-idempotent, uninstall clean --------
az_root = os.path.join(WORK, "azroot")
dst_start = os.path.join(az_root, "usr", "extensions", "python", "monologue_start")
dst_end = os.path.join(az_root, "usr", "extensions", "python", "monologue_end")
os.makedirs(dst_start)
foreign = os.path.join(dst_start, "_99_foreign.py")
with open(foreign, "w") as f:
    f.write("# foreign user extension\n")

r = subprocess.run(["bash", INSTALLER, az_root], capture_output=True, text=True)
if r.returncode != 0:
    fail(f"installer run 1 failed: {r.stderr}")
r = subprocess.run(["bash", INSTALLER, az_root], capture_output=True, text=True)
if r.returncode != 0:
    fail(f"installer run 2 failed: {r.stderr}")

f_start = os.path.join(dst_start, "_80_ragger_user.py")
f_end = os.path.join(dst_end, "_80_ragger_assistant.py")
for f in (f_start, f_end):
    if not os.path.isfile(f):
        fail(f"installer must create {f}")
baks = glob.glob(dst_start + "/_80_ragger_user.py.bak-*")
if baks:
    fail(f"identical re-install must not create backups: {baks}")
if not os.path.isfile(foreign):
    fail("foreign extension file in the same dir must survive install")

# modified file → dated backup before overwrite
with open(f_start, "w") as f:
    f.write("# stale version\n")
r = subprocess.run(["bash", INSTALLER, az_root], capture_output=True, text=True)
if r.returncode != 0:
    fail(f"installer run 3 failed: {r.stderr}")
if not glob.glob(dst_start + "/_80_ragger_user.py.bak-*"):
    fail("overwriting a differing file must leave a dated backup")
with open(f_start) as f:
    if "RaggerCaptureUser" not in f.read():
        fail("re-install must refresh the extension file")

r = subprocess.run(["bash", INSTALLER, az_root, "--uninstall"], capture_output=True, text=True)
if r.returncode != 0:
    fail(f"uninstall failed: {r.stderr}")
if os.path.exists(f_start) or os.path.exists(f_end):
    fail("uninstall must remove exactly the two Ragger extension files")
if not os.path.isfile(foreign):
    fail("uninstall must leave foreign files alone")

# --- 6. installer refuses a tree without usr/ -----------------------------------
bad_root = os.path.join(WORK, "not-agent-zero")
os.makedirs(bad_root)
r = subprocess.run(["bash", INSTALLER, bad_root], capture_output=True, text=True)
if r.returncode == 0:
    fail("installer must refuse a root without usr/")

cleanup()
print("OK")
