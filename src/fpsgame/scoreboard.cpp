// creation of scoreboard
#include "game.h"
#include "engine.h" // v0.1.25: textureload for the death-window logo
#include "rpg/rpg.h"
#include <map>
#include <string>

extern float gtextscale; //TODO: move to some header file
extern int g3d_gui_buttons();
extern bool g3d_gui_cursor(float &hx, float &hy, void *&cb);

namespace game
{
    VARP(scoreboard2d, 0, 1, 1);
    VARP(showservinfo, 0, 1, 1);
    VARP(showclientnum, 0, 0, 1);
    VARP(showpj, 0, 0, 1);
    VARP(showping, 0, 1, 1);
    VARP(showspectators, 0, 1, 1);
    VARP(highlightscore, 0, 1, 1);
    VARP(showconnecting, 0, 0, 1);

    static inline bool playersort(fpsent *&a, fpsent *&b)
    {
        if((a->state==CS_SPECTATOR) != (b->state==CS_SPECTATOR)) return b->state==CS_SPECTATOR;
        // BG scoreboard order (Ed Dec 29): kills, then damage.
        // vector::sort takes a less-than predicate, not strcmp-style.
        if(a->frags != b->frags) return a->frags > b->frags;
        if(a->totaldamage != b->totaldamage) return a->totaldamage > b->totaldamage;
        if(a->assists != b->assists) return a->assists > b->assists;
        if(a->objectives != b->objectives) return a->objectives > b->objectives;
        return strcmp(a->name, b->name) < 0;
    }

    void getbestplayers(vector<fpsent *> &best)
    {
        loopv(players)
        {
            fpsent *o = players[i];
            if(o->state!=CS_SPECTATOR) best.add(o);
        }
        best.sort(playersort);
        while(best.length()>1 && best.last()->frags < best[0]->frags) best.drop();
    }

    void sortteams(vector<teamscore> &teamscores)
    {
        if(cmode && cmode->hidefrags()) cmode->getteamscores(teamscores);

        loopv(players)
        {
            fpsent *o = players[i];
            teamscore *ts = NULL;
            loopv(teamscores) if(!strcmp(teamscores[i].team, o->team)) { ts = &teamscores[i]; break; }
            if(!ts) teamscores.add(teamscore(o->team, cmode && cmode->hidefrags() ? 0 : o->frags));
            else if(!cmode || !cmode->hidefrags()) ts->score += o->frags;
        }
        teamscores.sort(teamscore::compare);
    }

    void getbestteams(vector<const char *> &best)
    {
        vector<teamscore> teamscores;
        sortteams(teamscores);
        while(teamscores.length()>1 && teamscores.last().score < teamscores[0].score) teamscores.drop();
        loopv(teamscores) best.add(teamscores[i].team);
    }

    /*static*/ vector<scoregroup *> groups;
    static vector<fpsent *> spectators;

    static inline bool scoregroupcmp(scoregroup *&x, scoregroup *&y)
    {
        if(!x->team)
        {
            if(y->team) return 1;
        }
        else if(!y->team) return -1;
        if(x->score > y->score) return -1;
        if(x->score < y->score) return 1;
        if(x->players.length() > y->players.length()) return -1;
        if(x->players.length() < y->players.length()) return 1;
        return x->team && y->team ? strcmp(x->team, y->team) : 0;
    }

    int groupplayers()
    {
        int numgroups = 0;
        spectators.shrink(0);
        loopv(players)
        {
            fpsent *o = players[i];
            if(!showconnecting && !o->name[0]) continue;
            if(o->state==CS_SPECTATOR) { spectators.add(o); continue; }
            const char *team = (m_oneteam || m_teammode) && o->team[0] ? ((o->isInfected())? "infected": o->team) : NULL;
            bool found = false;
            loopj(numgroups)
            {
                scoregroup &g = *groups[j];
                if(team!=g.team && (!team || !g.team || strcmp(team, g.team))) continue;
                if(team && (!cmode || !cmode->hidefrags())) g.score += o->frags;
                g.players.add(o);
                found = true;
            }
            if(found) continue;
            if(numgroups>=groups.length()) groups.add(new scoregroup);
            scoregroup &g = *groups[numgroups++];
            g.team = team;
            if(!team) g.score = 0;
            else if(cmode && cmode->hidefrags()) g.score = cmode->getteamscore(o->team);
            else g.score = o->frags;
            g.players.shrink(0);
            g.players.add(o);
        }
        loopi(numgroups) groups[i]->players.sort(playersort);
        spectators.sort(playersort);
        groups.sort(scoregroupcmp, 0, numgroups);
        return numgroups;
    }

    // BG scoreboard class names (Ed, .46 notes): show the RPG archetype
    // (Magi/Warrior/Ranger) instead of the old FPS class name, because a
    // player's FPS playerclass is not their RPG archetype (4 FPS classes
    // vs 3 RPG classes, and bot FPS classes are assigned independently).
    // Empty archetype (no character row, or an empty stored archetype)
    // falls back to the class derived from the replicated playermodel
    // dir (Dec 29, Ed: bot rows showed the FPS Defense/Stealth/
    // Offense/Medic names). chararchetype() reads the LOCAL DB, which
    // has no row for remote players or BG bots, while playermodel is
    // broadcast (N_INITAI/N_RPG_APPEAR) and bot models are set to
    // match their server archetype (warrior_male_dwarf/ranger_male/
    // wizard_male), so every client derives the same Warrior/Ranger/
    // Magi. FPS class name remains only when the model is unknown,
    // so non-RPG games are unchanged.
    // Cached per name with a 5s refresh: renderscoreboard runs every
    // frame while open, and chararchetype() opens the character DB per
    // call, so an uncached lookup would hammer the DB at intermission.
    struct scorearch { std::string text; int when; };
    const char *scoreboardclassname(fpsent *o)
    {
        static std::map<std::string, scorearch> cache;
        std::map<std::string, scorearch>::iterator it = cache.find(o->name);
        if(it == cache.end() || lastmillis - it->second.when > 5000)
        {
            string arch;
            const char *shown = game::getplayerclassinfo(o).name;
            if(rpg::chararchetype(o->name, arch, sizeof(arch)) && arch[0]) shown = arch;
            else
            {
                const playermodelinfo &mdl = getplayermodelinfo(o);
                const char *frommodel = mdl.ffa ? rpg_classfrommodel(mdl.ffa) : NULL;
                if(frommodel) shown = frommodel;
            }
            scorearch entry; entry.text = shown; entry.when = lastmillis;
            if(it == cache.end()) it = cache.insert(std::make_pair(std::string(o->name), entry)).first;
            else it->second = entry;
        }
        return it->second.text.c_str();
    }

    // Battleground map pretty name (Ed, Nov 10): the real map name for
    // the intermission header. Mirrors the load-screen mapping in
    // client.cpp getbgloadinfo(); unknown maps fall back to the raw
    // map filename so the header never comes up blank.
    const char *bgmapdisplayname()
    {
        const char *mname = getclientmap();
        if(!strcmp(mname, "ctf_twinkeeps_b1")) return "Twin Keeps";
        if(!strcmp(mname, "koth_riverbend_b1")) return "Riverbend";
        if(!strcmp(mname, "tff_craterbattlefield_b1")) return "Crater Battlefield";
        return mname[0] ? mname : "[new map]";
    }


    // Battleground scoreboard (Ed Dec 28 reference): modern Oswald
    // panels, Victory/Defeat header, map/mode/time, Wolf/Raven tables.
    // Available per-player stats today: kills (frags), CTF flag
    // captures (flags), class. Assists/damage/healing/objective captures
    // are NOT tracked/replicated server-side yet, so those columns are
    // omitted rather than invented (flagged for a server-stats lane).
    // Rewards: Embers bank server-side with no client match-total sync,
    // so no rewards panel is shown rather than guessing a number.
    static void renderbgscoreboard(g3d_gui &g)
    {
        int numgroups = groupplayers();
        int wolfscore = cmode ? cmode->getteamscore(TEAM_0) : 0;
        int ravenscore = cmode ? cmode->getteamscore(TEAM_1) : 0;
        bool wolf = isteam(player1->team, TEAM_0);
        const char *mode = m_ctf ? "CAPTURE THE FLAG" : m_koth ? "KING OF THE HILL" : "TEAM FREE-FOR-ALL";
        if(intermission)
        {
            const char *result = wolfscore == ravenscore ? "DRAW" :
                ((wolfscore > ravenscore) == wolf ? "VICTORY" : "DEFEAT");
            g.title(result, wolfscore == ravenscore ? 0xF3F6FA : ((wolfscore > ravenscore) == wolf ? 0x7AB2FF : 0xFF8A93));
        }
        else g.title(mode, 0xF3F6FA);
        int secs = max(maplimit - lastmillis, 0) / 1000;
        if(intermission) g.textfcenter("%s  |  %s  |  %d:%02d", 0xA4B0C2, NULL, bgmapdisplayname(), mode, secs/60, secs%60);
        else g.textfcenter("%s  |  %d:%02d", 0xA4B0C2, NULL, bgmapdisplayname(), secs/60, secs%60);
        g.separator();
        g.pushlist(); // parity: team panels vertical, columns horizontal, cells vertical
        loopk(numgroups)
        {
            scoregroup &sg = *groups[k];
            if(!sg.team) continue;
            bool iswolf = isteam(sg.team, TEAM_0);
            g.pushlist(); // vertical team panel
            g.background(iswolf ? 0x163A70 : 0x691922);
            g.textf("%s   %d", 0xF3F6FA, NULL, iswolf ? "WOLF" : "RAVEN", iswolf ? wolfscore : ravenscore);
            g.pushlist(); // horizontal columns
            // CLASS column
            g.pushlist(); g.strut(7); g.text("CLASS", 0xA4B0C2);
            loopv(sg.players) { fpsent *o = sg.players[i]; if(o==player1) { g.pushlist(); g.background(0x3A4456); } g.textf("%s", 0xA4B0C2, NULL, scoreboardclassname(o)); if(o==player1) g.poplist(); }
            g.poplist();
            g.space(1);
            // NAME column
            g.pushlist(); g.strut(14); g.text("NAME", 0xA4B0C2);
            loopv(sg.players) { fpsent *o = sg.players[i]; if(o==player1) { g.pushlist(); g.background(0x3A4456); } g.textf(o==player1 ? "> %s" : "%s", o==player1 ? 0xFFB060 : (o->state==CS_DEAD ? 0x606060 : 0xF3F6FA), NULL, o->name); if(o==player1) g.poplist(); }
            g.poplist();
            g.space(1);
            // K column
            g.pushlist(); g.strut(4); g.text("K", 0xA4B0C2);
            loopv(sg.players) { fpsent *o = sg.players[i]; if(o==player1) { g.pushlist(); g.background(0x3A4456); } g.textf("%d", 0xF3F6FA, NULL, o->frags); if(o==player1) g.poplist(); }
            g.poplist();
            if(m_ctf)
            {
                g.space(1);
                g.pushlist(); g.strut(8); g.text("CAPTURES", 0xA4B0C2);
                loopv(sg.players) { fpsent *o = sg.players[i]; if(o==player1) { g.pushlist(); g.background(0x3A4456); } g.textf("%d", 0xF3F6FA, NULL, o->flags); if(o==player1) g.poplist(); }
                g.poplist();
            }
            g.poplist(); // columns
            g.poplist(); // team panel
            g.space(1);
        }
        g.poplist();
        if(intermission)
        {
            int bret = g.buttoncenter("Leave", 0xF3F6FA, "action");
            if(bret & (G3D_UP|G3D_DOWN)) executestr("bgleave");
        }
    }

    void renderscoreboard(g3d_gui &g, bool firstpass)
    {
        // v0.1.24: clean digital font instead of the default blackletter face
        pushfont();
        setfont("oswald");
        // Side padding inside the measured box (2 FONTW each side):
        // adjustscale() fits the measured width to the screen, and
        // with no engine skin margins in play (guimenuskindisabled()
        // reads the stale last menu, an RPG noskin window) the two
        // team columns fitted edge-to-edge at 1024x768 -- ping/team
        // at x=0, class column at the right edge (.221 intermission
        // shots). The wrap adds a horizontal list + a vertical
        // content list, so every existing list keeps its orientation
        // (depth parity +2) and the fit now includes the padding.
        g.pushlist();
        g.space(2);
        g.pushlist();
        if(m_ctf || m_koth || m_tff)
        {
            renderbgscoreboard(g);
            g.poplist();
            g.space(2);
            g.poplist();
            popfont();
            return;
        }
        const ENetAddress *address = connectedpeer();
        if(showservinfo && address)
        {
            if(servinfo[0]) g.titlef("%.25s", 0xFFFF80, NULL, servinfo);
            else if(connectname && connectname[0]) g.titlef("%s:%d", 0xFFFF80, NULL, connectname, address->port);
        }
     
        g.pushlist();
        g.spring();
        // Battleground intermission (Ed, Nov 10): the header shows just
        // the map's real name, centered across the top — not the mode,
        // not the map filename, not the word "intermission". The pretty
        // name comes from bgmapdisplayname() below (Twin Keeps / Riverbend /
        // Crater Battlefield). Other scoreboards keep the old header.
        if(intermission && (m_ctf || m_koth || m_tff))
        {
            g.text(bgmapdisplayname(), 0xFFFF80);
        }
        else
        {
        g.text(server::modename(gamemode), 0xFFFF80);
        g.separator();
        const char *mname = getclientmap();
        g.text(mname[0] ? mname : "[new map]", 0xFFFF80);
        extern int gamespeed;
        if(gamespeed != 100) { g.separator(); g.textf("%d.%02dx", 0xFFFF80, NULL, gamespeed/100, gamespeed%100); }
        if(m_timed && mname[0] && (maplimit >= 0 || intermission))
        {
            g.separator();
            if(intermission) g.text("intermission", 0xFFFF80);
            else
            {
                int secs = max(maplimit-lastmillis, 0)/1000, mins = secs/60;
                secs %= 60;
                g.pushlist();
                g.strut(mins >= 10 ? 4.5f : 3.5f);
                g.textf("%d:%02d", 0xFFFF80, NULL, mins, secs);
                g.poplist();
            }
        }
        if(ispaused()) { g.separator(); g.text("paused", 0xFFFF80); }
        }
        g.spring();
        g.poplist();

        extern int spawnwait;
        // v0.1.24: on RPG maps the respawn timer is the 10s death window
        // countdown, not spawnwait, so the Tab scoreboard shows the same
        // number the death window counts down from.
        float spawnms = rpg::mapactive(getclientmap()) ? float(10 - (lastmillis-player1->lastpain)/1000)
                                                       : float(cmode? cmode->respawnmillis(player1): spawnwait-float(lastmillis-player1->lastpain))/1000.f;
        if(player1->state==CS_DEAD && spawnms>0.f)
        {
            //g.separator();
            g.titlef("spawn in %.1f", 0xFFFF80, NULL, spawnms);
        }

        g.separator();

        int numgroups = groupplayers();
        loopk(numgroups)
        {
            if((k%2)==0) g.pushlist(); // horizontal

            scoregroup &sg = *groups[k];
            int bgcolor = sg.team && m_teammode && strcmp(sg.team, "infected") ? (!strcmp(sg.team, TEAM_0) ? 0x3030C0 : 0xC03030) : 0,
                fgcolor = 0xFFFF80;

            g.pushlist(); // vertical
            g.pushlist(); // horizontal

            #define loopscoregroup(o, b) \
                loopv(sg.players) \
                { \
                    fpsent *o = sg.players[i]; \
                    b; \
                }


            if(sg.team && m_teammode)
            {
                g.pushlist(); // vertical

                if(sg.score>=10000) g.textf("%s: WIN", fgcolor, NULL, sg.team);
                else g.textf("%s: %d", fgcolor, NULL, sg.team, sg.score);

                g.pushlist(); // horizontal
            }

            if(!cmode || !cmode->hidefrags())
            {
                g.pushlist();
                g.strut(7);
                g.text("frags", fgcolor);
                loopscoregroup(o, g.textf("%d", 0xFFFFDD, NULL, o->frags));
                g.poplist();
            }

            if(multiplayer(false) || demoplayback)
            {
                if(showpj)
                {
                    g.pushlist();
                    g.strut(6);
                    g.text("pj", fgcolor);
                    loopscoregroup(o,
                    {
                        if(o->state==CS_LAGGED) g.text("LAG", 0xFFFFDD);
                        else g.textf("%d", 0xFFFFDD, NULL, o->plag);
                    });
                    g.poplist();
                }

                if(showping)
                {
                    g.pushlist();
                    g.text("ping", fgcolor);
                    g.strut(6);
                    loopscoregroup(o,
                    {
                        fpsent *p = o->ownernum >= 0 ? getclient(o->ownernum) : o;
                        if(!p) p = o;
                        if(!showpj && p->state==CS_LAGGED) g.text("LAG", 0xFFFFDD);
                        else g.textf("%d", 0xFFFFDD, NULL, p->ping);
                    });
                    g.poplist();
                }
            }

            g.pushlist();
            g.text("name", fgcolor);
            g.strut(10);
            string playername;
            loopscoregroup(o,
            {
                int status = o->state!=CS_DEAD ? 0xFFFFDD : 0x606060;
                int privColor = getPrivilegeColor(o->privilege);
                if(privColor != -1)
                {
                    status = privColor;
                    if(o->state==CS_DEAD) status = (status>>1)&0x7F7F7F;
                }
                g.pushlist();
                    formatstring(playername)("\f-%s", o->name); // Scoreboard shows plain names: no bot [cn] tags (Ed, .46 note 6). colorname() elsewhere is unchanged, so chat disambiguation keeps its suffixes.
                    g.text(playername, status, NULL, 17);

                    g.strut(0.5);

                    gtextscale /= 1.5;
                        //g.textf("<none>", 0xFFFFDD, NULL, 10); //TODO: clantag
                        if (m_classes)
                        {
                            g.textf("%s", 0xFFFFDD, NULL, scoreboardclassname(o));
                        }
                    gtextscale *= 1.5;
                g.poplist();
            });
            g.poplist();


            if(showclientnum || player1->privilege>=PRIV_MASTER)
            {
                g.space(1);
                g.pushlist();
                g.text("cn", fgcolor);
                loopscoregroup(o, g.textf("%d", 0xFFFFDD, NULL, o->clientnum));
                g.poplist();
            }

            if(sg.team && m_teammode)
            {
                g.poplist(); // horizontal
                g.poplist(); // vertical
            }

            g.poplist(); // horizontal
            g.poplist(); // vertical

            if(k+1<numgroups && (k+1)%2) g.space(2);
            else g.poplist(); // horizontal
        }

        if(showspectators && spectators.length())
        {
            if(showclientnum || player1->privilege>=PRIV_MASTER)
            {
                g.pushlist();

                g.pushlist();
                g.text("spectator", 0xFFFF80, " ");
                loopv(spectators)
                {
                    fpsent *o = spectators[i];
                    int status = 0xFFFFDD;
                    if(o->privilege) status = o->privilege>=PRIV_ADMIN ? 0xFF8000 : 0x40FF80;
                    if(o==player1 && highlightscore)
                    {
                        g.pushlist();
                        g.background(0x808080, 3);
                    }
                    g.text(colorname(o), status, "spectator");
                    if(o==player1 && highlightscore) g.poplist();
                }
                g.poplist();

                g.space(1);
                g.pushlist();
                g.text("cn", 0xFFFF80);
                loopv(spectators) g.textf("%d", 0xFFFFDD, NULL, spectators[i]->clientnum);
                g.poplist();

                g.poplist();
            }
            else
            {
                g.textf("%d spectator%s", 0xFFFF80, " ", spectators.length(), spectators.length()!=1 ? "s" : "");
                loopv(spectators)
                {
                    if((i%3)==0)
                    {
                        g.pushlist();
                        g.text("", 0xFFFFDD, "spectator");
                    }
                    fpsent *o = spectators[i];
                    int status = 0xFFFFDD;
                    if(o->privilege) status = o->privilege>=PRIV_ADMIN ? 0xFF8000 : 0x40FF80;
                    if(o==player1 && highlightscore)
                    {
                        g.pushlist();
                        g.background(0x808080);
                    }
                    g.text(colorname(o), status);
                    if(o==player1 && highlightscore) g.poplist();
                    if(i+1<spectators.length() && (i+1)%3) g.space(1);
                    else g.poplist();
                }
            }
        }
        g.poplist(); // vertical content list (side-padding wrap above)
        g.space(2);
        g.poplist(); // horizontal padding wrap
        popfont(); // restore font (scoreboard used digital)
    }

    struct scoreboardgui : g3d_callback
    {
        bool showing;
        vec menupos;
        int menustart;

        scoreboardgui() : showing(false) {}

        void show(bool on)
        {
            if(!showing && on)
            {
                menupos = menuinfrontofplayer();
                menustart = starttime();
            }
            showing = on;
        }

        void gui(g3d_gui &g, bool firstpass)
        {
            g.start(menustart, 0.03f, NULL, intermission && (m_ctf || m_koth || m_tff));
            renderscoreboard(g, firstpass);
            g.end();
        }

        void render()
        {
            // BG modes: the scoreboard is the custom full-screen 2D
            // overlay in fps.cpp (drawbgscoreboard2d, Ed Dec 28
            // reference layout over dimmed loadscreen art, default
            // HUD hidden). The g3d board stays for non-BG modes.
            if(showing && !(m_ctf || m_koth || m_tff)) g3d_addgui(this, menupos, (scoreboard2d ? GUI_FORCE_2D : GUI_2D | GUI_FOLLOW) | GUI_BOTTOM);
        }

    } scoreboard;

    // v0.1.24: Diablo-style death window. Replaces the scoreboard-on-death
    // on RPG maps (deathstate/client no longer call showscores there).
    // Big "YOU HAVE DIED." title over the red vignette (drawn in
    // drawrpghud), a 10s countdown during which Respawn is shown greyed
    // and NOT clickable, then a Respawn button that calls the existing
    // respawn() (location logic untouched). No "Exit to Menu" by design.
    // The Tab scoreboard is untouched and still works separately.
    struct deathgui : g3d_callback
    {
        vec menupos;

        void gui(g3d_gui &g, bool firstpass)
        {
            if(player1->state != CS_DEAD || intermission || !rpg::mapactive(getclientmap())) return;
            // allowinput=true so the cursor appears and the button is clickable
            g.start(player1->lastpain, 0.03f, NULL, true);
            // v0.1.25 (item 5): game logo above the title (Ed: swap the knife
            // for the games logo). Note: the death window code never had a
            // knife texture - the dagger in Ed's screenshot is the killer
            // Puglin's weapon in the death-camera view overlapping the
            // window. The logo is therefore added to the window itself,
            // prominently, where Ed asked for it. Title, countdown, Respawn
            // button and red vignette are unchanged.
            // v0.1.27 (item 8): the whole column is centered as a group.
            // title() already centers, but image/text/button left-align
            // at the box edge, which put the logo and the countdown
            // lines right of center in Ed's screenshot. Centered
            // variants (g3d_gui imagecenter/textcenter/buttoncenter)
            // fix the logo, the countdown lines and the Respawn button;
            // the title was already centered and is unchanged.
            Texture *logo = textureload("packages/ui/rpg/menu/logo.png", 3);
            if(logo) g.imagecenter(logo, 2.5f, false);
            g.title("YOU HAVE DIED.", 0xFF2020);
            // KOTH (Ed, Dec 25): 5s respawn at team base, same death
            // window style; world death stays 10s. Ceil so the
            // count reads 5..1 and the button opens at 5s, matching
            // the server gate; display only, never self-respawns.
            int waitms = m_koth ? 5000 : 10000;
            int remainms = waitms - (lastmillis - player1->lastpain);
            int remain = remainms > 0 ? (remainms + 999)/1000 : 0;
            if(remain > 0)
            {
                // KOTH count is drawn once, on the vignette in
                // fps.cpp drawrpghud; no duplicate line here.
                if(!m_koth) g.textfcenter("Respawn in %d...", 0xFFFFDD, NULL, remain);
                g.textcenter("Respawn", 0x808080);
            }
            else
            {
                g.textcenter("Your journey is not over yet.", 0xFFFFDD);
                int bret = g.buttoncenter("Respawn", 0xFFFFFF, "action");
                // Dec 27: a click anywhere on the death window respawns,
                // not only on the Respawn text row. The virtual GUI cursor
                // starts at screen centre behind the logo and its row hit
                // proved unreliable in Scout play (9+ dead clicks across
                // fix7-fix14 while hover showed the row), so the whole
                // window is the button once the countdown ends.
                float hx = 0, hy = 0; void *cb = NULL;
                bool winclick = !firstpass && (::g3d_gui_buttons()&(G3D_UP|G3D_DOWN)) &&
                                ::g3d_gui_cursor(hx, hy, cb) && cb == (void*)this;
                if((bret&(G3D_UP|G3D_DOWN)) || winclick)
                { conoutf("rpg: respawn button clicked"); respawn(); }
            }
            g.end();
        }

        void render()
        {
            if(player1->state == CS_DEAD && !intermission && rpg::mapactive(getclientmap()))
            {
                menupos = menuinfrontofplayer();
                g3d_addgui(this, menupos, GUI_FORCE_2D);
            }
        }
    } deathwindow;

    void g3d_gamemenus()
    {
        scoreboard.render();
        deathwindow.render();
    }

    bool bgscoreboardopen() { return scoreboard.showing && (m_ctf || m_koth || m_tff); }

    VARFN(scoreboard, showscoreboard, 0, 0, 1, scoreboard.show(showscoreboard!=0));

    void showscores(bool on)
    {
        showscoreboard = on ? 1 : 0;
        scoreboard.show(on);
    }
    ICOMMAND(showscores, "D", (int *down), showscores(*down!=0));
}

