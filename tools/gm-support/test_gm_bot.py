#!/usr/bin/env python3
"""Mock proof: ticket -> source answer / escalation / assist / digest."""
import json, os, socket, subprocess, sys, tempfile, time, urllib.request

tmp = tempfile.mkdtemp()
env = dict(os.environ, GM_DB=os.path.join(tmp, "gm.db"),
           GM_GAME_DIR=os.path.join(os.path.dirname(__file__), "..", ".."),
           GM_SHARED_SECRET="test-secret", GM_UDP_PORT="17199",
           GM_HTTP_PORT="17198", GM_LOG_UNITS="")
proc = subprocess.Popen([sys.executable, os.path.join(os.path.dirname(__file__), "gm_bot.py")],
                        env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
try:
    time.sleep(2)
    health = json.load(urllib.request.urlopen("http://127.0.0.1:17198/health", timeout=5))
    assert health["status"] == "ok" and health["mock"], health
    s = socket.create_connection(("127.0.0.1", 17199), timeout=5)
    f = s.makefile("r")
    def ticket(kind, text, char="Test1"):
        s.sendall((json.dumps({"type": "gm_ticket", "server": "world",
            "secret": "test-secret", "account": "ed", "character": char,
            "kind": kind, "ticket": 0, "text": text,
            "snapshot": {"level": 10, "class": "ranger", "map": "rpg_01"}}) + "\n").encode())
        lines = []
        s.settimeout(5)
        while True:
            line = f.readline()
            assert line, "no reply"
            obj = json.loads(line); lines.append(obj)
            if obj.get("type") == "gm_reply": return lines
    r = ticket("question", "how do I create a clan")
    assert "1 gold" in r[-1]["text"] and "Source:" in r[-1]["text"], r
    r = ticket("bug", "I am stuck and cannot move")
    assert any(o.get("type") == "gm_assist" and o.get("action") == "unstuck_village" for o in r), r
    r = ticket("bug", "the moon is made of cheese and my sword sings")
    assert "passed to Ed" in r[-1]["text"], r
    r2 = ticket("bug", "the moon is made of cheese and my sword sings")
    assert "Already on it" in r2[-1]["text"], r2
    d = json.load(urllib.request.urlopen("http://127.0.0.1:17198/digest", timeout=5))
    print("PASS health", health, "digest", d)
finally:
    proc.terminate()
    print(proc.stdout.read()[-2000:])
