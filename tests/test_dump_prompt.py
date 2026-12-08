#!/usr/bin/env python3
"""Phase 5a: `belya --dump-prompt` renders the exact request the agent would
send for a recorded turn, with no model call and no DB write.

Contract under test:
  * stdout is exactly one JSON object (the POST body), exit 0
  * the recorded turn is reproduced (history truncates at --dump-turn N)
  * the session DB is opened read-only: bytes unchanged, no WAL/shm created
  * no belya_memory.sqlite is created in the working directory
  * unknown session / missing turn -> exit 2, nothing on stdout
"""
import hashlib
import json
import os
import sqlite3
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN = os.environ.get("BELYA_BIN", os.path.join(ROOT, "build", "belya"))
FAILS = []


def check(name, cond, detail=""):
    if cond:
        print(f"PASS {name}")
    else:
        print(f"FAIL {name} {detail}")
        FAILS.append(name)


def make_db(path):
    con = sqlite3.connect(path)
    con.executescript(
        """
        CREATE TABLE session_messages (id INTEGER PRIMARY KEY AUTOINCREMENT,
          session_id TEXT, idx INTEGER, role TEXT, content TEXT,
          tool_call_id TEXT, tool_calls_json TEXT,
          created_at DATETIME DEFAULT CURRENT_TIMESTAMP);
        CREATE TABLE session_messages_archived (id INTEGER PRIMARY KEY AUTOINCREMENT,
          session_id TEXT, turn_idx INTEGER, role TEXT, content TEXT,
          tool_calls_json TEXT, archived_at DATETIME DEFAULT CURRENT_TIMESTAMP);
        """
    )
    system = ("Role & Objective:\nAct as Belya.\n\n=== Channel Contract (Telegram) ===\n"
              "You are replying to a person in a phone chat.\n")
    rows = [
        ("telegram_active", 0, "system", system, None, None),
        ("telegram_active", 1, "user", "first turn", None, None),
        ("telegram_active", 2, "assistant", "first answer", None,
         '[{"id":"c1","name":"bash","arguments":"{\\"command\\":\\"ls\\"}"}]'),
        ("telegram_active", 3, "tool", "file a", "c1", None),
        ("telegram_active", 4, "user", "second turn", None, None),
        ("telegram_active", 5, "assistant", "second answer", None, None),
        ("cli_session", 0, "system", "Role & Objective:\nAct as Belya.\n", None, None),
        ("cli_session", 1, "user", "cli turn", None, None),
    ]
    con.executemany(
        "INSERT INTO session_messages (session_id, idx, role, content, tool_call_id, tool_calls_json)"
        " VALUES (?,?,?,?,?,?)", rows)
    con.commit()
    con.close()


def sha(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def run(args, cwd):
    env = dict(os.environ)
    for k in ("MODEL_ENDPOINT", "MODEL_API_KEY", "MODEL_NAME",
              "GATEWAY_PREFLIGHT_PROBE", "TELEGRAM_BOT_TOKEN"):
        env.pop(k, None)
    return subprocess.run([BIN] + args, cwd=cwd, env=env,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=120)


def main():
    if not os.path.isfile(BIN):
        print(f"missing binary: {BIN}")
        return 1
    tmp = tempfile.mkdtemp(prefix="dump-prompt-")
    db = os.path.join(tmp, "sessions.sqlite")
    make_db(db)
    before = sha(db)
    sidecars_before = sorted(f for f in os.listdir(tmp) if f.startswith("sessions.sqlite"))

    # The suite may already have created an agent DB in the tree (make verify
    # runs model-calling targets before this one). The invariant is that the
    # dump neither creates it nor modifies an existing one.
    cwd_db = os.path.join(ROOT, "belya_memory.sqlite")
    cwd_db_before = sha(cwd_db) if os.path.exists(cwd_db) else None

    # 1. full session
    r = run(["--dump-prompt", "telegram_active", "--dump-db", db], ROOT)
    check("exit 0", r.returncode == 0, r.stderr.decode()[-500:])
    try:
        body = json.loads(r.stdout)
    except Exception as exc:                              # noqa: BLE001
        print("stdout was not JSON:", r.stdout[:300])
        return 1
    check("payload has model", bool(body.get("model")))
    msgs = body.get("messages") or []
    check("system prompt is the telegram contract",
          msgs and msgs[0]["role"] == "system" and "Channel Contract (Telegram)" in msgs[0]["content"])
    # request ends with the ephemeral self-telemetry system message; the last
    # conversational row is what proves the history was replayed in order.
    convo = [m for m in msgs if m["role"] != "system"]
    check("history ends on the last turn", convo[-1]["role"] == "assistant"
          and convo[-1]["content"] == "second answer")
    check("tool result and tool_call survive the round trip",
          any(m.get("role") == "tool" and m.get("tool_call_id") == "c1" for m in msgs)
          and any(m.get("tool_calls") for m in msgs))
    check("tools schema included", isinstance(body.get("tools"), list) and len(body["tools"]) > 5)

    # 2. read-only guarantee
    after = sha(db)
    sidecars_after = sorted(f for f in os.listdir(tmp) if f.startswith("sessions.sqlite"))
    check("session DB bytes unchanged", before == after)
    check("no WAL/shm sidecars created", sidecars_before == sidecars_after,
          f"{sidecars_before} -> {sidecars_after}")
    cwd_db_after = sha(cwd_db) if os.path.exists(cwd_db) else None
    check("cwd agent DB neither created nor modified", cwd_db_before == cwd_db_after,
          f"{cwd_db_before} -> {cwd_db_after}")

    # 3. turn truncation
    r = run(["--dump-prompt", "telegram_active", "--dump-turn", "1", "--dump-db", db], ROOT)
    check("turn 1 exit 0", r.returncode == 0, r.stderr.decode()[-300:])
    body1 = json.loads(r.stdout)
    msgs1 = body1["messages"]
    texts = [m.get("content") for m in msgs1]
    convo1 = [m for m in msgs1 if m["role"] != "system"]
    check("turn 1 stops at the first user turn",
          convo1[-1]["role"] == "user" and convo1[-1]["content"] == "first turn")
    check("turn 1 excludes later turns", "second turn" not in texts and "first answer" not in texts)

    # 4. deterministic across runs (volatile telemetry frozen)
    r1 = run(["--dump-prompt", "telegram_active", "--dump-db", db], ROOT)
    r2 = run(["--dump-prompt", "telegram_active", "--dump-db", db], ROOT)
    check("dump is byte-identical across runs", r1.stdout == r2.stdout)

    # 5. CLI session gets the CLI prompt (not the telegram contract)
    r = run(["--dump-prompt", "cli_session", "--dump-db", db], ROOT)
    cli = json.loads(r.stdout)
    check("cli system prompt has no telegram contract",
          "Channel Contract (Telegram)" not in cli["messages"][0]["content"])

    # 6. JSON turn file
    turn_file = os.path.join(tmp, "turns.json")
    with open(turn_file, "w") as f:
        json.dump([
            {"role": "system", "content": "Role & Objective:\nAct as Belya.\n"},
            {"role": "user", "content": "file turn one"},
            {"role": "assistant", "content": "ack"},
            {"role": "user", "content": "file turn two"},
        ], f)
    r = run(["--dump-prompt", turn_file], ROOT)
    check("turn-file exit 0", r.returncode == 0, r.stderr.decode()[-300:])
    tf = [m for m in json.loads(r.stdout)["messages"] if m["role"] != "system"]
    check("turn-file history loaded", tf[-1]["content"] == "file turn two")
    r = run(["--dump-prompt", turn_file, "--dump-turn", "1"], ROOT)
    tf1 = [m for m in json.loads(r.stdout)["messages"] if m["role"] != "system"]
    check("turn-file truncation", tf1[-1]["content"] == "file turn one")

    # 7. missing session is an error, not an empty prompt
    r = run(["--dump-prompt", "no_such_session", "--dump-db", db], ROOT)
    check("missing session exits 2", r.returncode == 2, f"rc={r.returncode}")
    check("missing session prints nothing on stdout", r.stdout.strip() == b"")

    print("\n%d failure(s)" % len(FAILS))
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())
