#!/usr/bin/env python3
"""Nightly rpg.db backup (Ed Dec 12): online backup on VPS, integrity
check, pull off-VPS to PC, rolling 30 days both sides, restore test,
alert on failure via GM bot Discord staff channel (or log file).

Runs on PC (outbound SSH only). Env: GM_SSH_TARGET, GM_SSH_KEY,
GM_BACKUP_DIR, DISCORD_BOT_TOKEN, DISCORD_GM_STAFF_CHANNEL_ID,
DISCORD_ED_USER_ID. VPS paths: /opt/ss/game/data/rpg.db (verify at
deploy; override GM_VPS_DB), backups /opt/ss/backups.
"""
import base64, datetime, json, os, sqlite3, subprocess, sys, urllib.request

ENV = os.environ.get
TARGET = ENV("GM_SSH_TARGET", "root@135.126.196.208")
KEY = ENV("GM_SSH_KEY", "")
VPS_DB = ENV("GM_VPS_DB", "/opt/ss/game/data/rpg.db")
VPS_DIR = ENV("GM_VPS_BACKUP_DIR", "/opt/ss/backups")
LOCAL_DIR = ENV("GM_BACKUP_DIR", os.path.join(os.path.dirname(__file__), "backups"))
KEEP_DAYS = 30

def ssh(cmd, timeout=120):
    args = ["ssh", "-n", "-T", "-o", "BatchMode=yes", "-o", "ConnectTimeout=15"]
    if KEY: args += ["-i", KEY]
    args += [TARGET, cmd]
    # Windows OpenSSH hangs when stdout is a captured pipe; use a file.
    out_path = os.path.join(LOCAL_DIR, ".ssh-out.txt")
    os.makedirs(LOCAL_DIR, exist_ok=True)
    with open(out_path, "w") as fh:
        r = subprocess.run(args, stdout=fh, stderr=subprocess.STDOUT,
                           stdin=subprocess.DEVNULL, timeout=timeout)
    out = open(out_path).read()
    if r.returncode != 0:
        raise RuntimeError(f"ssh failed: {out.strip()[:300]}")
    return out

def alert(msg):
    print("ALERT:", msg, flush=True)
    token, ch = ENV("DISCORD_BOT_TOKEN", ""), ENV("DISCORD_GM_STAFF_CHANNEL_ID", "")
    if token and ch:
        ping = ENV("DISCORD_ED_USER_ID", "")
        body = json.dumps({"content": (f"<@{ping}> " if ping else "") + msg,
                           "allowed_mentions": {"parse": [], "users": [ping] if ping else []}}).encode()
        req = urllib.request.Request(f"https://discord.com/api/v10/channels/{ch}/messages",
            data=body, headers={"Authorization": f"Bot {token}", "Content-Type": "application/json"})
        try: urllib.request.urlopen(req, timeout=15)
        except Exception as e: print("alert post failed:", e)

def main():
    stamp = datetime.date.today().isoformat()
    name = f"rpg-{stamp}.db"
    # 1. Online backup on VPS (sqlite backup API, safe while servers run)
    remote_py = (
        "import sqlite3,os; os.makedirs('%s',exist_ok=True); [os.remove('%s/%s'+x) for x in ('','-wal','-shm') if os.path.exists('%s/%s'+x)];"
        "src=sqlite3.connect('file:%s?mode=ro',uri=True);"
        "dst=sqlite3.connect('%s/%s'); src.backup(dst); dst.execute('PRAGMA journal_mode=DELETE'); dst.close(); src.close();"
        "c=sqlite3.connect('file:%s/%s?mode=ro',uri=True);"
        "print(c.execute('PRAGMA integrity_check').fetchone()[0]);"
        "print(c.execute('SELECT COUNT(*) FROM characters').fetchone()[0]);"
        "print(c.execute('SELECT COUNT(*) FROM accounts').fetchone()[0])"
        % (VPS_DIR, VPS_DIR, name, VPS_DIR, name, VPS_DB, VPS_DIR, name, VPS_DIR, name))
    out = ssh("echo " + base64.b64encode(remote_py.encode()).decode() + " | base64 -d | python3").splitlines()
    if not out or out[0].strip() != "ok":
        raise RuntimeError(f"VPS integrity check failed: {out}")
    chars, accounts = out[1].strip(), out[2].strip()
    # 2. Pull off-VPS to PC
    os.makedirs(LOCAL_DIR, exist_ok=True)
    local = os.path.join(LOCAL_DIR, name)
    args = ["scp", "-o", "BatchMode=yes", "-o", "ConnectTimeout=15"]
    if KEY: args += ["-i", KEY]
    args += [f"{TARGET}:{VPS_DIR}/{name}", local]
    r = subprocess.run(args, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True, stdin=subprocess.DEVNULL, timeout=300)
    if r.returncode != 0:
        raise RuntimeError(f"scp pull failed: {r.stderr.strip()[:300]}")
    # 3. Restore test: open the pulled copy read-only, integrity + counts
    c = sqlite3.connect(f"file:{local}?mode=ro", uri=True)
    ok = c.execute("PRAGMA integrity_check").fetchone()[0]
    lchars = c.execute("SELECT COUNT(*) FROM characters").fetchone()[0]
    laccounts = c.execute("SELECT COUNT(*) FROM accounts").fetchone()[0]
    c.close()
    if ok != "ok" or str(lchars) != chars or str(laccounts) != accounts:
        raise RuntimeError(f"restore test mismatch ok={ok} chars={lchars}/{chars} accounts={laccounts}/{accounts}")
    # 4. Retention rolling 30 days, both sides
    cutoff = (datetime.date.today() - datetime.timedelta(days=KEEP_DAYS)).isoformat()
    for f in os.listdir(LOCAL_DIR):
        if f.startswith("rpg-") and f.endswith(".db") and f[4:14] < cutoff:
            os.remove(os.path.join(LOCAL_DIR, f))
    ssh(f"find {VPS_DIR} -name 'rpg-*.db' -mtime +{KEEP_DAYS} -delete")
    print(f"backup ok {name} characters={chars} accounts={accounts} restore-test ok")

if __name__ == "__main__":
    try:
        main()
    except Exception as e:
        alert(f"Nightly rpg.db backup FAILED: {e}")
        sys.exit(1)
