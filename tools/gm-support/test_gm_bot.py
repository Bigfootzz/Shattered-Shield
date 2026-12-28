#!/usr/bin/env python3
"""Mock proof: ticket -> source answer / escalation / assist / digest."""
import json, os, select, socket, subprocess, sys, tempfile, time, urllib.request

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
    buf = [b""]
    class F:
        def readline(self, timeout=5):
            end = time.time() + timeout
            while b"\n" not in buf[0]:
                left = end - time.time()
                if left <= 0: return ""
                r, _, _ = select.select([s], [], [], left)
                if not r: return ""
                data = s.recv(65536)
                if not data: return ""
                buf[0] += data
            line, buf[0] = buf[0].split(b"\n", 1)
            return line.decode() + "\n"
    f = F()
    seq = [0]
    def ticket(kind, text, char="Test1", msgid=None, tid=0):
        seq[0] += 1
        s.sendall((json.dumps({"type": "gm_ticket", "server": "world",
            "msgid": msgid or f"test-{seq[0]}",
            "secret": "test-secret", "account": "ed", "character": char,
            "kind": kind, "ticket": tid, "text": text,
            "snapshot": {"level": 10, "class": "ranger", "map": "rpg_01"}}) + "\n").encode())
        lines = []
        while True:
            line = f.readline()
            assert line, "no reply"
            assert '"secret": "' not in line, line  # compact bridge JSON
            obj = json.loads(line); lines.append(obj)
            if obj.get("type") == "gm_reply":
                assert any(o.get("type") == "gm_ack" for o in lines), lines
                # Long replies arrive as ordered <=200-char chunks
                # (Dec 12: >259 desynced the client and disconnected).
                # Drain any following chunks, then join for asserts.
                while True:
                    nxt = f.readline(timeout=0.8)
                    if not nxt: break
                    o2 = json.loads(nxt); lines.append(o2)
                    if o2.get("type") != "gm_reply": break
                chunks = [o for o in lines if o.get("type") == "gm_reply"]
                assert all(len(o["text"]) <= 200 for o in chunks), chunks
                lines.append({"type": "gm_reply", "ticket": chunks[-1]["ticket"],
                              "text": " ".join(o["text"] for o in chunks),
                              "chunks": len(chunks)})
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
    assert r[-1]["chunks"] >= 2, r  # long answer must chunk, not overflow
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
