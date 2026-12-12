# Shattered Shield GM Jarvis support (Phase 1)

Support icon in game (below minimap) opens the GM Jarvis window.
Question or Bug Report creates a ticket. The bot answers from game data
(quests/items/abilities/news/FAQ, source named), verifies bug reports
against server logs + snapshot (verified / not seen / needs Ed), runs
whitelist assists only (unstuck to village, quest refresh), and
escalates to Discord: public #gm-help for offline questions, private
staff channel thread per ticket, urgent ping to Ed, routine digest.

## Hosting: Ed's PC, outbound only (Dec 12)

Bot hosts on the PC that formerly ran the masters. No inbound path
through CGNAT; everything is outbound from the PC:

1. PC -> Discord API (bot token on PC only, never in client/VPS).
2. PC -> VPS SSH reverse tunnel:
   `ssh -N -R 17171:127.0.0.1:17171 root@135.126.196.208`
   Game servers on the VPS connect to VPS localhost:17171 and reach
   the PC bot through the tunnel. Shared secret in every packet.
3. PC -> VPS SSH log pull: bot runs journalctl on the VPS over SSH
   (GM_SSH_TARGET) when verifying a ticket.

Fallback: PC/bot down = game servers queue tickets in memory (bounded
100/server), tell the player support is delayed, flush on reconnect.
Discord #gm-help is unavailable while the PC is off; urgent pings wait.
That is the accepted Phase 1 trade for PC hosting.

Reuse evaluation: sauerworld-irc pattern adopted (separate bridge
process, token/channel from env, never in game). spaghettimod /
spaghettimod-assorted evaluated, not ported: it strips CubeScript and
binds the whole C++ engine to Lua (heavy, stale for this fork); only
the server-side-module idea carries over. No Rich Presence (cannot
carry chat). No Discord code existed in this fork.

## Ed setup steps (exact)

1. discord.com/developers/applications -> New Application
   "Shattered Shield GM" -> Bot -> Add Bot -> Public Bot OFF.
2. Reset Token, copy it. It goes only into the PC env file below.
   Never chat/git/email. Leaked = Reset Token kills it.
3. OAuth2 URL Generator: scopes bot, permissions: View Channel,
   Send Messages, Send Messages in Threads, Create Public Threads,
   Read Message History, Manage Threads. Invite to your server.
4. Create public #gm-help and private #gm-staff (staff only).
   Bot needs access to both.
5. Developer Mode on (Settings > Advanced), right-click copy IDs:
   server, #gm-help, #gm-staff, your user ID.
6. On PC, fill gm.env from gm.env.example (token + IDs + secret),
   run start-gm-bot.ps1. It starts bot + reverse tunnel, restarts
   on failure via scheduled task SS-GM-Bot.
7. Smoke test: in #gm-help type `!gm how do I create a clan`;
   in game click support icon, send a bug report; staff thread
   appears in #gm-staff; reply in thread; reply shows in game.
   Type `close` in the thread to close.

## VPS side

Game servers need env: GM_SHARED_SECRET (same as PC), GM_SERVER_NAME
(world/bg1..bg6), GM_BRIDGE_PORT=17171. Set in each systemd unit
Environment= lines at package/deploy time. No new public port:
17171 binds VPS localhost via the tunnel only.

## Mock proof (no token)

`python gm_bot.py` with no DISCORD_BOT_TOKEN records Discord posts
in sqlite outbox and prints them. tests in test_gm_bot.py.
