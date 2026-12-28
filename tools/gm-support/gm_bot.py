#!/usr/bin/env python3
"""Shattered Shield GM support service (Phase 1).

Hosts on Ed's PC (formerly game masters, Dec 12). PC opens outbound
connections only: Discord API, SSH to the VPS for log pull, and an SSH
reverse tunnel (PC -> VPS) that exposes this bot on VPS localhost for the
game servers. No inbound path through CGNAT. Players never see the
Discord token; Discord text is display-only in game. Reuse patterns:
sauerworld-irc (separate bridge process, token+channel from env) and
spaghettimod-assorted (server-side modules) - patterns only, no stale
code ported (spaghettimod strips CubeScript, heavy Lua binding).

Without DISCORD_BOT_TOKEN it runs in mock mode: every Discord post is
recorded in the sqlite outbox + printed, so the full ticket flow is provable
locally before Ed creates the bot application.
"""
import hashlib, json, os, re, socket, sqlite3, subprocess, threading, time, uuid
import urllib.request, urllib.error
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

ENV = os.environ.get
HOST = ENV("GM_BIND", "127.0.0.1")
UDP_PORT = int(ENV("GM_UDP_PORT", "17171"))
HTTP_PORT = int(ENV("GM_HTTP_PORT", "17173"))
SECRET = ENV("GM_SHARED_SECRET", "")
TOKEN = ENV("DISCORD_BOT_TOKEN", "")
GUILD = ENV("DISCORD_GUILD_ID", "")
HELP_CH = ENV("DISCORD_GM_HELP_CHANNEL_ID", "")
STAFF_CH = ENV("DISCORD_GM_STAFF_CHANNEL_ID", "")
ED_ID = ENV("DISCORD_ED_USER_ID", "")
DB_PATH = ENV("GM_DB", "gm.db")
GAME_DIR = ENV("GM_GAME_DIR", ".")
SSH_TARGET = ENV("GM_SSH_TARGET", "")  # e.g. root@135.126.196.208, PC outbound
SSH_KEY = ENV("GM_SSH_KEY", "")
LOG_UNITS = [u for u in ENV("GM_LOG_UNITS", "ss-world,ss-bg1,ss-bg2,ss-bg3,ss-bg4,ss-bg5,ss-bg6").split(",") if u]
DIGEST_HOUR = int(ENV("GM_DIGEST_HOUR", "9"))  # local hour, non-urgent digest
# Gemini (JustJarvis104 Google account): key lives ONLY in PC gm.env,
# never in repo/client/chat. Empty key = disabled, rule answers only.
GEMINI_KEY = ENV("GEMINI_API_KEY", "")
GEMINI_MODEL = ENV("GEMINI_MODEL", "gemini-3.5-flash-lite")
MOCK = not TOKEN

URGENT = ("stuck", "can't move", "cannot move", "lost item", "lost gold",
          "missing item", "crash", "exploit", "cheat", "harass", "login",
          "can't log", "cannot log", "account")
ASSISTS = {  # whitelist only; server re-validates the action name
    "unstuck_village": ("stuck", "can't move", "cannot move", "fell through", "under the world"),
    "refresh_quest": ("quest objective", "objective not updating", "quest stuck", "quest won't update"),
}
STOP = set("the a an is are do does how what where when can i my me to of in on for and or it this that with from get got tell about there please".split())

def db():
    os.makedirs(os.path.dirname(DB_PATH) or ".", exist_ok=True)
    c = sqlite3.connect(DB_PATH); c.row_factory = sqlite3.Row
    c.executescript("""
    CREATE TABLE IF NOT EXISTS tickets(id INTEGER PRIMARY KEY, created INT, account TEXT,
      character TEXT, server TEXT, kind TEXT, text TEXT, snapshot TEXT, verdict TEXT,
      status TEXT, urgent INT, fingerprint TEXT, dupes INT DEFAULT 0,
      discord_thread TEXT, escalated INT DEFAULT 0, digest_sent INT DEFAULT 0, category TEXT DEFAULT '', action TEXT DEFAULT '');
    CREATE TABLE IF NOT EXISTS messages(id INTEGER PRIMARY KEY, ticket INT, ts INT,
      who TEXT, text TEXT);
    CREATE TABLE IF NOT EXISTS outbox(id INTEGER PRIMARY KEY, ts INT, channel TEXT, text TEXT);
    CREATE TABLE IF NOT EXISTS cursors(channel TEXT PRIMARY KEY, last_id TEXT);
    CREATE TABLE IF NOT EXISTS ratelimit(account TEXT, ts INT);
    CREATE TABLE IF NOT EXISTS seen_msgs(msgid TEXT PRIMARY KEY, ts INT);
    CREATE TABLE IF NOT EXISTS pending_out(msgid TEXT PRIMARY KEY, server TEXT, obj TEXT, ts INT, tries INT DEFAULT 0);
    CREATE TABLE IF NOT EXISTS pending_escalations(id INTEGER PRIMARY KEY, tid INT, pkt TEXT,
      verdict TEXT, evidence TEXT, urgent INT, note TEXT, tries INT DEFAULT 0, next_ts INT);
    """)
    cols = [r[1] for r in c.execute("PRAGMA table_info(tickets)")]
    for col in ("last_player_ts", "last_staff_ts", "closed_ts"):
        if col not in cols:
            c.execute(f"ALTER TABLE tickets ADD COLUMN {col} INT DEFAULT 0")
    c.commit()
    return c

# ---------- source answers: game data only, source named ----------
def load_sources():
    docs = []
    def add(name, text, source):
        if name and text: docs.append((name, text.strip(), source))
    def read(rel):
        try:
            with open(os.path.join(GAME_DIR, rel), encoding="utf-8", errors="ignore") as f: return f.read()
        except OSError: return ""
    for rel, kind in (("data/rpg/quests.cfg", "Quest"), ("data/rpg/items.cfg", "Item"),
                      ("data/rpg/abilities.cfg", "Ability")):
        cur = {}
        for line in read(rel).splitlines():
            m = re.match(r'\s*ss_(quest|item|ability)(?:_(\w+))?\s+(.*)', line)
            if not m: continue
            field, rest = m.group(2), m.group(3)
            q = re.findall(r'"([^"]*)"', rest)
            if field is None:
                if cur.get("name"): add(cur["name"], cur.get("desc") or cur.get("journal") or "", f"{kind}: {cur['name']}")
                cur = {}
            elif field == "name" and q: cur["name"] = q[0]
            elif field in ("desc", "journal", "done") and q: cur[field] = q[0]
            elif field in ("type", "slot", "weaponcat", "armorclass", "reqclass") and q:
                cur["desc"] = (cur.get("desc", "") + f" {field}: {q[0]}.").strip()
            elif field in ("damage", "mana", "cooldown", "range", "value") :
                cur["desc"] = (cur.get("desc", "") + f" {field}: {rest.split()[0]}.").strip()
            elif field == "giver" and q: cur["desc"] = (cur.get("desc", "") + f" Quest giver: {q[0]}.").strip()
        if cur.get("name"): add(cur["name"], cur.get("desc") or cur.get("journal") or "", f"{kind}: {cur['name']}")
    for line in read("news.txt").splitlines():
        if line.strip(): add("Latest update", line, "Patch notes")
    faq = read("tools/gm-support/faq.md") or read("data/rpg/gm_faq.md")
    for block in re.split(r"\n##\s+", faq):
        lines = [l for l in block.splitlines() if l.strip() and not l.startswith("#")]
        if len(lines) >= 2: add(lines[0], " ".join(lines[1:]), "GM Jarvis FAQ")
    # Site + docs: docs/index.html sections and README, cited by heading.
    html = read("docs/index.html")
    for m in re.finditer(r"<h[23][^>]*>(.*?)</h[23]>(.*?)(?=<h[23][ >]|</main>|$)", html, re.S):
        head = re.sub(r"<[^>]+>", " ", m.group(1)).replace("&amp;", "&").strip()
        body = re.sub(r"\s+", " ", re.sub(r"<[^>]+>", " ", m.group(2))).strip()
        if head and len(body) > 40: add(head, body[:600], f"Site: {head}")
    for block in re.split(r"\n#{1,3}\s+", read("README.md")):
        lines = [l for l in block.splitlines() if l.strip()]
        if len(lines) >= 2: add(lines[0].strip("# "), " ".join(lines[1:]), "Docs: README")
    # Wiki: fetched outbound at startup (PC host), cited by page+heading.
    # Any fetch failure just skips that page; local sources still answer.
    wiki_base = ENV("GM_WIKI_BASE", "https://raw.githubusercontent.com/wiki/Bigfootzz/Shattered-Shield")
    pages = [p.strip() for p in ENV("GM_WIKI_PAGES", "Home,Classes,Stats,Crafting,Enhancement,Buffs,World-Rules").split(",") if p.strip()]
    fetched = {}
    def fetch(page):
        try:
            with urllib.request.urlopen(f"{wiki_base}/{page}.md", timeout=5) as r:
                fetched[page] = r.read().decode("utf-8", "ignore")
        except Exception:
            pass
    threads = [threading.Thread(target=fetch, args=(p,)) for p in pages]
    for t in threads: t.start()
    for t in threads: t.join(6)
    for page in pages:
        text = fetched.get(page)
        if not text: continue
        for block in re.split(r"\n#{1,3}\s+", text):
            lines = [l.strip(" -*") for l in block.splitlines() if l.strip()]
            if len(lines) >= 2:
                add(lines[0].strip("# "), " ".join(lines[1:])[:600], f"Wiki: {page} - {lines[0].strip(chr(35)+chr(32))}")
            elif lines and len(lines[0]) > 60:
                add(page, lines[0][:600], f"Wiki: {page}")
    return docs

SOURCES = load_sources()

def smalltalk(text):
    low = re.sub(r"[^a-z ]", "", text.lower()).strip()
    if low in ("hello", "hi", "hey", "hello gm", "hi gm", "hey gm"):
        return "Hello. Tell me what you need help with, or report a bug and I will file it."
    if low in ("thanks", "thank you", "ty"):
        return "You are welcome. Reply here if you need anything else."
    return None

def answer_from_sources(text):
    words = [w for w in re.findall(r"[a-z0-9']+", text.lower()) if w not in STOP and len(w) > 2]
    # Never guess: answer only on a strong source match (exact name
    # phrase, or 2+ distinct question words hitting with score >= 4).
    # Anything weaker returns None and the ticket escalates to Ed.
    q = text.lower()
    best, score, matched = None, 0, 0
    for name, body, source in SOURCES:
        hay = (name + " " + body).lower()
        hits = [w for w in set(words) if w in hay]
        s = sum(3 if w in name.lower() else 1 for w in hits)
        if name.lower().strip("?") in q and (" " in name.strip() or len(name) > 8): s += 6
        if s > score: best, score, matched = (name, body, source), s, len(hits)
    topic = len(set(words)) <= 2 and any(w in best[0].lower() and len(w) >= 5 for w in words) if best else False
    if best and ((score >= 4 and matched >= 2) or topic):
        return f"{best[1][:400]} (Source: {best[2]})"
    return None


# ---------- Gemini: grounded synthesis only, never a source itself ----------
def top_sources(text, n=4):
    words = [w for w in re.findall(r"[a-z0-9']+", text.lower()) if w not in STOP and len(w) > 2]
    scored = []
    for name, body, source in SOURCES:
        hay = (name + " " + body).lower()
        hits = [w for w in set(words) if w in hay]
        sc = sum(3 if w in name.lower() else 1 for w in hits)
        if sc: scored.append((sc, name, body, source))
    return sorted(scored, reverse=True)[:n]

def code_excerpts(text, n=5):
    """Read-only game code excerpts from the PC checkout (GM_GAME_DIR,
    synced from GitHub). Staff bug analysis only; never player-facing."""
    words = [w for w in re.findall(r"[a-z_][a-z0-9_]{3,}", text.lower()) if w not in STOP][:6]
    if not words: return []
    out = []
    for root, dirs, files in os.walk(GAME_DIR):
        dirs[:] = [d for d in dirs if d not in (".git", "build", "packages", "third_party")]
        for f in files:
            if not f.endswith((".cpp", ".h", ".cfg", ".lua", ".md")): continue
            path = os.path.join(root, f)
            try: lines = open(path, errors="ignore").read().splitlines()
            except Exception: continue
            for i, line in enumerate(lines):
                if any(w in line.lower() for w in words):
                    rel = os.path.relpath(path, GAME_DIR)
                    out.append(f"{rel}:{i+1}: {line.strip()[:200]}")
                    break
            if len(out) >= n: return out
    return out

def gemini_ask(prompt):
    """Returns text or None. Disabled without key; any failure -> None
    so callers fall back to rule answers / escalation. Key in header,
    never URL, never logged."""
    if not GEMINI_KEY: return None
    body = json.dumps({"contents": [{"parts": [{"text": prompt}]}],
        "generationConfig": {"temperature": 0.1, "maxOutputTokens": 600}}).encode()
    req = urllib.request.Request(
        f"https://generativelanguage.googleapis.com/v1beta/models/{GEMINI_MODEL}:generateContent",
        data=body, headers={"Content-Type": "application/json",
                            "x-goog-api-key": GEMINI_KEY})
    try:
        with urllib.request.urlopen(req, timeout=25) as r:
            d = json.loads(r.read())
        parts = d["candidates"][0]["content"]["parts"]
        return "".join(x.get("text", "") for x in parts).strip() or None
    except Exception as e:
        print(f"gemini unavailable: {type(e).__name__}", flush=True); return None

def gemini_answer(text):
    """Player question: rule answer already missed. Gemini may only
    restate the excerpts below, must cite, must say UNKNOWN otherwise."""
    src = top_sources(text)
    if not src: return None
    excerpts = "\n\n".join(f"[{s[3]}] {s[1]}: {s[2][:500]}" for s in src)
    out = gemini_ask(
        "You are GM Jarvis for Shattered Shield. Answer ONLY from the excerpts. "
        "Never invent items, rates, locations or mechanics. If excerpts do not "
        "answer, reply exactly UNKNOWN. Keep under 90 words, end with "
        "(Source: <name>).\n\nExcerpts:\n" + excerpts + "\n\nQuestion: " + text)
    if not out or out.strip().upper().startswith("UNKNOWN"): return None
    return out[:700]

def gemini_bug_analysis(text, verdict, evidence):
    """Staff-only note for escalated tickets: likely code area + what to
    check, from code excerpts + logs. Never grants, never player-facing."""
    code = code_excerpts(text)
    if not code and not evidence: return ""
    out = gemini_ask(
        "Staff bug triage for Shattered Shield. Use ONLY the code excerpts and "
        "log lines. Name the likely file/function, probable cause, and a "
        "concrete check. If evidence is insufficient say so. Under 150 words.\n"
        f"Report: {text}\nVerdict: {verdict}\nLogs:\n" + "\n".join(evidence[-8:])
        + "\nCode:\n" + "\n".join(code))
    return f"Gemini triage (staff only): {out[:900]}\n" if out else ""

# ---------- log verification ----------
def log_slice(character, account):
    lines = []
    for unit in LOG_UNITS:
        try:
            if SSH_TARGET:
                cmd = ["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=8"]
                if SSH_KEY: cmd += ["-i", SSH_KEY]
                cmd += [SSH_TARGET, f"journalctl -u {unit} --since '-2 hours' --no-pager -n 400"]
            else:
                cmd = ["journalctl", "-u", unit, "--since", "-2 hours", "--no-pager", "-n", "400"]
            out = subprocess.run(cmd, capture_output=True, text=True, timeout=15).stdout
        except Exception:
            continue
        for line in out.splitlines():
            if (character and character in line) or (account and account in line):
                lines.append(f"[{unit}] {line[-300:]}")
    return lines[-25:]

def verdict_for(text, logs):
    low = text.lower()
    errs = [l for l in logs if re.search(r"error|warn|fail|timeout|disconnect|flood|reject", l, re.I)]
    if errs: return "verified in logs", errs
    if any(k in low for k in URGENT): return "needs Ed", logs
    return "not seen in logs", logs


def verified_grant(text, character, logs):
    """Autonomous grants ONLY when audit logs confirm (Ed Dec 12).
    Returns (action_dict, evidence) or (None, evidence). Unverified
    escalates with no action. Caps mirror server caps."""
    low = text.lower()
    audit = [l for l in logs if "gm-audit" in l and f"character={character}" in l]
    if any(k in low for k in ("deleted", "sold", "dropped", "lost my", "missing item")):
        for line in reversed(audit):
            m = re.search(r"gm-audit item_(?:sold|dropped) .*item=(\S+) count=(\d+)", line)
            if m and not any("gm_grant" in l and f"item={m.group(1)}" in l for l in audit):
                return {"action": "restore_item", "item": m.group(1),
                        "count": min(int(m.group(2)), 20), "verified": 1}, [line]
        return None, audit
    if "ember" in low and any(k in low for k in ("win", "won", "battleground", "missing")):
        recorded = [l for l in audit if "bg_win_recorded" in l]
        granted = [l for l in audit if "bg_win_granted" in l or "bg_embers_banked" in l]
        if recorded and len(granted) < len(recorded):
            return {"action": "grant_embers", "amount": 100, "verified": 1}, recorded[-1:]
        return None, audit
    return None, audit


def categorize(text, kind):
    low = text.lower()
    for cat, keys in (("stuck", ("stuck", "can't move", "cannot move")),
                      ("item", ("item", "sold", "deleted", "dropped", "sword", "armor")),
                      ("embers", ("ember",)),
                      ("quest", ("quest", "objective")),
                      ("account", ("login", "password", "account")),
                      ("crash", ("crash", "disconnect")),
                      ("exploit", ("exploit", "cheat", "harass")),
                      ("howto", ("how", "where", "what"))):
        if any(k in low for k in keys): return cat
    return kind

def metrics(c):
    rows = c.execute("SELECT category,status,verdict,urgent,dupes FROM tickets").fetchall()
    from collections import Counter
    cats = Counter(r[0] or "?" for r in rows)
    stats = Counter(r[1] for r in rows)
    verdicts = Counter(r[2] for r in rows)
    urgent = sum(r[3] for r in rows); dupes = sum(r[4] for r in rows)
    top = c.execute("SELECT id,character,category,dupes FROM tickets ORDER BY dupes DESC LIMIT 3").fetchall()
    return (f"Trends: {len(rows)} tickets, {urgent} urgent, {dupes} duplicate reports. "
            f"By category: {dict(cats)}. By status: {dict(stats)}. By verdict: {dict(verdicts)}. "
            f"Most repeated: {[(t[0], t[2], t[3]+1) for t in top]}")

# ---------- Discord REST (polling; no public endpoint, no gateway) ----------
def discord(method, path, payload=None):
    if MOCK:
        c = db(); c.execute("INSERT INTO outbox(ts,channel,text) VALUES(?,?,?)",
                            (int(time.time()), path, json.dumps(payload or {}))); c.commit(); c.close()
        print(f"[mock discord] {method} {path} {json.dumps(payload or {})[:300]}", flush=True)
        return {"id": f"mock-{int(time.time()*1000)}"}
    req = urllib.request.Request("https://discord.com/api/v10" + path, method=method,
        data=json.dumps(payload).encode() if payload is not None else None,
        headers={"Authorization": f"Bot {TOKEN}", "Content-Type": "application/json",
                 "User-Agent": "ShatteredShieldGM/1.0"})
    try:
        with urllib.request.urlopen(req, timeout=15) as r:
            body = r.read().decode()
            return json.loads(body) if body else {}
    except urllib.error.HTTPError as e:
        print(f"discord {method} {path} -> {e.code} {e.read().decode()[:200]}", flush=True)
        if e.code == 404:
            # Deleted thread/channel: forget it so the 5s poll loop
            # stops 404ing forever (Dec 12). Help/staff parents are
            # config, never cleared here.
            m = re.match(r"/channels/([^/]+)/", path)
            if m and m.group(1) not in (HELP_CH, STAFF_CH):
                try:
                    c = db()
                    n = c.execute("UPDATE tickets SET discord_thread='' WHERE discord_thread=?",
                                  (m.group(1),)).rowcount
                    c.execute("DELETE FROM cursors WHERE channel=?", (m.group(1),))
                    c.commit(); c.close()
                    if n: print(f"discord thread {m.group(1)} gone (404), cleared from {n} ticket(s), polling stopped", flush=True)
                except Exception as ex:
                    print(f"discord 404 cleanup error: {ex}", flush=True)
        return None

def post(channel, text, ping_id=""):
    if channel:
        return discord("POST", f"/channels/{channel}/messages",
                       {"content": text[:1900],
                        "allowed_mentions": {"parse": [], "users": [ping_id] if ping_id else []}})

# ---------- tickets ----------
server_conns = {}  # server name -> socket (via PC->VPS reverse tunnel)
server_lock = threading.Lock()

def _raw_send(server, obj):
    with server_lock:
        conn = server_conns.get(server)
    if not conn:
        print(f"send_to_server {server} {obj.get('type')} FAILED no connection (queued for retry)", flush=True)
        return False
    obj["secret"] = SECRET
    try:
        conn.sendall((json.dumps(obj, separators=(",", ":")) + "\n").encode())
        print(f"send_to_server {server} {obj.get('type')} ticket={obj.get('ticket')} ok", flush=True)
        return True
    except OSError as e:
        print(f"send_to_server {server} {obj.get('type')} FAILED {e} (queued for retry)", flush=True)
        with server_lock: server_conns.pop(server, None)
        return False

GM_CHUNK = 200  # client string buffer is 260; >259 once desynced
                 # the packet stream and disconnected Ed (Dec 12)
def chunk_text(text, limit=GM_CHUNK):
    chunks, rest = [], str(text)
    while len(rest) > limit:
        cut = rest.rfind(" ", 0, limit + 1)
        if cut < limit // 2: cut = limit
        chunks.append(rest[:cut]); rest = rest[cut:].lstrip(" ")
    if rest or not chunks: chunks.append(rest)
    return chunks

def send_to_server(server, obj):
    """No silent loss: replies/assists persist in pending_out until the
    game server acks the msgid; resent on reconnect and every retry
    sweep. Server dedupes by msgid, so resends are safe. Long GM
    replies go as ordered <=200-char chunks, each its own msgid."""
    if obj.get("type") == "gm_reply" and len(str(obj.get("text", ""))) > GM_CHUNK:
        ok = True
        for part in chunk_text(obj["text"]):
            ok = send_to_server(server, dict(obj, text=part)) and ok
        return ok
    if obj.get("type") in ("gm_reply", "gm_assist"):
        obj = dict(obj); obj.setdefault("msgid", uuid.uuid4().hex)
        c = db(); c.execute("INSERT OR REPLACE INTO pending_out(msgid,server,obj,ts,tries) VALUES(?,?,?,?,0)",
                            (obj["msgid"], server, json.dumps(obj), int(time.time())))
        c.commit(); c.close()
    return _raw_send(server, obj)

def retry_pending(server=None):
    c = db()
    rows = c.execute("SELECT * FROM pending_out" + (" WHERE server=?" if server else "")
                     + " ORDER BY rowid",
                     (server,) if server else ()).fetchall()
    c.close(); n = 0
    for r in rows:
        if _raw_send(r["server"], json.loads(r["obj"])):
            n += 1
            c = db(); c.execute("UPDATE pending_out SET tries=tries+1, ts=? WHERE msgid=?",
                                (int(time.time()), r["msgid"])); c.commit(); c.close()
    if rows: print(f"retry_pending server={server} resent={n}/{len(rows)}", flush=True)
    return n

def rate_limited(account):
    now = int(time.time()); c = db()
    c.execute("DELETE FROM ratelimit WHERE ts<?", (now - 600,))
    n = c.execute("SELECT COUNT(*) FROM ratelimit WHERE account=?", (account,)).fetchone()[0]
    c.execute("INSERT INTO ratelimit VALUES(?,?)", (account, now)); c.commit(); c.close()
    return n >= 20  # 20 messages / 10 min / account

FIXED_PROMPT = " Did that fix it? Reply here if not, or press CLOSE TICKET if you are all set."
AUTO_CLOSE_DAYS = 3

def close_ticket(tid, why):
    c = db()
    row = c.execute("SELECT * FROM tickets WHERE id=?", (tid,)).fetchone()
    if not row or row["status"] == "closed":
        c.close(); return None
    c.execute("UPDATE tickets SET status='closed', closed_ts=? WHERE id=?",
              (int(time.time()), tid))
    c.execute("INSERT INTO messages(ticket,ts,who,text) VALUES(?,?,?,?)",
              (tid, int(time.time()), "GM Jarvis", f"closed: {why}"))
    c.commit(); c.close()
    if row["discord_thread"]:
        post(row["discord_thread"], f"Ticket #{tid} closed ({why}).")
    print(f"ticket #{tid} closed ({why})", flush=True)
    return row

def lifecycle():
    """Auto-close after 3 days with no player reply, unless Ed is working
    the bug (status='working', set when staff replies in the thread)."""
    cutoff = int(time.time()) - AUTO_CLOSE_DAYS * 86400
    c = db()
    rows = c.execute(
        "SELECT * FROM tickets WHERE status IN ('open','answered') "
        "AND COALESCE(NULLIF(last_player_ts,0), created) < ?", (cutoff,)).fetchall()
    c.close()
    n = 0
    for r in rows:
        row = close_ticket(r["id"], f"no reply in {AUTO_CLOSE_DAYS} days")
        if row:
            n += 1
            send_to_server(row["server"], {"type": "gm_reply",
                "character": row["character"], "ticket": row["id"],
                "text": f"Ticket #{row['id']} auto-closed after {AUTO_CLOSE_DAYS} days with no reply. Open a new one any time."})
    return n

def handle_ticket(pkt):
    account = str(pkt.get("account", ""))[:64]
    character = str(pkt.get("character", ""))[:64]
    server = str(pkt.get("server", "world"))[:32]
    kind = str(pkt.get("kind", "question"))[:16]
    text = str(pkt.get("text", ""))[:1000].strip()
    snap = pkt.get("snapshot") or {}
    if not text or not account: return
    # Player pressed CLOSE TICKET in game (kind=close).
    if kind == "close":
        tid = int(pkt.get("ticket") or 0)
        row = close_ticket(tid, "closed by player") if tid else None
        send_to_server(server, {"type": "gm_reply", "character": character,
            "ticket": tid,
            "text": (f"Ticket #{tid} closed. Thanks for reporting." if row
                     else "No open ticket to close.")})
        return
    if rate_limited(account):
        send_to_server(server, {"type": "gm_reply", "character": character, "ticket": 0,
            "text": "Support is rate limited for a few minutes. Your open ticket still stands."})
        return
    # Follow-up message on the player's open ticket: append, reopen,
    # GM/Gemini answers again; Ed only sees it in the existing thread.
    open_tid = int(pkt.get("ticket") or 0)
    if open_tid and kind == "question":
        c = db()
        row = c.execute("SELECT * FROM tickets WHERE id=? AND account=? "
                        "AND status IN ('open','answered','working')",
                        (open_tid, account)).fetchone()
        if row:
            c.execute("INSERT INTO messages(ticket,ts,who,text) VALUES(?,?,?,?)",
                      (open_tid, int(time.time()), character or account, text))
            c.execute("UPDATE tickets SET last_player_ts=?, "
                      "status=CASE WHEN status='answered' THEN 'open' ELSE status END "
                      "WHERE id=?", (int(time.time()), open_tid))
            thread = row["discord_thread"]; c.commit(); c.close()
            ans = smalltalk(text) or answer_from_sources(text) or gemini_answer(text)
            if ans:
                c = db(); c.execute("UPDATE tickets SET status='answered' WHERE id=? "
                                    "AND status='open'", (open_tid,)); c.commit(); c.close()
                reply = f"Ticket #{open_tid}: {ans}" + FIXED_PROMPT
            else:
                reply = (f"Ticket #{open_tid}: noted, passed to Ed. "
                         "Replies will appear here.")
                if not thread:
                    escalate(open_tid, pkt, row["verdict"], [], row["urgent"],
                             note="Follow-up the GM could not answer.")
            send_to_server(server, {"type": "gm_reply", "character": character,
                                    "ticket": open_tid, "text": reply})
            if thread:
                post(thread, f"Player reply on ticket #{open_tid}: {text[:800]}")
            print(f"ticket #{open_tid} follow-up answered={bool(ans)}", flush=True)
            return
        c.close()
    fp = hashlib.sha1((account + "|" + re.sub(r"\W+", " ", text.lower())).encode()).hexdigest()
    c = db()
    dup = c.execute("SELECT * FROM tickets WHERE fingerprint=? AND status='open' AND created>?",
                    (fp, int(time.time()) - 86400)).fetchone()
    if dup:
        # A repeat question the GM can answer gets the answer, not a
        # dedupe brush-off (Ed Dec 12: follow-ups must be answered).
        ans = (smalltalk(text) or answer_from_sources(text) or gemini_answer(text)) if kind == "question" else None
        c.execute("INSERT INTO messages(ticket,ts,who,text) VALUES(?,?,?,?)",
                  (dup["id"], int(time.time()), character or account, text))
        if ans:
            c.execute("UPDATE tickets SET dupes=dupes+1, last_player_ts=?, status='answered' WHERE id=?",
                      (int(time.time()), dup["id"]))
            reply = f"Ticket #{dup['id']}: {ans}" + FIXED_PROMPT
        else:
            c.execute("UPDATE tickets SET dupes=dupes+1, last_player_ts=? WHERE id=?",
                      (int(time.time()), dup["id"]))
            reply = f"Already on it: ticket #{dup['id']} covers this. Added your repeat report."
        c.commit(); c.close()
        send_to_server(server, {"type": "gm_reply", "character": character, "ticket": dup["id"],
            "text": reply})
        return
    urgent = 1 if any(k in text.lower() for k in URGENT) else 0
    cur = c.execute("INSERT INTO tickets(created,account,character,server,kind,text,snapshot,"
                    "verdict,status,urgent,fingerprint,category) VALUES(?,?,?,?,?,?,?,?,?,?,?,?)",
                    (int(time.time()), account, character, server, kind, text,
                     json.dumps(snap), "checking", "open", urgent, fp, categorize(text, kind)))
    tid = cur.lastrowid
    c.execute("INSERT INTO messages(ticket,ts,who,text) VALUES(?,?,?,?)",
              (tid, int(time.time()), character or account, text))
    c.execute("UPDATE tickets SET last_player_ts=? WHERE id=?",
              (int(time.time()), tid))
    c.commit(); c.close()

    # Real-time intermediary (Ed Dec 12): the player gets a GM/Gemini
    # answer or an escalation notice FIRST. Log pulls, verified-grant
    # checks and Discord escalation are slow and run after, in a
    # background thread; they may add a second message, never gate
    # the first reply.
    ans = (smalltalk(text) or answer_from_sources(text) or gemini_answer(text)) if kind == "question" else None
    if ans:
        reply = f"Ticket #{tid}: {ans}" + FIXED_PROMPT
        c = db(); c.execute("UPDATE tickets SET status='answered' WHERE id=?", (tid,)); c.commit(); c.close()
    elif kind == "bug":
        reply = (f"Ticket #{tid} created. I am checking the logs now and "
                 "passing it to Ed. Replies will appear here.")
    else:
        reply = (f"Ticket #{tid} created. I don't know that one yet, "
                 "so it has been passed to Ed. Replies will appear here.")
    send_to_server(server, {"type": "gm_reply", "character": character, "ticket": tid, "text": reply})
    print(f"ticket #{tid} {account}/{character} {kind} urgent={urgent} answered={bool(ans)}", flush=True)
    threading.Thread(target=finish_ticket,
                     args=(tid, pkt, text, character, server, urgent, bool(ans)),
                     daemon=True).start()

def finish_ticket(tid, pkt, text, character, server, urgent, answered):
    """Slow path after the immediate reply: log verification, verified
    grants / whitelist assists only, Discord escalation with retry."""
    try:
        logs = log_slice(character, pkt.get("account", ""))
        verdict, evidence = verdict_for(text, logs)
        c = db(); c.execute("UPDATE tickets SET verdict=? WHERE id=?", (verdict, tid))
        c.commit(); c.close()
        grant, gevidence = verified_grant(text, character, logs)
        if grant:
            send_to_server(server, {"type": "gm_assist", "character": character,
                                    "ticket": tid, **grant})
            c = db(); c.execute("UPDATE tickets SET action=? WHERE id=?", (str(grant), tid)); c.commit(); c.close()
            escalate(tid, pkt, "verified in logs", gevidence, urgent,
                     note=f"Autonomous verified grant: {grant}")
            send_to_server(server, {"type": "gm_reply", "character": character, "ticket": tid,
                "text": f"Ticket #{tid}: verified in audit logs. Granting now (one time, capped)." + FIXED_PROMPT})
            print(f"ticket #{tid} verified grant {grant}", flush=True)
            return
        assist = next((a for a, keys in ASSISTS.items() if any(k in text.lower() for k in keys)), None)
        if assist and (verdict != "not seen in logs" or (assist == "unstuck_village" and urgent)):
            send_to_server(server, {"type": "gm_assist", "character": character,
                                    "ticket": tid, "action": assist})
            escalate(tid, pkt, verdict, evidence, urgent, note=f"Whitelist assist executed: {assist}")
            send_to_server(server, {"type": "gm_reply", "character": character, "ticket": tid,
                "text": (f"Ticket #{tid}: verified ({verdict}). "
                         + ("Moving you to the village now." if assist == "unstuck_village"
                            else "Refreshing your quest objective now."))})
        elif not answered:
            escalate(tid, pkt, verdict, evidence, urgent,
                     note=gemini_bug_analysis(text, verdict, evidence))
    except Exception as e:
        print(f"ticket #{tid} finish error: {type(e).__name__}: {e}", flush=True)
        escalate(tid, pkt, "needs Ed", [], urgent, note=f"GM finish error: {type(e).__name__}")

def escalate(tid, pkt, verdict, evidence, urgent, note="", _retry=False):
    snap = pkt.get("snapshot") or {}
    ping = f"<@{ED_ID}> " if urgent and ED_ID else ""
    body = (f"{ping}**GM Jarvis ticket #{tid}** ({'URGENT' if urgent else 'routine'}, {verdict})\n"
            f"Account `{pkt.get('account')}` character `{pkt.get('character')}` on `{pkt.get('server')}`\n"
            f"Snapshot: `{json.dumps(snap)[:600]}`\n> {str(pkt.get('text',''))[:500]}\n"
            + (f"{note}\n" if note else "")
            + ("Log evidence:\n```\n" + "\n".join(evidence[-8:])[:1200] + "\n```" if evidence
               else "No matching log lines in the last 2 hours."))
    thread_id = ""
    # No private staff channel (bot lacks Manage Channels, Dec 12): fall
    # back to a PRIVATE thread (type 12) in the help channel, Ed added.
    parent = STAFF_CH or HELP_CH
    if parent or MOCK:
        th = discord("POST", f"/channels/{parent or 'mock-staff'}/threads",
                     {"name": f"gm-ticket-{tid}", "type": 11 if STAFF_CH else 12,
                      "auto_archive_duration": 10080, "invitable": False})
        if th and th.get("id"):
            thread_id = str(th["id"])
            if ED_ID and not STAFF_CH:
                discord("PUT", f"/channels/{thread_id}/thread-members/{ED_ID}")
            post(thread_id, body, ED_ID if urgent else "")
    print(f"ticket #{tid} discord thread={thread_id or 'NONE'}", flush=True)
    if not thread_id and not MOCK:
        # No silent loss: queue and retry from discord_loop until the
        # private thread exists. Player already has the escalation
        # notice in game; Ed sees it here once Discord accepts.
        if not _retry:
            c = db(); c.execute("INSERT INTO pending_escalations(tid,pkt,verdict,evidence,urgent,note,next_ts)"
                                " VALUES(?,?,?,?,?,?,?)",
                                (tid, json.dumps(pkt), verdict, json.dumps(evidence), urgent, note,
                                 int(time.time()) + 30))
            c.commit(); c.close()
            print(f"ticket #{tid} escalation queued for Discord retry", flush=True)
        return False
    c = db()
    c.execute("UPDATE tickets SET escalated=1, discord_thread=? WHERE id=?", (thread_id, tid))
    c.commit(); c.close()
    return True

def digest():
    c = db()
    rows = c.execute("SELECT * FROM tickets WHERE escalated=1 AND urgent=0 AND digest_sent=0 "
                     "AND status='open'").fetchall()
    if rows and (STAFF_CH or MOCK):
        lines = [f"**GM Jarvis digest**: {len(rows)} routine open ticket(s)", metrics(c)]
        lines += [f"#{r['id']} {r['character']} ({r['verdict']}, x{r['dupes']+1}): {r['text'][:120]}" for r in rows]
        post(STAFF_CH or "mock-staff", "\n".join(lines))
        c.execute("UPDATE tickets SET digest_sent=1 WHERE id IN (%s)" % ",".join(str(r["id"]) for r in rows))
        c.commit()
    c.close(); return len(rows)

# ---------- Discord inbound polling ----------
def poll_channel(channel, handler):
    if MOCK or not channel: return
    c = db(); row = c.execute("SELECT last_id FROM cursors WHERE channel=?", (channel,)).fetchone(); c.close()
    path = f"/channels/{channel}/messages?limit=20" + (f"&after={row[0]}" if row else "")
    msgs = discord("GET", path)
    if not isinstance(msgs, list) or not msgs: return
    for m in reversed(msgs):
        if m.get("author", {}).get("bot"): continue
        handler(m)
    c = db(); c.execute("INSERT OR REPLACE INTO cursors VALUES(?,?)", (channel, msgs[0]["id"]))
    c.commit(); c.close()

def on_help(m):
    text = m.get("content", "").strip()
    if not text.lower().startswith(("!gm", "!bug")): return
    kind = "bug" if text.lower().startswith("!bug") else "question"
    q = text[4:].strip() if kind == "bug" else text[3:].strip()
    ans = (answer_from_sources(q) or gemini_answer(q)) if kind == "question" else None
    if ans: post(HELP_CH, ans)
    else:
        post(HELP_CH, "I don't know that one yet. A ticket has been opened for Ed.")
        handle_ticket({"account": "discord:" + m["author"]["id"], "character": m["author"]["username"],
                       "server": "discord", "kind": kind, "text": q, "snapshot": {"discord": True}})

def on_staff_thread(m):
    # staff reply inside a gm-ticket-<id> thread relays to the player in game
    c = db()
    row = c.execute("SELECT * FROM tickets WHERE discord_thread=?", (m.get("channel_id", ""),)).fetchone()
    c.close()
    if not row: return
    text = m.get("content", "").strip()
    if text.lower() in ("close", "/close"):
        close_ticket(row["id"], "closed by Ed")
        send_to_server(row["server"], {"type": "gm_reply", "character": row["character"],
            "ticket": row["id"], "text": f"Ticket #{row['id']} closed by Ed. Thanks for reporting."})
        return
    # Ed is working this ticket: exempt from 3-day auto-close.
    c = db(); c.execute("UPDATE tickets SET status='working', last_staff_ts=? WHERE id=?",
                        (int(time.time()), row["id"])); c.commit(); c.close()
    send_to_server(row["server"], {"type": "gm_reply", "character": row["character"],
        "ticket": row["id"], "text": f"Ed (ticket #{row['id']}): {text[:800]}"})

def discord_loop():
    last_digest_day = None
    last_lifecycle = 0
    try: lifecycle()
    except Exception as e: print("lifecycle error:", e, flush=True)
    while True:
        try:
            poll_channel(HELP_CH, on_help)
            c = db(); threads = [r[0] for r in c.execute(
                "SELECT DISTINCT discord_thread FROM tickets WHERE status IN ('open','answered','working') AND discord_thread!=''")]; c.close()
            for t in threads: poll_channel(t, on_staff_thread)
            now = time.localtime()
            if now.tm_hour == DIGEST_HOUR and last_digest_day != now.tm_yday:
                digest(); last_digest_day = now.tm_yday
            if time.time() - last_lifecycle > 3600:
                last_lifecycle = time.time(); lifecycle()
            retry_pending()
            c = db(); due = c.execute("SELECT * FROM pending_escalations WHERE next_ts<=?",
                                      (int(time.time()),)).fetchall(); c.close()
            for r in due:
                ok = escalate(r["tid"], json.loads(r["pkt"]), r["verdict"],
                              json.loads(r["evidence"]), r["urgent"], r["note"], _retry=True)
                c = db()
                if ok: c.execute("DELETE FROM pending_escalations WHERE id=?", (r["id"],))
                else: c.execute("UPDATE pending_escalations SET tries=tries+1, next_ts=? WHERE id=?",
                                (int(time.time()) + min(600, 30 * (r["tries"] + 1)), r["id"]))
                c.commit(); c.close()
        except Exception as e:
            print("discord loop error:", e, flush=True)
        time.sleep(5)

# ---------- TCP bridge (PC listens; VPS reaches it via reverse tunnel) ----------
def conn_loop(conn, addr):
    buf = b""; server = ""
    try:
        while True:
            data = conn.recv(65536)
            if not data: break
            buf += data
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                if not line.strip(): continue
                try: pkt = json.loads(line.decode())
                except Exception: continue
                if SECRET and pkt.get("secret") != SECRET: continue
                if pkt.get("server"):
                    server = str(pkt["server"])
                    with server_lock: server_conns[server] = conn
                if pkt.get("type") == "gm_hello":
                    print(f"gm bridge hello from {server}", flush=True)
                    threading.Thread(target=retry_pending, args=(server,), daemon=True).start()
                elif pkt.get("type") == "gm_ack":
                    c = db(); c.execute("DELETE FROM pending_out WHERE msgid=?",
                                        (str(pkt.get("msgid", "")),)); c.commit(); c.close()
                elif pkt.get("type") == "gm_ticket":
                    msgid = str(pkt.get("msgid", ""))
                    if msgid:
                        c = db()
                        seen = c.execute("SELECT 1 FROM seen_msgs WHERE msgid=?", (msgid,)).fetchone()
                        if not seen:
                            c.execute("INSERT INTO seen_msgs VALUES(?,?)", (msgid, int(time.time())))
                        c.commit(); c.close()
                        _raw_send(server, {"type": "gm_ack", "msgid": msgid})
                        if seen:
                            print(f"gm ticket msgid={msgid} duplicate, acked only", flush=True)
                            continue
                    def _safe(pkt=pkt):
                        try: handle_ticket(pkt)
                        except Exception as e:
                            print(f"handle_ticket error: {type(e).__name__}: {e}", flush=True)
                            send_to_server(str(pkt.get("server", "world")),
                                {"type": "gm_reply", "character": str(pkt.get("character", "")),
                                 "ticket": int(pkt.get("ticket") or 0),
                                 "text": "GM Jarvis hit an error filing that. It has been passed to Ed."})
                    threading.Thread(target=_safe, daemon=True).start()
    except OSError:
        pass
    finally:
        with server_lock:
            if server and server_conns.get(server) is conn: server_conns.pop(server, None)
        try: conn.close()
        except OSError: pass

def tcp_loop():
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((HOST, UDP_PORT)); srv.listen(16)
    print(f"gm bot tcp {HOST}:{UDP_PORT} mock={MOCK} sources={len(SOURCES)}", flush=True)
    while True:
        conn, addr = srv.accept()
        threading.Thread(target=conn_loop, args=(conn, addr), daemon=True).start()

class Health(BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path == "/health":
            c = db(); n = c.execute("SELECT COUNT(*) FROM tickets WHERE status='open'").fetchone()[0]; c.close()
            body = json.dumps({"status": "ok", "mock": MOCK, "open_tickets": n,
                               "servers": sorted(server_conns)}).encode()
            self.send_response(200); self.send_header("Content-Type", "application/json"); self.end_headers()
            self.wfile.write(body)
        elif self.path == "/digest":
            body = json.dumps({"digested": digest()}).encode()
            self.send_response(200); self.end_headers(); self.wfile.write(body)
        else: self.send_response(404); self.end_headers()
    def log_message(self, *a): pass

if __name__ == "__main__":
    threading.Thread(target=discord_loop, daemon=True).start()
    threading.Thread(target=lambda: ThreadingHTTPServer((HOST, HTTP_PORT), Health).serve_forever(),
                     daemon=True).start()
    tcp_loop()
