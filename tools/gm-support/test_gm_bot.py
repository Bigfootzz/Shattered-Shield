#!/usr/bin/env python3
"""Mock proof: ticket -> source answer / escalation / assist / digest."""
import json, os, socket, subprocess, sys, tempfile, time, urllib.request

tmp = tempfile.mkdtemp()
env = dict(os.environ, GM_DB=os.path.join(tmp, "gm.db"),
           GM_GAME_DIR=os.path.join(os.path.dirname(__file__), "..", ".."),
           GM_SHARED_SECRET="test-secret", GM_UDP_PORT="17199",
           GM_HTTP_PORT="17198", GM_LOG_UNITS="", GM_WIKI_PAGES="")
proc = subprocess.Popen([sys.executable, os.path.join(os.path.dirname(__file__), "gm_bot.py")],
                        env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
try:
    time.sleep(2)
    health = json.load(urllib.request.urlopen("http://127.0.0.1:17198/health", timeout=5))
    assert health["status"] == "ok" and health["mock"], health
    s = socket.create_connection(("127.0.0.1", 17199), timeout=5)
    f = s.makefile("r")
    seq = [0]
    def ticket(kind, text, char="Test1", msgid=None, tid=0):
        seq[0] += 1
        s.sendall((json.dumps({"type": "gm_ticket", "server": "world",
            "msgid": msgid or f"test-{seq[0]}",
            "secret": "test-secret", "account": "ed", "character": char,
            "kind": kind, "ticket": tid, "text": text,
            "snapshot": {"level": 10, "class": "ranger", "map": "rpg_01"}}) + "\n").encode())
        lines = []
        s.settimeout(5)
        while True:
            line = f.readline()
            assert line, "no reply"
            assert '"secret": "' not in line, line  # compact bridge JSON
            obj = json.loads(line); lines.append(obj)
            if obj.get("type") == "gm_reply":
                assert any(o.get("type") == "gm_ack" for o in lines), lines
                return lines
    r = ticket("question", "Hello")
    assert "Tell me what you need" in r[-1]["text"], r
    # duplicate msgid resend: ack only, no second ticket/reply
    s.sendall((json.dumps({"type": "gm_ticket", "server": "world", "msgid": "test-1",
        "secret": "test-secret", "account": "ed", "character": "Test1",
        "kind": "question", "ticket": 0, "text": "Hello", "snapshot": {}}) + "\n").encode())
    dup = json.loads(f.readline()); assert dup.get("type") == "gm_ack", dup
    # Follow-up on the open ticket is answered, not deduped/escalated
    # (Ed Dec 12: "How do I earn Embers?" was passed to Ed).
    hello_tid = r[-1]["ticket"]
    r = ticket("question", "How do I earn Embers?", tid=hello_tid)
    assert "10 Embers" in r[-1]["text"] and "100 Embers" in r[-1]["text"], r
    assert "Source: GM Jarvis FAQ" in r[-1]["text"], r
    assert "passed to Ed" not in r[-1]["text"], r
    r = ticket("question", "How do I join a battleground?", tid=hello_tid)
    assert "Lady Abbott" in r[-1]["text"] and "Source:" in r[-1]["text"], r
    # Repeat of a known question without a ticket id answers too.
    r = ticket("question", "How do I earn Embers?")
    assert "10 Embers" in r[-1]["text"] and "Already on it" not in r[-1]["text"], r
    r = ticket("question", "how do I create a clan")
    assert "1 gold" in r[-1]["text"] and "Source:" in r[-1]["text"], r
    r = ticket("bug", "I am stuck and cannot move")
    assert "checking the logs" in r[-1]["text"], r  # immediate reply first
    while not any(o.get("type") == "gm_assist" for o in r):
        r.append(json.loads(f.readline()))
    assert any(o.get("action") == "unstuck_village" for o in r), r
    while "Moving you" not in r[-1].get("text", ""):
        r.append(json.loads(f.readline()))
    r = ticket("bug", "the moon is made of cheese and my sword sings")
    assert "passing it to Ed" in r[-1]["text"], r
    r2 = ticket("bug", "the moon is made of cheese and my sword sings")
    assert "Already on it" in r2[-1]["text"], r2
    d = json.load(urllib.request.urlopen("http://127.0.0.1:17198/digest", timeout=5))
    print("PASS health", health, "digest", d)
finally:
    proc.terminate()
    print(proc.stdout.read()[-2000:])
