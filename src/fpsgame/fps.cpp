#include "game.h"
#include "diaglog.h"
#include "rpg/rpg.h"
#include "rpg/events.h" // Chat Phase B: EV_CHAT_MESSAGE
#include "rpg/stats.h"
#include "rpg/abilities.h"
#include "rpg/envdamage.h" // breath meter tuning (Dec 26): warn threshold + display extrapolation
#include "rpg/items.h"
#include "engine.h"
#include "ui_frame.h"
#include "version.h"

extern float gtextscale;   // rendertext.cpp: current HUD text scale (save/restore in rpg_hudtext)

namespace game
{
    bool intermission = false;
    int maptime = 0, maprealtime = 0, maplimit = -1;
    // Battlegrounds (v0.1.40): queue/start countdown ends (lastmillis;
    // 0 = inactive), queue mode, prev map/mode for the Abbott return spawn.
    int bgqueue_until = 0, bgqueue_mode = 0, bgstart_until = 0, bgprevmode = 0;
    // Battlegrounds (v0.1.41): Cancel button state. cancel_sent blocks
    // double-sends for the current queue (re-armed by N_BG_QUEUE).
    bool bgqueue_cancel_sent = false;
    // FIX (queue mouse, Dec 13): the battleground queue no longer
    // frees the OS cursor. Freeing it showed the native pointer
    // alongside the in-game RPG cursor, starting from a different
    // spot, so clicks landed where the other pointer was and nothing
    // could be clicked reliably. The queue overlay's Cancel button
    // now hit-tests the in-game cursor like every other RPG click,
    // and the mouse stays grabbed (relative mode, OS pointer hidden)
    // for the whole queue. freezecursor() is therefore only the
    // Phase 4 freed-OS-cursor HUD condition: while a Lua HUD frame
    // is active with no panel open (ui_frame::hud_free_cursor), the
    // focus-gain handler must not re-grab the cursor, and the SDL
    // motion handler drives the virtual cursor from the absolute
    // pointer position (see main.cpp).
    bool freezecursor() { return ui_frame::hud_free_cursor(); }
    string bgprevmap;
    int respawnent = -1;
    int lasthit = 0, lastspawnattempt = 0;

    int following = -1, followdir = 0;
    int pmillis = 0;

    fpsent *player1 = NULL;         // our client
    vector<fpsent *> players;       // other clients
    // Mining client state (Dec 29, protocol 291; client.cpp): node
    // sync/swing/skill cache + nearest-NPC-vs-vein decision, shared
    // with render.cpp. Declared here rather than game.h (server lane
    // owns that file this round); definitions in client.cpp.
    void rpg_gather_nearestboth(int &npcidx, float &npcdist, int &nodeidx, float &nodedist);
    const char *rpg_gather_nodename(int idx);
    bool rpg_gather_mining(int cn, int &startms, int &durationms, int &nodeidx);
    bool rpg_gather_skillget(int skill, int &xp, int &level);
    bool rpg_gather_collidepush(float px, float py, float pfeet, float phead, float pradius, float &outx, float &outy);
    int savedammo[NUMWEAPS];

    bool clientoption(const char *arg) { return false; }

    SVAR(TEAM_1_NAME, TEAM_0);
    SVAR(TEAM_2_NAME, TEAM_1);
    VAR(MAX_NAME_LENGTH, MAXNAMELEN, MAXNAMELEN, MAXNAMELEN);

    void taunt()
    {
        if(player1->state!=CS_ALIVE || player1->physstate<PHYS_SLOPE) return;
        if(lastmillis-player1->lasttaunt<1000) return;
        player1->lasttaunt = lastmillis;
        addmsg(N_TAUNT, "rc", player1);
    }
    COMMAND(taunt, "");

    ICOMMAND(getfollow, "", (),
    {
        fpsent *f = followingplayer();
        intret(f ? f->clientnum : -1);
    });

    void follow(char *arg)
    {
        if(arg[0] ? player1->state==CS_SPECTATOR : following>=0)
        {
            following = arg[0] ? parseplayer(arg) : -1;
            if(following==player1->clientnum) following = -1;
            followdir = 0;
            conoutf("follow %s", following>=0 ? "on" : "off");
            if(following >= 0) setisburning(getclient(following)->onfire!=0, true);
        }
    }
    COMMAND(follow, "s");

    void nextfollow(int dir)
    {
        if(player1->state!=CS_SPECTATOR || clients.empty())
        {
            stopfollowing();
            return;
        }
        int cur = following >= 0 ? following : (dir < 0 ? clients.length() - 1 : 0);
        loopv(clients)
        {
            cur = (cur + dir + clients.length()) % clients.length();
            if(clients[cur] && clients[cur]->state!=CS_SPECTATOR)
            {
                if(following<0) conoutf("follow on");
                following = cur;
                followdir = dir;
                setisburning(getclient(following)->onfire!=0, true);
                return;
            }
        }
        stopfollowing();
    }
    ICOMMAND(nextfollow, "i", (int *dir), nextfollow(*dir < 0 ? -1 : 1));

    uint binomialCoef(uint n, uint const k)
    {
        uint r = 1;
        if(k > n) return 0;
        for(uint d = 1; d <= k; d++)
        {
            r *= n--;
            r /= d;
        }

        return r;
    }

    bool inputenabled = true;

    struct CutsceneCamera
    {
        int id;
        vec o;
        float weight;
    };

    struct Cutscene
    {
        int id;
        const char *name;
        bool computed;
        int startTime;
        float timePerPoint;
        vector<CutsceneCamera *> cameras;
        vector<vec> computedPoints;

        Cutscene() : id(-1), name(NULL), computed(false), startTime(-1), timePerPoint(3000), cameras(), computedPoints() {}

        ~Cutscene()
        {
            DELETEA(name);
        }
    };

    static inline bool sortCutsceneCamerasFunction(CutsceneCamera *&c1, CutsceneCamera *&c2)
    {
        return c1->id > c2->id;
    }

    vec getComputedPointIndexed(Cutscene *cs, uint index)
    {
        return cs->computedPoints[index % cs->computedPoints.length()];
    }

    FVAR(cutscenePrecision, 0.f, 100.f, 100.f);

    float bernsteinposition(float value, int currentelement, float position, int elementcount, float weight)
    {
        if(position >= 1.0f) position= 0.999f;

        // bonomial coefficient
        uint coef = binomialCoef(elementcount, currentelement);

        return coef
                * pow(position, currentelement)
                * pow((1-position), (elementcount-currentelement)) // interpolation value1
                * value // actual value
                * weight; // weight
    }

    vec calculatePosition(Cutscene *cs, float position)
    {
        // computed point
        vec finished_point;

        int elementCount = cs->cameras.length()-1;

        // the number of camera points given
        loopi(elementCount+1)
        {
            // compute bezier coordinates using bernstein polynoms
            finished_point.x += bernsteinposition(cs->cameras[i]->o.x, i, position, elementCount, cs->cameras[i]->weight);
            finished_point.y += bernsteinposition(cs->cameras[i]->o.y, i, position, elementCount, cs->cameras[i]->weight);
            finished_point.z += bernsteinposition(cs->cameras[i]->o.z, i, position, elementCount, cs->cameras[i]->weight);
        }

        return finished_point;
    }
    
    void calculateCurveBernsteinPolynom(Cutscene *cs)
    {
        // Calculate precision
        float fStep = 1.0f / cutscenePrecision;

        cs->computedPoints.shrink(0);

        // go along our curve in fPos steps
        for (float fPos = 0.0f; fPos <= 1.0f; fPos += fStep)
        {
            // add computed point
            vec point = calculatePosition(cs, fPos);
            cs->computedPoints.add(point);
        }

        cs->computed = true;
    }

    vector <Cutscene> cutscenes;

    void resetCutscenes()
    {
        cutscenes.shrink(0);
    }
    COMMAND(resetCutscenes, "");

    void defineCutscene(int *id, const char *name)
    {
        Cutscene &cs = cutscenes.add();
        cs.id = *id;
        cs.name = newstring(name);
    }
    COMMAND(defineCutscene, "is");

    void recomputeCutscenes()
    {
        vector<extentity *> &ents = entities::getents();

        loopv(cutscenes)
        {
            cutscenes[i].cameras.shrink(0);
            cutscenes[i].computed = false;
        }

        loopv(ents)
        {
            if(ents[i]->type == CAMERA)
            {
                loopvj(cutscenes)
                {
                    if(cutscenes[j].id == ents[i]->attr1)
                    {
                        CutsceneCamera *c = new CutsceneCamera;
                        c->id = ents[i]->attr2;
                        c->o = ents[i]->o;
                        c->weight = 1.0f;
                        cutscenes[j].cameras.add(c);
                        break;
                    }
                }
            }
        }

        loopv(cutscenes)
        {
            cutscenes[i].cameras.sort(sortCutsceneCamerasFunction);
            calculateCurveBernsteinPolynom(&cutscenes[i]);
        }
    }
    COMMAND(recomputeCutscenes, "");

    VAR(currentCutscene, -1, -1, __INT_MAX__);
    VAR(dbgcutscenes, 0, 0, 1);

    void drawCutscenePaths()
    {
        loopv(cutscenes)
        {
            Cutscene &cs = cutscenes[i];

            if(!cs.computed) recomputeCutscenes();

            vec lastPos; bool haveLastPos = false;
            loopvj(cs.computedPoints)
            {
                if(!haveLastPos)
                {
                    haveLastPos = true;
                }
                else
                {
                    particle_flare(lastPos, cs.computedPoints[j], 0, PART_DEBUG_LINE, j % 2 == 0 ? 0x00AA00 : 0xAA0000, 1.f);
                }
                lastPos = cs.computedPoints[j];
            }
        }
    }

    void updateCutsceneCamera()
    {
        if(dbgcutscenes) drawCutscenePaths();
        if(!cutscenes.inrange(currentCutscene)) return;

        Cutscene &cs = cutscenes[currentCutscene];

        if(!cs.computed) recomputeCutscenes();

        if(cs.startTime < 0) cs.startTime = totalmillis;
        int elapsedTime = totalmillis - cs.startTime;
        float progress = float(elapsedTime)/(float(cs.timePerPoint)/cutscenePrecision);
        int pointIndex = floor(progress);

        if(pointIndex + 1 >= cs.computedPoints.length())
        {
            defformatstring(cutsceneFinishName)("cutscene_finished_%i", currentCutscene);
            currentCutscene = -1;
            cs.startTime = -1;
            if(identexists(cutsceneFinishName)) execute(cutsceneFinishName);
            if(identexists("cutscene_finished")) execute("cutscene_finished");
            return;
        }

        float currentPointProgress = progress - float(pointIndex);

        vec currentPosition = cs.computedPoints[pointIndex];
        vec nextPosition = cs.computedPoints[pointIndex+1];

        vec delta (nextPosition);
        delta.sub(currentPosition);

        float yaw, pitch;
        vectoyawpitch( delta, yaw, pitch);

        delta.mul(currentPointProgress);

        //TODO: create camera entity if player is in first person
        camera1->o = currentPosition.add(delta);
        camera1->yaw = yaw;
        camera1->pitch = pitch;
    }

    ICOMMAND(iszombiegame, "", (), intret(m_sp||m_survival));
    ICOMMAND(isbattleground, "", (), intret(m_ctf||m_koth||m_tff));
    // Town zone (Nov 18): the village / quest-givers area of rpg_01.
    // Bounds cover the spawn, the board, and every quest-giver NPC
    // (Abbott, Blasque, Maren, Tomas, Corvin, Glimmer). The giants
    // clearing (Y 3400+) is well outside it. Only true on an RPG map,
    // so battlegrounds never count as town.
    ICOMMAND(isintown, "", (), intret(rpg::mapactive(getclientmap()) && player1 && player1->o.x >= 1000.0f && player1->o.x <= 2400.0f && player1->o.y >= 1800.0f && player1->o.y <= 2800.0f));
    // Forest zone (Nov 18): the woods south of town, the cave path,
    // and the giants clearing (Y 3400+). Same X span as town, Y from
    // the town boundary (2800) to the map edge. Only true on an RPG
    // map, so battlegrounds never count as forest.
    ICOMMAND(isforest, "", (), intret(rpg::mapactive(getclientmap()) && player1 && player1->o.x >= 1000.0f && player1->o.x <= 2400.0f && player1->o.y > 2800.0f && player1->o.y <= 4096.0f));

    VAR(dbgisinfected, 0, 0, 1);
    bool isinfected()
    {
        return dbgisinfected || hudplayer()->isInfected();
    }
    bool ismoving(bool move, bool strafe) { return (move && player1->move!=0) || (strafe && player1->strafe!=0); }

    SVARP(voicedir, "male");

    struct RadioSound
    {
        string name;
        string path;
        string text;
    };

    vector<RadioSound *> radioSounds;

    void registerRadioSound(const char *name, const char *path, const char *text)
    {
        RadioSound *sound = new RadioSound();
        copystring(sound->name, name);
        copystring(sound->path, path);
        copystring(sound->text, text);
        radioSounds.add(sound);
    }

    void unRegisterRadioSound(const char *name)
    {
        loopv(radioSounds)
        {
            if(0 == strcmp(name, radioSounds[i]->name))
            {
                radioSounds.remove(i);
                break;
            }
        }
    }

    const RadioSound *getRadioSound(const char *name)
    {
        loopv(radioSounds)
        {
            if(0 == strcmp(name, radioSounds[i]->name))
            {
                return radioSounds[i];
            }
        }

        return NULL;
    }

    void sayradio(char *s, bool teamonly = false, fpsent *speaker = NULL)
    {
        if (speaker == player1) return;

        string soundName;

        if(!speaker)
        {
            formatstring(soundName)("%s.%s", voicedir, s);
        }
        else
        {
            copystring(soundName, s);
        }

        const RadioSound *sound = getRadioSound(soundName);
        if(!sound) return;

        playsoundname(sound->path /*, speaker != NULL ? &speaker->o : NULL*/);

        if (speaker == NULL)
        {
            defformatstring(text)("%s", sound->text);
            if(!teamonly)
            {
                toserver(text);
            }
            else
            {
                sayteam(text);
            }

            addmsg(teamonly ? N_RADIOTEAM: N_RADIOALL, "rs", soundName);
        }
    }

    ICOMMAND(radioregister, "sss", (const char *name, const char *path, const char *text), registerRadioSound(name, path, text));
    ICOMMAND(radioall, "s", (char *s), sayradio(s));
    ICOMMAND(radioteam, "s", (char *s), sayradio(s, true));

    void applyeffect(fpsent *d, int item)
    {
        const char *iname = NULL;
        const playerclassinfo &pci = game::getplayerclassinfo(d);

        switch (item)
        {
            case BA_AMMO:
                loopi(WEAPONS_PER_CLASS) d->ammo[pci.weap[i]] = min(d->ammo[pci.weap[i]] + GUN_AMMO_MAX(pci.weap[i])/2, GUN_AMMO_MAX(pci.weap[i]));
                iname = "$ Ammo $";
                break;

            case BA_AMMOD:
                loopi(WEAPONS_PER_CLASS) d->ammo[pci.weap[i]] = GUN_AMMO_MAX(pci.weap[i]);
                iname = "$ Double Ammo $";
                break;

            case BA_HEALTH:
                d->health = min(d->health + d->maxhealth/2, d->maxhealth);
                iname = "$ Heatlh $";
                break;
            case BA_HEALTHD:
                d->health = d->maxhealth;
                iname = "$ Double Heatlh $";
                break;

            case BA_ARMOURG:
            case BA_ARMOURY:
                iname = (item==BA_ARMOURY)? "$ Yellow Armour $": "$ Green Armour $";
                d->armourtype = (item==BA_ARMOURY)? A_YELLOW: A_GREEN;
                d->armour = (item==BA_ARMOURY)? 200: 100;
                break;

            case BA_QUAD:
            case BA_QUADD:
                iname = (item==BA_QUADD)? "$ Double Quad $": "$ Quad $";
                d->quadmillis = (item==BA_QUADD)? 60000: 30000;
                break;

            case BA_SUPPORT:
            case BA_SUPPORTD:
                iname = (item==BA_SUPPORTD)? "$ Double Support $": "$ Support $";
                break;

            case BA_DAMAGE:
                iname = "$ Damage +10% $";
                break;
            case BA_EXTRALIFE:
                iname = "$ Extra Life banked $";
                break;
            case BA_QUADR:
                iname = "$ Quad armed for next round $";
                d->quadmillis = 30000;
                break;
        }

        if(!iname) iname = "$ <INVALID> $";

        particle_textcopy(d->abovehead(), iname, PART_TEXT, 3000, 0x007755, 4.0f, -8);
    }

    void applyitem(fpsent *d, int item)
    {
        switch (item)
        {
            case BA_AMMO:
            {
                const playerclassinfo &pci = game::getplayerclassinfo(d);
                loopi(WEAPONS_PER_CLASS) d->ammo[pci.weap[i]] = min(d->ammo[pci.weap[i]] + GUN_AMMO_MAX(pci.weap[i])/2, GUN_AMMO_MAX(pci.weap[i]));
                break;
            }
            case BA_AMMOD:
            {
                const playerclassinfo &pci = game::getplayerclassinfo(d);
                loopi(WEAPONS_PER_CLASS) d->ammo[pci.weap[i]] = GUN_AMMO_MAX(pci.weap[i]);
                break;
            }

            case BA_HEALTH:
                d->health = min(d->health + d->maxhealth/2, d->maxhealth);
                break;
            case BA_HEALTHD:
                d->health = d->maxhealth;
                break;

            case BA_ARMOURG:
            case BA_ARMOURY:
                d->armourtype = (item==BA_ARMOURY)? A_YELLOW: A_GREEN;
                d->armour = (item==BA_ARMOURY)? 200: 100;
                break;

            case BA_QUAD:
            case BA_QUADD:
                d->quadmillis = (item==BA_QUADD)? 60000: 30000;
                break;

            case BA_SUPPORT:
            case BA_SUPPORTD:
                //if (M_DMSP) spawnsupport((item==BA_SUPPORTD)? 6: 3); //TODO
                break;
        }
    }

    int shopend = 0; // client millis when the intermission shop closes (0 = closed)

    bool shopopen() { return shopend && lastmillis < shopend; }

    // called by the N_SHOPOPEN server message: the buy menu opens automatically
    void openshop(int millis)
    {
        shopend = lastmillis + millis;
        showgui("buy");
        conoutf(CON_GAMEINFO, "\f2Shop open! Spend your guts - press B or click a button.");
    }

    // cubescript getter so the buy menu can show the live guts balance
    ICOMMAND(getguts, "", (), intret(player1->guts));

    void buy(char *s)
    {
        if ((player1->state != CS_ALIVE && !shopopen()) || intermission) return;

        loopi(BA_NUM) if (!strcmp(buyablesnames[i], s))
        {
            if (player1->guts < buyablesprices[i])
            {
                conoutf(CON_INFO, "\f2not enough gut points to buy item");
                break;
            }
            addmsg(N_BUY, "rci", player1, i);
            break;
        }
    }
    COMMAND(buy, "s");

    void endsp(bool allkilled)
    {
        conoutf(CON_GAMEINFO, allkilled ? "\f2you have cleared the map!" : "\f2you reached the exit!");
        addmsg(N_FORCEINTERMISSION, "r");
    }
    ICOMMAND(endsp, "", (), endsp(false));

    void spsummary(int accuracy)
    {
        //TODO
//         conoutf(CON_GAMEINFO, "\f2--- single player time score: ---");
//         int pen, score = 0;
//         pen = ((lastmillis-maptime)*100)/(1000*gamespeed)); score += pen; if(pen) conoutf(CON_GAMEINFO, "\f2time taken: %d seconds (%d simulated seconds)", pen, (lastmillis-maptime)/1000);
//         pen = player1->deaths*60; score += pen; if(pen) conoutf(CON_GAMEINFO, "\f2time penalty for %d deaths (1 minute each): %d seconds", player1->deaths, pen);
//         pen = remain*10;          score += pen; if(pen) conoutf(CON_GAMEINFO, "\f2time penalty for %d monsters remaining (10 seconds each): %d seconds", remain, pen);
//         pen = (10-skill)*20;      score += pen; if(pen) conoutf(CON_GAMEINFO, "\f2time penalty for lower skill level (20 seconds each): %d seconds", pen);
//         pen = 100-accuracy;       score += pen; if(pen) conoutf(CON_GAMEINFO, "\f2time penalty for missed shots (1 second each %%): %d seconds", pen);
//         defformatstring(aname)("bestscore_%s", getclientmap());
//         const char *bestsc = getalias(aname);
//         int bestscore = *bestsc ? parseint(bestsc) : score;
//         if(score<bestscore) bestscore = score;
//         defformatstring(nscore)("%d", bestscore);
//         alias(aname, nscore);
//         conoutf(CON_GAMEINFO, "\f2TOTAL SCORE (time + time penalties): %d seconds (best so far: %d seconds)", score, bestscore);
    }

    const char *getclientmap() { return clientmap; }

    void resetgamestate()
    {
        if(m_dmsp)
        {
            entities::resettriggers();
        }
        if(m_classicsp)
        {
            clearmovables();
            AI_MULTI_DISPATCH(ai->reset());                 // all monsters back at their spawns for editing
            entities::resettriggers();
        }
        player1->guts = 0;
        clearprojectiles();
        clearbouncers();
    }

    FVAR(lasthp, 0, 0, 1000);
    FVAR(lastap, 0, 0, 1000);

    fpsent *spawnstate(fpsent *d)              // reset player state not persistent accross spawns
    {
        d->respawn(gamemode);
        d->spawnstate(gamemode);
        if (d == player1)
        {
            lasthp = 0.f;
            lastap = 0.f;
        }
        return d;
    }

    void respawnself(bool isMapstart = false)
    {
        extern int connectionState;
        if((!isMapstart && ispaused()) || connectionState != CONNECTION_STATE_CONNECTED) return;
        resetdamagescreen();
        if(isMapstart || m_mp(gamemode))
        {
            if(isMapstart || player1->respawned!=player1->lifesequence)
            {
                diaglog("client: N_TRYSPAWN sending playerclass=%d playermodel=%d (global) player1->playermodel=%d", playerclass, playermodel, player1->playermodel);
                addmsg(N_TRYSPAWN, "rcii", player1, playerclass, playermodel);
                player1->respawned = player1->lifesequence;
            }
        }
        else
        {
            spawnplayer(player1);
            showscores(false);
            lasthit = 0;
            if(cmode) cmode->respawned(player1);
        }
    }

    fpsent *pointatplayer()
    {
        loopv(players) if(players[i] != player1 && intersect(players[i], player1->o, worldpos)) return players[i];
        return NULL;
    }

    void stopfollowing()
    {
        if(following<0) return;
        following = -1;
        followdir = 0;
        conoutf("follow off");
    }

    fpsent *followingplayer()
    {
        if(player1->state!=CS_SPECTATOR || following<0) return NULL;
        fpsent *target = getclient(following);
        if(target && target->state!=CS_SPECTATOR) return target;
        return NULL;
    }

    fpsent *hudplayer()
    {
        if(thirdperson) return player1;
        fpsent *target = followingplayer();
        return target ? target : player1;
    }

    void setupcamera()
    {
        fpsent *target = followingplayer();
        if(target)
        {
            player1->yaw = target->yaw;
            player1->pitch = target->state==CS_DEAD ? 0 : target->pitch;
            player1->o = target->o;
            player1->resetinterp();
        }
    }

    bool detachcamera()
    {
        fpsent *d = hudplayer();
        // RPG: third person is the enforced default view on RPG maps.
        // The thirdperson var itself is never modified; FPS maps are untouched.
        // Edit-mode carve-out (user request, Oct 20): while editing, the stock
        // editor camera rules - attached to the editor player, free-fly -
        // even on RPG maps, so map building and quest/NPC placement use the
        // original fixed edit view. The follow cam is for play only; leaving
        // edit mode restores it. (allowmouselook() in client.cpp has the
        // matching carve-out so the mouse steers the editor view.)
        return d->state==CS_DEAD || (rpg::mapactive(getclientmap()) && d->state!=CS_EDITING && !editmode);
    }

    // Follow-cam wheel zoom (user design, Oct 19): in third person the wheel
    // moves the follow camera closer/farther instead of switching weapons.
    // Wheel up zooms in, wheel down zooms out; clamped 15..60 (default 20).
    // The distance is a var, so it holds while playing. Returns 1 when the
    // wheel was consumed (third person active), 0 for the stock wheel path
    // (first person keeps weapon-switching untouched).
    ICOMMAND(followcamzoom, "i", (int *delta),
    {
        if(camera1 != player1 && (thirdperson > 1 || detachcamera()))
        {
            thirdpersondistance = clamp(thirdpersondistance + (*delta > 0 ? -2.5f : 2.5f), 15.0f, 60.0f);
            intret(1);
        }
        else intret(0);
    });


    bool collidecamera()
    {
        switch(player1->state)
        {
            case CS_EDITING: return false;
            case CS_SPECTATOR: return followingplayer()!=NULL;
        }
        return true;
    }

    VARP(smoothmove, 0, 75, 100);
    VARP(smoothdist, 0, 32, 64);
    // Godot item 23 (Dec 11): adaptive snapshot smoothing. 0 = old
    // fixed smoothmove window (default, bit-identical). 1 = window
    // follows the measured N_POS interval EMA (jitter buffer lite:
    // render ~1.25 intervals behind the newest snapshot, clamped
    // 50..200 ms). Full snapshot ring + server hit rewind NOT done:
    // needs 100-150 ms latency testing, not localhost.
    VARP(snapinterp, 0, 0, 1);

    void predictplayer(fpsent *d, bool move)
    {
        d->o = d->newpos;
        d->yaw = d->newyaw;
        d->pitch = d->newpitch;
        d->roll = d->newroll;
        if(move)
        {
            moveplayer(d, 1, false);
            d->newpos = d->o;
        }
        float window = snapinterp && d->snapinterval > 0
            ? clamp(d->snapinterval*1.25f, 50.0f, 200.0f) : float(smoothmove);
        float k = 1.0f - float(lastmillis - d->smoothmillis)/window;
        if(k>0)
        {
            d->o.add(vec(d->deltapos).mul(k));
            d->yaw += d->deltayaw*k;
            if(d->yaw<0) d->yaw += 360;
            else if(d->yaw>=360) d->yaw -= 360;
            d->pitch += d->deltapitch*k;
            d->roll += d->deltaroll*k;
        }
    }

    void otherplayers(int curtime)
    {
        loopv(players)
        {
            fpsent *d = players[i];
            if(d == player1 || d->ai.local) continue;

            if(d->state==CS_DEAD && d->ragdoll) moveragdoll(d);
            else if(!intermission)
            {
                if(lastmillis - d->lastaction >= d->gunwait) d->gunwait = 0;
                if(d->quadmillis) entities::checkquad(curtime, d);
            }

            const int lagtime = totalmillis-d->lastupdate;
            if(!lagtime || intermission) continue;
            else if(lagtime>1000 && d->state==CS_ALIVE)
            {
                d->state = CS_LAGGED;
                continue;
            }
            if(d->state==CS_ALIVE || d->state==CS_EDITING)
            {
                if(smoothmove && d->smoothmillis>0) predictplayer(d, true);
                else moveplayer(d, 1, false);
            }
            else if(d->state==CS_DEAD && !d->ragdoll && lastmillis-d->lastpain<2000) moveplayer(d, 1, true);
        }
    }

    VARFP(slowmosp, 0, 0, 1, { if(m_sp && !slowmosp) server::forcegamespeed(100); }); 

    void checkslowmo()
    {
        static int lastslowmohealth = 0;
        server::forcegamespeed(intermission ? 100 : clamp(player1->health, 25, 200));
        if(player1->health<player1->maxhealth && lastmillis-max(maptime, lastslowmohealth)>player1->health*player1->health/2)
        {
            lastslowmohealth = lastmillis;
            player1->health++;
        }
    }

    int lastinterm = 0;
    bool shownvotes = false;

    // Auto-connect (Dec 3; online-only Dec 12, protocol 280):
    // the dedicated server is found in the master list, so the
    // account login, friends list and chat work without opening
    // the server browser and without a hardcoded address. There
    // is NO local/offline fallback anymore: if the master list
    // names no dedicated server the client waits a few seconds,
    // then reports the failure on the login screen and stays
    // there. The local rpg.db is only an import source (local
    // characters register into the account on charlist).
    static bool rpg_autoconnect_pending = false;
    static void rpg_start_autoconnect(); // defined with the account commands below
    static void rpg_login_error_set(const char *display); // ditto
    static int rpg_autoconnect_start = 0;
    static const int rpg_autoconnect_timeout = 5000; // ms to wait for the master list

    // Try the dedicated server from the master list now. Returns true
    // when a connect is already in progress or was just started.
    static bool rpg_tryautoconnect()
    {
        // Already connected, or a connect is already in progress: do not
        // start a second one (connectserv aborts the in-flight attempt).
        // This also leaves a manual connect (server browser) alone.
        if(isconnected(true)) return true;
        char ip[64]; ip[0] = '\0';
        int port = 0;
        if(!serverbrowser::finddedicatedserver(ip, sizeof(ip), port)) return false;
        if(!ip[0] || port <= 0) return false;
        connectserv(ip, port, "");
        return true;
    }

    // Solid NPC bodies (Dec 17, Ed): NPCs are data entries, not
    // physents, so moveplayer() never collides with them. After the
    // local player's physics step, push the player circle out of every
    // NPC body cylinder (rpg::npccollidepush, live patrol position
    // included, board excluded) so models are solid and a patrolling
    // NPC walking into a standing player shoves them aside. Runs even
    // when input is disabled (dialogue open) for that shove; Edmund
    // pauses while talked to, so it cannot fight a conversation.
    // Edit/spectator/dead are untouched. Client-side only: c2sinfo()
    // then reports the pushed position, no protocol change.
    // One push-out application, shared by NPC bodies and mining
    // veins (Dec 29): world-geometry veto, newpos shift, inward
    // velocity kill. Returns false when the veto kept the old spot.
    static bool rpg_applypush(float outx, float outy)
    {
        vec old = player1->o;
        vec delta(outx - old.x, outy - old.y, 0);
        player1->o.add(delta);
        // Never let the push embed the player in world geometry (NPC
        // standing against a wall): if the pushed spot newly collides
        // with the world, stay overlapped with the NPC instead and let
        // sliding resolve it. playercol=false: only world/mapmodels
        // veto, other players/monsters do not.
        if(collide(player1, vec(0, 0, 0), 0, false))
        {
            player1->o = old;
            if(!collide(player1, vec(0, 0, 0), 0, false)) return false;
            player1->o.add(delta); // old spot already collided (floor contact): accept the push
        }
        // moveplayer(local) snaps o to newpos next frame and interppos
        // renders newpos + deltapos*k: shift newpos by the same delta
        // so the whole segment moves and the push is not undone.
        player1->newpos.add(delta);
        // Kill the inward velocity component so holding W into an NPC
        // slides along the body instead of jittering against it.
        vec n = vec(delta).normalize();
        float vn = player1->vel.x*n.x + player1->vel.y*n.y;
        if(vn < 0) { player1->vel.x -= n.x*vn; player1->vel.y -= n.y*vn; }
        return true;
    }
    static void rpg_npccollide()
    {
        if(!player1 || player1->state != CS_ALIVE || editmode || intermission) return;
        if(!rpg::mapactive(getclientmap())) return;
        float feet = player1->o.z - player1->eyeheight;
        float head = player1->o.z + player1->aboveeye;
        float outx, outy;
        if(rpg::npccollidepush(player1->o.x, player1->o.y, feet, head, player1->radius, outx, outy))
            rpg_applypush(outx, outy);
        // Mining veins are solid the same way (Dec 29), active ones
        // only (inactive are hidden); resolved after NPCs so a vein beside a quest
        // giver cannot shove the player through the giver.
        if(rpg_gather_collidepush(player1->o.x, player1->o.y, feet, head, player1->radius, outx, outy))
            rpg_applypush(outx, outy);
    }
    // Logic-test hook (rpgtest* family): run the push-out math for a
    // hypothetical player circle without moving the real player.
    ICOMMAND(rpgtestnpccollide, "fffff", (float *x, float *y, float *feet, float *head, float *radius),
    {
        float outx; float outy;
        bool pushed = rpg::npccollidepush(*x, *y, *feet, *head, *radius, outx, outy);
        conoutf("rpgtestnpccollide: in %.1f %.1f pushed %d out %.2f %.2f", *x, *y, pushed ? 1 : 0, outx, outy);
    });

    void updateworld()        // main game update loop
    {
        // Auto-connect: rpg_autoconnect (menu startup) is waiting for
        // the master list to name the dedicated server. Retry each
        // frame; on timeout stay on the login screen with an error
        // (online-only, protocol 280 — no local fallback).
        if(rpg_autoconnect_pending)
        {
            if(isconnected(false, false)) rpg_autoconnect_pending = false;
            else if(rpg_tryautoconnect()) rpg_autoconnect_pending = false;
            else if(totalmillis - rpg_autoconnect_start > rpg_autoconnect_timeout)
            {
                rpg_autoconnect_pending = false;
                rpg_login_error_set("Could not reach the server. Check your connection and try again.");
                conoutf("rpg: autoconnect timed out, staying on the login screen");
            }
        }
        extern int connectionState;
        if(connectionState != CONNECTION_STATE_CONNECTED) { gets2c(); return; }
        if(!maptime) { maptime = lastmillis; maprealtime = totalmillis; return; }
        if(!curtime) { currentCutscene = 0; updateCutsceneCamera(); gets2c(); if(player1->clientnum>=0) c2sinfo(); return; }

        physicsframe();
        ai::navigate();
        if(player1->state != CS_DEAD && !intermission)
        {
            entities::checkquad(curtime, player1);
        }
        updateweapons(curtime);
        otherplayers(curtime);
        ai::update();
        updatetargeting(); // RPG mouse & targeting v1 (no-op off RPG maps)
        moveragdolls();
        gets2c();
        updatemovables(curtime);
        if (cmode) cmode->update(curtime);
        if(shopend && lastmillis >= shopend) { shopend = 0; cleargui(); }
        if(intermission)
        {
            currentCutscene = 0;
            updateCutsceneCamera();
        }
        else if(player1->state == CS_DEAD)
        {
            if(player1->ragdoll) moveragdoll(player1);
            else if(lastmillis-player1->lastpain<2000)
            {
                player1->move = player1->strafe = 0;
                moveplayer(player1, 10, true);
            }
        }
        else
        {
            if(player1->ragdoll) cleanragdoll(player1);
            if (inputenabled) moveplayer(player1, 10, true);
            else { currentCutscene = 0; updateCutsceneCamera(); }

            swayhudgun(curtime);
            entities::checkitems(player1);
            if(m_sp)
            {
                if(slowmosp) checkslowmo();
                entities::checktriggers();
            }
            else if(cmode) cmode->checkitems(player1);
        }
        rpg_npccollide(); // solid NPC bodies (Dec 17): after moveplayer, before c2sinfo
        // --- RPG: Shattered Shield inventory (milestone step 4, additive; see src/rpg) ---
        // Loot drops render a sparkle + name label, RPG maps only.
        if(rpg::mapactive(getclientmap()))
        {
            rpg::lootdrop drops[64];
            int nd = 0;
            rpg::getlootdrops(drops, 64, nd);
            loopi(nd)
            {
                vec o(drops[i].x, drops[i].y, drops[i].z);
                regular_particle_splash(PART_SPARK, 1, 60, o, 0xFFD24A, 2.5f, 50, -150);
                particle_textcopy(o, rpg::itemname(drops[i].item), PART_TEXT, 1, 0xFFD24A, 2.0f, 0);
                particle_flare(o, o, 0, PART_LFLARE, 0xFFD24A, 1.2f);
            }
        }
        if(player1->clientnum>=0) c2sinfo();   // do this last, to reduce the effective frame lag
        // Battlegrounds (Ed Dec 29): no stock vote screen at +10s. The
        // server returns everyone at the 30s intermission end, so the
        // vote GUI only hijacked the scoreboard (and its Leave button)
        // for the last 20s. BG scoreboard stays up the full intermission.
        if(intermission && !shownvotes && (totalmillis-lastinterm) > 10000 && !(m_ctf || m_koth || m_tff)) { showscores(false); showgui("votesetup"); shownvotes = true; }
        else if(!intermission) { if (shownvotes) { cleargui(); } shownvotes = false; }
    }

    void spawnplayer(fpsent *d)   // place at random spawn
    {
        if(cmode) cmode->pickspawn(d);
        else findplayerspawn(d, d==player1 && respawnent>=0 ? respawnent : -1);
        spawnstate(d);
        if(d==player1)
        {
            if(editmode) d->state = CS_EDITING;
            else if(d->state != CS_SPECTATOR) d->state = CS_ALIVE;
        }
        else d->state = CS_ALIVE;
    }

    VARP(spawnwait, 0, 2000, 5000);

    bool respawn()
    {
        if(player1->state==CS_DEAD)
        {
            player1->attacking = false;
            int wait = cmode ? cmode->respawnwait(player1) : 0;
            if(wait>0)
            {
                lastspawnattempt = lastmillis;
                return false;
            }
            if(lastmillis < player1->lastpain + spawnwait) return false;
            // v0.1.24: RPG death window timer - on RPG maps respawn is only
            // allowed 10s after death, matching the death window countdown.
            // Fire/jump respawn respects the same timer as the Respawn button,
            // so the countdown cannot be skipped. Respawn location logic is
            // untouched (respawnself/findplayerspawn below).
            // KOTH (Ed, Dec 25): 5s respawn at team base instead. The
            // server enforces the same 5s (deadflush + N_TRYSPAWN gate
            // in server.cpp), so this client gate only mirrors it.
            if(rpg::mapactive(getclientmap()) &&
               lastmillis < player1->lastpain + (m_koth ? 5000 : 10000)) return false;
            resetfade();
            respawnself();
            if(m_classicsp)
            {
                conoutf(CON_GAMEINFO, "\f2You wasted another life! The monsters stole your armour and some ammo...");
                loopi(NUMWEAPS) if(i!=WEAP_PISTOL && (player1->ammo[i] = savedammo[i]) > 5) player1->ammo[i] = max(player1->ammo[i]/3, 5);
            }
            return true;
        }
        return false;
    }

    // inputs

    int nextchasee(int last)
    {
        int ret = last;
        int l = players.length();
        for (int i=1; i<l; i++)
        {
            ret = (last+i)%l;
            if (players[ret]->state==CS_ALIVE) return ret;
        }
        return last%l;
    }

    void doattack(bool on, bool altfire)
    {
        if(intermission) return;
        player1->altfire = on && altfire;
        if((player1->attacking = on) && !respawn() && killcamera)
        {
            static int cpo = 0;
            cpo = nextchasee(cpo);
            player1->follow = players[cpo]->clientnum;
            return;
        }
    }

    bool canjump()
    {
        if(!intermission) respawn();
        return !mainmenu && player1->state!=CS_DEAD && !intermission;
    }

    bool allowmove(physent *d)
    {
        if(d->type!=ENT_PLAYER) return true;
        return !mainmenu && (!((fpsent *)d)->lasttaunt || lastmillis-((fpsent *)d)->lasttaunt>=1000);
    }

    VARP(hitsound, 0, 0, 1);

    void damaged(int damage, fpsent *d, fpsent *actor, bool local, int gun)
    {
        if(d->state!=CS_ALIVE || intermission) return;

        // --- RPG: Shattered Shield mob behaviour (additive, Oct 20 rules) ---
        // Record the human attacker on a world mob so it retaliates against
        // that player (its only way to acquire a target). Done before the
        // actor==player1 presentation early-out below, because in local play
        // the attacker IS player1 on the client that owns the mob's AI.
        if(damage > 0 && d->ai.type == ai::AI_TYPE_MONSTER && d->ai.local && actor && actor != d && !actor->isInfected() && rpg::mapactive(getclientmap()))
            ai::monster::notedamage(d, actor, damage);

        if(local) damage = d->dodamage(damage);
        else if(actor==player1)
        {
            damageeffect(damage,d,true,true);
            return;
        }

        fpsent *h = hudplayer();
        bool pl = false;
        if(h!=player1 && actor==h && d!=actor)
        {
            if(hitsound && lasthit != lastmillis) playsound(S_HIT);
            lasthit = lastmillis;
            pl = true;
        }
        if(d==h)
        {
            damageblend(damage*max(WEAP(gun,quakemul),1.f)*(1.0-(float)d->health/(float)d->maxhealth));
            float qu = (float)quakemillis*(float)WEAP(gun,quakemul)*min((float)damage/140.f, 2.f);
            d->addquake((int)qu);
            damagecompass(damage, actor->o);
        }
        damageeffect(damage, d, true, pl);

        ai::damaged(d, actor);

        if(m_sp && slowmosp && d==player1 && d->health < 1) d->health = 1;

        if(d->health<=0) { if(local) killed(d, actor, gun); }
        else if(d==h) playsound(min<int>(S_PAIN_ALAN+d->playermodel, S_PAIN_ADVENT));
        else /*if (d->ai.type != ai::AI_TYPE_MONSTER)*/ playsound(S_PAIN1+rnd(5), &d->o); //TODO: zombie pain sounds
    }

    VARP(deathscore, 0, 1, 1);
    void showdeathscores(){    if(deathscore) showscores(true);}

    void deathstate(fpsent *d, bool restore)
    {
        d->state = CS_DEAD;
        d->lastpain = lastmillis;
        if(!restore) gibeffect(max(-d->health, 0), d->vel, d);
        if(d==player1)
        {
            // v0.1.24: on RPG maps death shows the death window, not the
            // scoreboard (the Tab scoreboard still works separately).
            if(deathscore && !rpg::mapactive(getclientmap())) showscores(true);
            disablezoom();
            if(!restore) loopi(NUMWEAPS) savedammo[i] = player1->ammo[i];
            d->attacking = false;
            if(!restore) d->deaths++;
            //d->pitch = 0;
            d->roll = 0;
            playsound(S_DIE1+rnd(2));
        }
        else
        {
            d->move = d->strafe = 0;
            d->resetinterp();
            d->smoothmillis = 0;
            /*if (d->aitype != AI_ZOMBIE)*/ playsound(S_DIE1+rnd(2), &d->o); //TODO: zombie die sounds
        }
    }

    VARP(teamcolorfrags, 0, 1, 1);

    void killed(fpsent *d, fpsent *actor, int gun, int special)
    {
        if(d->state==CS_EDITING)
        {
            d->editstate = CS_DEAD;
            if(d==player1) d->deaths++;
            else d->resetinterp();
            return;
        }
        else if((d->state!=CS_ALIVE && d->state != CS_LAGGED && d->state != CS_SPAWNING) || intermission) return;

        fpsent *h = followingplayer();
        if(!h) h = player1;
        if(special != -1)
        {
            if(actor == h && d != h && d->ai.type != ai::AI_TYPE_MONSTER)
            {
                hudevents.add(hudevent(special ? (WEAP_IS_EXPLOSIVE(gun) ? HET_DIRECTHIT : HET_HEADSHOT): HET_KILL, lastmillis));
            }

            int contype = d==h || actor==h ? CON_FRAG_SELF : CON_FRAG_OTHER;
            const char *dname = "", *aname = "";
            if(m_teammode && teamcolorfrags)
            {
                dname = teamcolorname(d, "you");
                aname = teamcolorname(actor, "you");
            }
            else
            {
                dname = colorname(d, NULL, "", "", "you");
                aname = colorname(actor, NULL, "", "", "you");
            }
            if(actor->type==ENT_AI)
                conoutf(contype, "\f2%s got killed by %s!", dname, aname);
            else if(d==actor || actor->type==ENT_INANIMATE)
            {
                if(gun == -2-SUICIDE_TYPE_DROWN) { if(d == player1) conoutf(contype, "\f2You drowned!"); else conoutf(contype, "\f2%s drowned!", dname); }
                else if(gun == -2-SUICIDE_TYPE_ENVFALL) { if(d == player1) conoutf(contype, "\f2You fell to your death!"); else conoutf(contype, "\f2%s fell to their death!", dname); }
                else if (gun < -1) conoutf(contype, "\f2%s %s%s", dname, GUN_SUICIDE_MESSAGE_INSERT_YOU(-2-gun, d == player1 ? "were " : "was "), GUN_SUICIDE_MESSAGE(-2-gun));
                else conoutf(contype, "\f2%s %s %s", dname, GUN_FRAG_MESSAGE(gun, actor->isInfected()), d==player1 ? "yourself!" : "thyself");
            }
            else if(isteam(d->team, actor->team))
            {
                contype |= CON_TEAMKILL;
                if(actor==player1) conoutf(contype, "\f3you %s a teammate (%s)%s", GUN_FRAG_MESSAGE(gun, actor->isInfected()), dname, special? GUN_SPECIAL_MESSAGE(gun, actor->isInfected()): "");
                else if(d==player1) conoutf(contype, "\f3you were %s by a teammate (%s)%s", GUN_FRAGBY_MESSAGE(gun, actor->isInfected()), aname, special? GUN_SPECIAL_MESSAGE(gun, actor->isInfected()): "");
                else conoutf(contype, "\f2%s %s a teammate (%s)%s", aname, GUN_FRAG_MESSAGE(gun, actor->isInfected()), dname, special? GUN_SPECIAL_MESSAGE(gun, actor->isInfected()): "");
            }
            else
            {
                if(d==player1) conoutf(contype, "\f2you were %s by %s%s", GUN_FRAGBY_MESSAGE(gun, actor->isInfected()), aname, special? GUN_SPECIAL_MESSAGE(gun, actor->isInfected()): "");
                else conoutf(contype, "\f2%s %s %s%s", aname, GUN_FRAG_MESSAGE(gun, actor->isInfected()), dname, special? GUN_SPECIAL_MESSAGE(gun, actor->isInfected()): "");
            }
        }

        deathstate(d);
        ai::killed(d, actor);
        // Real-kill crash diagnostic (Nov 8, .55 follow-up): log when the
        // client finishes death processing on a battleground map, so the
        // next crash log shows whether it got past ai::killed.
        // v0.1.137: routed through diaglog() so it lands in stdout.txt +
        // diaglog.txt but no longer spams the in-game System tab (Note 167).
        if(rpg::mapactive(getclientmap()))
            diaglog("rpg: client killed() done: victim '%s' (cn %d), killer '%s' (cn %d)",
                    d->name, d->clientnum, actor ? actor->name : "<none>", actor ? actor->clientnum : -1);
        if(d == player1) d->follow = actor->clientnum;
    }

    dynent *followcam()
    {
        fpsent *d = followingplayer();
        fpsent *follow = player1->follow != -1 ? getclient(player1->follow) : NULL;
        if(!follow)
        {
            player1->follow = -1;
        }
        else if (!d && player1->lastpain < lastmillis-1000 && d != player1)
            return (player1->state==CS_DEAD && follow && follow->state>=CS_ALIVE && follow->state<=CS_SPECTATOR)? follow: player1;
        return d;
    }

    void timeupdate(int secs)
    {
        if(secs > 0)
        {
            maplimit = lastmillis + secs*1000;
        }
        else
        {
            lastinterm = totalmillis;
            intermission = true;
            player1->attacking = false;
            if(cmode) cmode->gameover();
            conoutf(CON_GAMEINFO, "\f2intermission:");
            conoutf(CON_GAMEINFO, "\f2game has ended!");
            if(m_ctf) conoutf(CON_GAMEINFO, "\f2player frags: %d, flags: %d, deaths: %d", player1->frags, player1->flags, player1->deaths);
            else conoutf(CON_GAMEINFO, "\f2player frags: %d, deaths: %d", player1->frags, player1->deaths);
            int accuracy = (player1->totaldamage*100)/max(player1->totalshots, 1);
            conoutf(CON_GAMEINFO, "\f2player total damage dealt: %d, damage wasted: %d, accuracy(%%): %d", player1->totaldamage, player1->totalshots-player1->totaldamage, accuracy);
            if(cmode) cmode->printScores();
            if(m_sp) spsummary(accuracy);

            showscores(true);
            disablezoom();

            if(identexists("intermission")) execute("intermission");
        }
    }

    ICOMMAND(getfrags, "", (), intret(player1->frags));
    ICOMMAND(getflags, "", (), intret(player1->flags));
    ICOMMAND(getdeaths, "", (), intret(player1->deaths));
    ICOMMAND(getaccuracy, "", (), intret((player1->totaldamage*100)/max(player1->totalshots, 1)));
    ICOMMAND(gettotaldamage, "", (), intret(player1->totaldamage));
    ICOMMAND(gettotalshots, "", (), intret(player1->totalshots));

    vector<fpsent *> clients;

    fpsent *newclient(int cn)   // ensure valid entity
    {
        if(cn < 0 || cn > max(0xFF, MAXCLIENTS + MAXBOTS))
        {
            neterr("clientnum", false);
            return NULL;
        }

        if(cn == player1->clientnum) return player1;

        while(cn >= clients.length()) clients.add(NULL);
        if(!clients[cn])
        {
            fpsent *d = new fpsent;
            d->clientnum = cn;
            clients[cn] = d;
            players.add(d);
        }
        return clients[cn];
    }

    fpsent *getclient(int cn)   // ensure valid entity
    {
        if(cn == player1->clientnum) return player1;
        return clients.inrange(cn) ? clients[cn] : cmode? cmode->getclient(cn): NULL;
    }

    void clientdisconnected(int cn, bool notify)
    {
        if(!clients.inrange(cn)) return;
        if(following==cn)
        {
            if(followdir) nextfollow(followdir);
            else stopfollowing();
        }
        fpsent *d = clients[cn];
        if(!d) return;
        if(notify && d->name[0]) conoutf("\f4leave:\f7 %s", colorname(d));
        removeweapons(d);
        removetrackedparticles(d);
        removetrackeddynlights(d);
        if(cmode) cmode->removeplayer(d);
        players.removeobj(d);
        DELETEP(clients[cn]);
        cleardynentcache();
    }

    void clearclients(bool notify)
    {
        loopv(clients) if(clients[i]) clientdisconnected(i, notify);
    }

    void rpg_chatload(); // defined with the chat box below: replay saved history
    void initclient()
    {
        player1 = spawnstate(new fpsent);
        players.add(player1);
        // Chat history load is deferred to first drawrpgchat: initclient
        // runs before config.cfg is exec'd, so the rpg_chathistory opt-in
        // VARP would still read its default here (Dec 22).
    }

    VARP(showmodeinfo, 0, 1, 1);

    VARP(playerclass, 0, 0, NUMPCS-1);

    void startgame()
    {
        if(identexists("map_changed")) execute("map_changed");

        clearmovables();
        AI_MULTI_DISPATCH(ai->reset());

        clearprojectiles();
        clearbouncers();
        clearragdolls();

        // reset perma-state
        loopv(players)
        {
            fpsent *d = players[i];
            d->state = CS_DEAD;
            d->frags = d->flags = 0;
            d->deaths = 0;
            d->totaldamage = 0;
            d->totalshots = 0;
            d->lifesequence = -1;
            d->respawned = d->suicided = -2;
            d->guts = 0;
            d->infectedType = 0;
            if (m_oneteam) strcpy(d->team, TEAM_0);
        }

        setclientmode();

        intermission = false;
        maptime = maprealtime = 0;
        maplimit = -1;

        if(cmode)
        {
            cmode->preload();
            cmode->setup();
        }

        conoutf(CON_GAMEINFO, "\f2game mode is %s", server::modename(gamemode));

        if(m_classicsp)
        {
            defformatstring(scorename)("bestscore_%s", getclientmap());
            const char *best = getalias(scorename);
            if(*best) conoutf(CON_GAMEINFO, "\f2try to beat your best score so far: %s", best);
        }

        showscores(false);
        disablezoom();
        lasthit = 0;
        inputenabled = true;
        cameracap = false;

        resetfade();

        if(identexists("mapstart")) execute("mapstart");
    }

    void startmap(const char *name)   // called just after a map load
    {
        ai::savewaypoints();
        ai::clearwaypoints(true);

        respawnent = -1; // so we don't respawn at an old spot
        respawnself(true);
        entities::resetspawns();
        copystring(clientmap, name ? name : "");

        // FIX (Note 97, Nov 14): bots are created during the battleground
        // queue (before the map change), so ai::init() loads the OLD
        // map's waypoints and nothing reloads them for the new map until
        // map_changed runs. Load the new map's waypoints deterministically
        // here, in C++, right after the map name is published, so they
        // are present before any bot thinks on the new map. The
        // map_changed loadwaypoints stays as a backup. (The load itself
        // was also silently failing on a bad path — see getwaypointfile.)
        ai::loadwaypoints();

        // World maps: the engine generates the minimap texture inside
        // drawtextures(), which runs BEFORE startmap (clientmap still holds
        // the previous map name), so needminimap() is false there and the
        // RPG radar gets a black interior. Regenerate now that the name is
        // known; ::drawminimap() re-checks needminimap() itself.
        if(rpg::mapactive(name)) ::drawminimap();

        sendmapinfo();
    }

    vector<const char*> sptips;
    ICOMMAND(addtip, "s", (char *s), {
        sptips.add(newstring(s));
    });
    ICOMMAND(cleartips, "s", (), {
        const char *tip = NULL;
        while(sptips.length() > 0 && (tip = sptips.pop()) != NULL)
        {
            DELETEA(tip);
        }
    });
    ICOMMAND(gettip, "", (), {
        result(sptips[rnd(sptips.length())]);
    });

    // (drag-and-drop step 8): C++ accessor for the load-screen tip draw
    // in renderprogress (src/engine/main.cpp). Same random pick as
    // gettip/getmapinfo, NULL when no tips are loaded yet (tips.cfg runs
    // at language load; early startup progress calls happen before it).
    const char *getloadtip()
    {
        return sptips.empty() ? NULL : sptips[rnd(sptips.length())];
    }

    const char *getmapinfo()
    {
        static char sinfo[1000];
        sinfo[0] = '\0';

        const ENetAddress *address = connectedpeer();
        if(address)
        {
            if(servinfo[0]) formatstring(sinfo)("\fs\feServer: \f6%s\fS\n\n", servinfo);
            else if(connectname && connectname[0]) formatstring(sinfo)("\fs\feServer: \f6%s:%d\fS\n\n", connectname, address->port);
        }

        const GameMode *mode = getGameMode(gamemode);

        if(mode)
        {
            if(mode->description) strcat(sinfo, mode->description);

            vector<const Mutator *> mutators;
            getMutators(mode->flags, mutators);

            loopv(mutators)
            {
                strcat(sinfo, mutators[i]->description);
            }
        }

        if (!sptips.empty())
        {
                if (sinfo[0]) strcat(sinfo, "\n");
                strcat(sinfo, "\fs\feTip: \fS");
                strcat(sinfo,  sptips[rnd(sptips.length())]);
        }

        return sinfo[0]? sinfo: NULL;
    }

    void physicstrigger(physent *d, bool local, int floorlevel, int waterlevel, int material)
    {
        if(d->type==ENT_INANIMATE) return;
        if     (waterlevel>0) { if(material!=MAT_LAVA) playsound(S_SPLASH1, d==player1 ? NULL : &d->o); }
        else if(waterlevel<0) playsound(material==MAT_LAVA ? S_BURN : S_SPLASH2, d==player1 ? NULL : &d->o);
        if     (floorlevel>0) { if(d==player1 || d->type!=ENT_PLAYER || ((fpsent *)d)->ai.local) msgsound(S_JUMP, d); }
        else if(floorlevel<0) { if(d==player1 || d->type!=ENT_PLAYER || ((fpsent *)d)->ai.local) msgsound(S_LAND, d); }
        if     (d->state == CS_DEAD && floorlevel<0) playsound(S_SPLOSH+(rand()%3), &d->o);
    }

    void dynentcollide(physent *d, physent *o, const vec &dir)
    {
        switch(d->type)
        {
            case ENT_PLAYER:
            case ENT_AI:
                ai::getAiType((fpsent *)d)->collide((fpsent *)d, o, dir);
                break;
            case ENT_INANIMATE: if(dir.z > 0) stackmovable((movable *)d, o); break;
        }
    }

    void msgsound(int n, physent *d)
    {
        if(!d || d==player1)
        {
            addmsg(N_SOUND, "ci", d, n);
            playsound(n);
        }
        else
        {
            if(d->type==ENT_PLAYER && ((fpsent *)d)->ai.local)
                addmsg(N_SOUND, "ci", d, n);
            playsound(n, &d->o);
        }
    }

    int numdynents() { return players.length()+movables.length()+(cmode? cmode->getdynents().length(): 0); }

    ICOMMAND(numdynents, "", (), intret(numdynents()));

    dynent *iterdynents(int i)
    {
        ASSERT(i >= -1 && "Dynent id can not be negative!");
        if(i<players.length()) return players[i];
        i -= players.length();
        if(i<movables.length()) return (dynent *)movables[i];
        if (!cmode) return NULL;
        i -= movables.length();
        if(i<cmode->getdynents().length()) return cmode->getdynents()[i];
        return NULL;
    }

    bool duplicatename(fpsent *d, const char *name = NULL, const char *alt = NULL)
    {
        if(!name) name = d->name;
        if(alt && d != player1 && !strcmp(name, alt)) return true;
        loopv(players) if(d!=players[i] && !strcmp(name, players[i]->name)) return true;
        return false;
    }

    static string cname[3];
    static int cidx = 0;

    const char *colorname(fpsent *d, const char *name, const char *prefix, const char *suffix, const char *alt)
    {
        if(!name) name = alt && d == player1 ? alt : d->name; 
        // No bot marker (Ed, Nov 10): bots used to always get a [clientnum]
        // suffix here because ai.type != AI_TYPE_NONE forced dup=true, so
        // every bot showed as "Cedric [130]". Bots have unique pool names,
        // so they display as plain names like human players; a suffix is
        // only added when the name is actually duplicated (or empty).
        bool dup = !name[0] || duplicatename(d, name, alt);
        if(dup || prefix[0] || suffix[0])
        {
            cidx = (cidx+1)%3;
            if(dup) formatstring(cname[cidx])(d->ai.type == ai::AI_TYPE_NONE ? "%s%s \fs\f5(%d)\fS%s" : "%s%s \fs\f5[%d]\fS%s", prefix, name, d->clientnum, suffix);
            else formatstring(cname[cidx])("%s%s%s", prefix, name, suffix);
            return cname[cidx];
        }
        return name;
    }

    int dteamnum(fpsent *d) { return !m_teammode ? 3 : (d->isInfected() ? 2 : (!strcmp(d->team, TEAM_0) ? 0 : 1)); }
    float colorteam[4][3] = { { 0.47f, 0.63f, 1.f }, { 1.f, 0.47f, 0.47f }, { 0.47f, 1.f, 0.47f }, { 1.f, 1.f, 1.f } };

    VARP(teamcolortext, 0, 1, 1);

    const char *teamcolorname(fpsent *d, const char *alt)
    {
        if(!teamcolortext || !m_teammode) return colorname(d, NULL, "", "", alt);
        return colorname(d, NULL, TEAM_COLOR_TEXT2(d->team, "\fs", ), "\fS", alt); 
    }

    const char *teamcolor(const char *name, const char *team, const char *alt)
    {
        if(!teamcolortext || !m_teammode) return isteam(player1->team, team) || !alt ? name : alt;
        cidx = (cidx+1)%3;
        formatstring(cname[cidx])(TEAM_COLOR_TEXT2(team, "\fs", "%s\fS"), isteam(player1->team, team) || !alt ? name : alt);
        return cname[cidx];
    }

    void suicide(physent *d, int type)
    {
        if(d==player1 || ((d->type==ENT_PLAYER || d->type==ENT_AI) && ((fpsent *)d)->ai.local))
        {
            if(d->state!=CS_ALIVE) return;
            fpsent *pl = (fpsent *)d;
            if(!m_mp(gamemode)) killed(pl, pl, -1-type);
            else if(pl->suicided!=pl->lifesequence)
            {
                addmsg(N_SUICIDE, "rci", pl, type);
                pl->suicided = pl->lifesequence;
            }
        }
        else if(d->type==ENT_INANIMATE) suicidemovable((movable *)d);
    }
    ICOMMAND(suicide, "", (), suicide(player1));

    VARP(showradar, 0, 1, 1);
    // Shattered Shield (Fix 6, Oct 19): the world radar shows the map terrain
    // inside the ring (engine minimap path), so the texture must generate on
    // world maps too - the stock gate (team modes only) left a black disc.
    bool needminimap(bool cond)
    {
        if(rpg::mapactive(getclientmap())) return showradar && cond;
        return showradar && cond && ((cmode)? cmode->needsminimap(): m_teammode) /*m_ctf || m_protect || m_hold || m_capture*/;
    }

    void drawicon(int icon, float x, float y, float sz)
    {
        settexture("data/hud/items.png");
        glBegin(GL_TRIANGLE_STRIP);
        float tsz = 0.125f, tx = tsz*(icon%8), ty = tsz*(icon/8);
        glTexCoord2f(tx,     ty);     glVertex2f(x,    y);
        glTexCoord2f(tx+tsz, ty);     glVertex2f(x+sz, y);
        glTexCoord2f(tx,     ty+tsz); glVertex2f(x,    y+sz);
        glTexCoord2f(tx+tsz, ty+tsz); glVertex2f(x+sz, y+sz);
        glEnd();
    }

    void drawSprite(int sprite, int x, int y, int w, int h)
    {
        drawicon(sprite, x, y, w);
    }

    void drawquad(float x, float y, float w, float h, float tx1, float ty1, float tx2, float ty2, bool flipx, bool flipy)
    {
        glBegin(GL_TRIANGLE_STRIP);
        glTexCoord2f(flipx ? tx2 : tx1, flipy ? ty2 : ty1); glVertex2f(x, y);
        glTexCoord2f(flipx ? tx1 : tx2, flipy ? ty2 : ty1); glVertex2f(x+w, y);
        glTexCoord2f(flipx ? tx2 : tx1, flipy ? ty1 : ty2); glVertex2f(x, y+h);
        glTexCoord2f(flipx ? tx1 : tx2, flipy ? ty1 : ty2); glVertex2f(x+w, y+h);
        glEnd();
    }
    void drawtexture(float x, float y, float w, float h, bool flipx, bool flipy) { drawquad(x, y, w, h, 0, 0, 1, 1, flipx, flipy); }
    void drawsized(float x, float y, float s, bool flipx, bool flipy) { drawquad(x, y, s, s, 0, 0, 1, 1, flipx, flipy); }
    void drawblend(int x, int y, int w, int h, float r, float g, float b, bool blend)
    {
        if(!blend) glEnable(GL_BLEND);
        glBlendFunc(GL_ZERO, GL_SRC_COLOR);
        glColor3f(r, g, b);
        glBegin(GL_TRIANGLE_STRIP);
        glVertex2f(x, y);
        glVertex2f(x+w, y);
        glVertex2f(x, y+h);
        glVertex2f(x+w, y+h);
        glEnd();
        if(!blend) glDisable(GL_BLEND);
        else glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    }

    // HUD scale (WoW-style UI Scale, user call Nov 3): one factor for the
    // whole HUD pass. The HUD is drawn in a virtual space hudV units tall
    // (matrix glScalef(h/hudV) in gameplayhud); 1800 is today's virtual
    // height, i.e. factor 1.0. hudscale is the player's percent (Video
    // tab slider); hudscale_custom records whether they ever moved it.
    // Untouched, the factor follows the pixel-perfect formula
    // 768/screenHeight, clamped to [0.50, 1.0]: at 1080p that is 0.711
    // (~29% smaller linearly than today). The 0.50 floor keeps HUD text
    // readable (1440p pixel-perfect 0.533 is reachable; 4K's 0.356 is
    // not, by design: at 0.356 the ~12px slot keys would render ~4px).
    VARP(hudscale, 50, 100, 150);
    VARP(hudscale_custom, 0, 0, 1);
    static float hudscaleformula(int h) { return h > 0 ? clamp(768.0f/float(h), 0.50f, 1.0f) : 1.0f; }
    float hudscalefactor(int h) { return hudscale_custom ? hudscale/100.0f : hudscaleformula(h); }
    float hudvirtualheight(int h) { return 1800.0f/hudscalefactor(h); }
    ICOMMAND(resethudscale, "", (), { hudscale = int(hudscaleformula(scr_h)*100.0f + 0.5f); hudscale_custom = 0; });
    ICOMMAND(synchudscale, "", (), { if(!hudscale_custom) hudscale = int(hudscaleformula(scr_h)*100.0f + 0.5f); });

    float abovegameplayhud(int w, int h)
    {
        switch(hudplayer()->state)
        {
            case CS_EDITING:
            case CS_SPECTATOR:
                return 1;
            default:
                return 1650.0f/1800.0f;
        }
    }

    void drawometer(float progress, float size, vec pos, vec color)
    {
        glPushMatrix();
        glColor3fv(color.v);
        glTranslatef(pos.x, pos.y, 0);
        glScalef(size, size, 1);

        int angle = progress*360.f;
        int loops = angle/45;
        angle %= 45;
        float x = 0, y = -.5;
        settexture("data/hud/meter.png");

        glBegin(GL_TRIANGLE_FAN);
        glTexCoord2f(.5, .5);    glVertex2f(0, 0);
        glTexCoord2f(.5, 0);    glVertex2f(x, y);
        loopi(loops)
        {
            y==0||y==x? y -= x: x += y; // y-x==0
            glTexCoord2f(x+.5, y+.5);    glVertex2f(x, y);
        }

        if (angle)
        {
            float ang = sinf(angle*RAD)*(sqrtf(powf(x, 2)+powf(y, 2)));
            if (y==0||y==x) { (x < 0)? y += ang : y -= ang; } // y-x==0
            else { (y < 0)? x -= ang: x += ang; }
            glTexCoord2f(x+.5, y+.5);    glVertex2f(x, y);
        }
        glEnd();

        glPopMatrix();
    }

    void drawspinner(const char *tex, float yaw, int x, int y, float s, float blend, const vec &colour)
    {
        float tx = sinf(RAD*yaw), ty = -cosf(RAD*yaw), ts = s*sqrt(2);
        vec pos = vec(x+tx, y+ty, 0);
        settexture(tex, 3);
        glColor4f(colour.x, colour.y, colour.z, blend);
        glBegin(GL_TRIANGLE_STRIP);
        loopk(4)
        {
            vec norm;
            switch(k)
            {
                case 0: vecfromyawpitch(yaw, 0, 1, -1, norm);   glTexCoord2f(0, 1); break;
                case 1: vecfromyawpitch(yaw, 0, 1, 1, norm);    glTexCoord2f(1, 1); break;
                case 2: vecfromyawpitch(yaw, 0, -1, -1, norm);  glTexCoord2f(0, 0); break;
                case 3: vecfromyawpitch(yaw, 0, -1, 1, norm);   glTexCoord2f(1, 0); break;
            }
            norm.z = 0; norm.normalize().mul(ts).add(pos);
            glVertex2f(norm.x, norm.y);
        }
        glEnd();
    }

    vector<hudevent> hudevents;

    void drawhudevents(fpsent *d, int w, int h)
    {
        if (d != player1) return;
        if (d->state != CS_ALIVE)
        {
            hudevents.shrink(0);
            return;
        }
        float rw = ((float)w / ((float)h/hudvirtualheight(h))) /*, rh = hudV*/;
        float iw = rw+512.f, ix = 256;

        loopi(hudevents.length())
        {
            if (lastmillis-hudevents[i].millis > 2000)
            {
                hudevents.remove(i);
                if (hudevents.length()) hudevents[0].millis = lastmillis;
                continue;
            }

            float x = clamp((lastmillis-hudevents[i].millis)-1000.f, -1000.f, 1000.f);
            x = ((x<0? min(x+500.f, 0.f): max(x-500.f, 0.f))+500)/1000*iw -ix;
            float y = 350;

            Texture *i_special = NULL;
            switch (hudevents[i].type)
            {
                case HET_HEADSHOT:
                    i_special = textureload("data/hud/blip_blue_skull.png", 0, true, false);
                    break;
                case HET_DIRECTHIT:
                    i_special = textureload("data/hud/blip_blue_flag.png", 0, true, false);
                    break;
                default:
                case HET_KILL:
                    i_special = textureload("data/hud/blip_blue_dead.png", 0, true, false);
                    break;
            }
            float sw = i_special->xs/2,
                  sh = i_special->ys;

            glBindTexture(GL_TEXTURE_2D, i_special->id);
            glColor4f(1.f, 1.f, 1.f, 1.f);

            glBegin(GL_TRIANGLE_STRIP);
            glTexCoord2f(0, 0); glVertex2f(x-sw,       y);
            glTexCoord2f(1, 0); glVertex2f(x+sw,       y);
            glTexCoord2f(0, 1); glVertex2f(x-sw,       y+sh);
            glTexCoord2f(1, 1); glVertex2f(x+sw,       y+sh);
            glEnd();
            break;
        }
    }

    FVARP(a_scale, 0, 1.2f, 100);
    FVARP(i_round_scale, 0, 1, 100);

    void drawroundicon(int w,int h)
    {
        static Texture *i_round = NULL;
        if (!i_round) i_round = textureload("data/hud/round.png", 0, true, false);
        static Texture *i_roundnum = NULL;
        if (!i_roundnum) i_roundnum = textureload("data/hud/roundnum.png", 0, true, false);

        glPushMatrix();
        glScalef(a_scale, a_scale, 1);

        float x = 230,
              y = 1700/a_scale - i_round->ys/a_scale;
        float sw = 200*i_round_scale, sh = 100*i_round_scale;

        drawometer(min((float)(cmode ? cmode->getRemain() : 0)/(float)(max(1, cmode ? cmode->getTotal() : 1)), 1.f), 150, vec(x+120, y-80, 0), vec(1, 0, 0));

        glColor4f(1.f, 1.f, 1.f, 1.f);

        // draw "round" icon
        glBindTexture(GL_TEXTURE_2D, i_round->id);

        glBegin(GL_TRIANGLE_STRIP);
        glTexCoord2f(0, 0); glVertex2f(x,          y);
        glTexCoord2f(1, 0); glVertex2f(x+sw,       y);
        glTexCoord2f(0, 1); glVertex2f(x,          y+sh);
        glTexCoord2f(1, 1); glVertex2f(x+sw,       y+sh);
        glEnd();

        // draw round number (fingers)
        x += sw+10;
        y -= sh/2.5;

        float rxscale = min(740.f/max(1, (cmode ? cmode->getRound() : 0)*40-((cmode ? cmode->getRound() : 0)/5)*15), 1.f);
        x /= rxscale;
        glScalef(rxscale, 1, 1);

        glBindTexture(GL_TEXTURE_2D, i_roundnum->id);
        sw = 75*i_round_scale;
        sh = 150*i_round_scale;

        for(int i=0; i<(cmode ? cmode->getRound() : 0); i++)
        {
            if(i%5 == 4)
            {
                float tempx = x-(50*3);
                float tempy = y-20;
                glBegin(GL_TRIANGLE_STRIP);
                glTexCoord2f(0, 0); glVertex2f(tempx+(180.f),   tempy);
                glTexCoord2f(1, 0); glVertex2f(tempx+(220.f),   tempy+(sh*.6f));
                glTexCoord2f(0, 1); glVertex2f(tempx,           tempy+(sh*.8f));
                glTexCoord2f(1, 1); glVertex2f(tempx+(40.f),    tempy+(sh*1.3f));
                glEnd();
                x += 25;
            }
            else
            {
                glBegin(GL_TRIANGLE_STRIP);
                glTexCoord2f(0, 0); glVertex2f(i%5 < 2 ? x+sw : x, y);
                glTexCoord2f(1, 0); glVertex2f(i%5 < 2 ? x : x+sw, y);
                glTexCoord2f(0, 1); glVertex2f(i%5 < 2 ? x+sw : x, y+sh);
                glTexCoord2f(1, 1); glVertex2f(i%5 < 2 ? x : x+sw, y+sh);
                glEnd();
                x += 40;
            }
        }
        glPopMatrix();
    }

    VARP(ammohud, 0, 1, 1);
    FVARP(ammo_bar_scale, 0, 1.9f, 100);

    int lastslot = -1, flip[10] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    void drawammohud(fpsent *d, int w, int h)
    {
        float rw = ((float)w / ((float)h/hudvirtualheight(h))), rh = hudvirtualheight(h), sz = HICON_SIZE;
        glColor4f(1.f, 1.f, 1.f, 1.f);

        // draw ammo bar

        static Texture *ammo_bar = NULL;
        if (d->isInfected()) ammo_bar = textureload("data/hud/ammo_bar_inf.png", 0, true, false);
        else ammo_bar = textureload("data/hud/ammo_bar.png", 0, true, false);
        glBindTexture(GL_TEXTURE_2D, ammo_bar->id);

        float aw = 512*ammo_bar_scale, ah = 256*ammo_bar_scale, ax = rw - aw, ay = rh - ah;

        if(!d->isInfected()) glColor4f(colorteam[dteamnum(d)][0], colorteam[dteamnum(d)][1], colorteam[dteamnum(d)][2], 1.f);
        else glColor4f(1.f, 1.f, 1.f, 0.5f);
        glBegin(GL_TRIANGLE_STRIP);
        glTexCoord2f(0, 0); glVertex2f(ax    ,    ay);
        glTexCoord2f(1, 0); glVertex2f(ax+aw,    ay);
        glTexCoord2f(0, 1); glVertex2f(ax    ,    ay+ah);
        glTexCoord2f(1, 1); glVertex2f(ax+aw,    ay+ah);
        glEnd();

        glPushMatrix();
        glScalef(2.f, 2.f, 1.f);

        // draw ammo count

        char tcx[10];
        int tcw, tch;
        sprintf(tcx, "%d", d->ammo[d->gunselect]);
        text_bounds(tcx, tcw, tch);
        if(d->ammo[d->gunselect] > 0) draw_text(tcx, (int)rw/2 - 80 - tcw/2, (rh-260-tch)/2);

        // draw bullets

        if (d->gunselect != WEAP_FIST && d->gunselect < WEAP_BITE)
        {
            const char *ammotex[10][2] = {
                { "data/hud/ammo_sg_a.png", "data/hud/ammo_sg_b.png" }, // SLUGSHOT
                { "data/hud/ammo_mg_a.png", "data/hud/ammo_mg_b.png" }, // MG
                { "data/hud/ammo_rl_a.png", "data/hud/ammo_rl_b.png" }, // ROCKETL
                { "data/hud/ammo_sr_a.png", "data/hud/ammo_sr_b.png" }, // SNIPER
                { "data/hud/ammo_ft_a.png", "data/hud/ammo_ft_b.png" }, // FLAMEJET
                { "data/hud/ammo_cb_a.png", "data/hud/ammo_cb_b.png" }, // CROSSBOW
                { "data/hud/ammo_gl_a.png", "data/hud/ammo_gl_b.png" }, // GRENADIER
                { "data/hud/ammo_hl_a.png", "data/hud/ammo_hl_b.png" }, // HEALER
                { "data/hud/ammo_rl_a.png", "data/hud/ammo_rl_b.png" }, // MORTAR
                { "data/hud/ammo_pt_a.png", "data/hud/ammo_pt_b.png" } // PISTOL
            };

            static Texture *ammo_bullet = NULL;
            int wmax = GUN_AMMO_MAX(d->gunselect), curslot = max(d->gunselect-1, 0), ammopx = 315,
                step[10] = { 20, 15, 35, 15, 21, 15, 45, 21, 35, 15 }, loopamt = floor(ammopx/step[curslot]);
            float size = 64, sx = (int)rw/2 - 480+(ammopx-min(step[curslot]*loopamt, ammopx)), sy = (rh-260-tch)/2, col[2] = { 1.f, 1.f };
            bool spent = false;

            if(curslot != lastslot) loopi(10) { flip[i] = rnd(2); }
            loopi(min(loopamt, wmax)) // loop 21 times or max ammo if lower
            {
                spent = i < loopamt-d->ammo[d->gunselect];
                ammo_bullet = textureload(ammotex[curslot][spent ? 1 : 0], 0, true, false);
                loopk(2) col[k] = spent ? (k ? 0.75f : 0.5f) : 1.f;
                glColor4f(col[0], col[0], col[0], col[1]);
                glBindTexture(GL_TEXTURE_2D, ammo_bullet->id);
                glBegin(GL_TRIANGLE_STRIP);
                glTexCoord2f(0, 0); glVertex2f(flip[i%10] ? sx+size : sx, sy);
                glTexCoord2f(1, 0); glVertex2f(flip[i%10] ? sx : sx+size,    sy);
                glTexCoord2f(0, 1); glVertex2f(flip[i%10] ? sx+size : sx, sy+size);
                glTexCoord2f(1, 1); glVertex2f(flip[i%10] ? sx : sx+size,    sy+size);
                glEnd();
                sx += step[curslot];
            }
            lastslot = curslot;
        }
        glPopMatrix();

        // draw weapon icons

        glPushMatrix();
        float xup = (rw-1000+sz)*1.5f, yup = HICON_Y*1.5f+8;
        glScalef(1/1.5f, 1/1.5f, 1);
        loopi(NUMWEAPS)
        {
            int gun = (i+1)%NUMWEAPS, index = weapons[gun].icon;
            if (!WEAP_USABLE(gun)) continue;
            if (gun == d->gunselect)
            {
                drawicon(index, xup - 30, yup - 60, 180);
                xup += sz * 1.5;
                continue;
            }
            if (!d->ammo[gun]) continue;

            drawicon(index, xup, yup, sz);
            xup += sz * 1.5;
        }
        glPopMatrix();
    }

    void drawhudbody(float x, float y, float sx, float sy, float ty)
    {
        glBegin(GL_TRIANGLE_STRIP);
        glTexCoord2f(0, ty); glVertex2f(x    ,    y);
        glTexCoord2f(1, ty); glVertex2f(x+sx,    y);
        glTexCoord2f(0, 1);  glVertex2f(x    ,    y+sy);
        glTexCoord2f(1, 1);  glVertex2f(x+sx,    y+sy);
        glEnd();
    }

    VARP(gunwaithud, 0, 1, 1);
    FVARP(gunwaitft_scale, 0, 1.f, 100);

    void drawcrosshairhud(fpsent *d, int w, int h)
    {
        if (!gunwaithud || d->gunwait <= 300 || d->isInfected()) return;

        float mwait = ((float)(lastmillis-d->lastaction)*(float)(lastmillis-d->lastaction))/((float)d->gunwait*(float)d->gunwait);
        mwait = clamp(mwait, 0.f, 1.f);

        //static Texture *gunwaitt = NULL;
        //if (!gunwaitt) gunwaitt = textureload("data/hud/gunwait.png", 0, true, false);
        static Texture *gunwaitft = NULL;
        if (!gunwaitft) gunwaitft = textureload("data/hud/gunwait_filled.png", 0, true, false);
        int size = 128*gunwaitft_scale;

        float rw = ((float)w / ((float)h/hudvirtualheight(h))), rh = hudvirtualheight(h);
        float scale = a_scale * 1.6;
        float x = (rw/scale)/2.f+100, y = (rh-size*2.f)/(scale*2.f);

        glPushMatrix();
        glScalef(scale, scale, 1);
        glColor4f(1.0f, 1.0f, 1.0f, 0.5);

        //glBindTexture(GL_TEXTURE_2D, gunwaitt->id);
        //drawhudbody(x, y, gunwaitt->xs, gunwaitt->ys, 0);

        glBindTexture(GL_TEXTURE_2D, gunwaitft->id);
        drawhudbody(x, y + (1-mwait) * size, size, mwait * size, 1-mwait);

        glPopMatrix();
    }

    VARP(hudplayers, 0, 1, 1);

    void drawhudplayers(fpsent *d, int w, int h)
    {
        #define loopscoregroup(o, b) \
        loopv(sg->players) \
        { \
            fpsent *o = sg->players[i]; \
            b; \
        }

        int numgroups = groupplayers();
        if (numgroups <= 1) return;

        if (!hudplayers) return;

        scoregroup *sg = NULL;
        loopi(numgroups) if (!strcmp(groups[i]->team, d->team)) sg = groups[i];
        if (!sg) return;

        pushfont();
        settextscale(0.6);

        int numplayers = min(sg->players.length(), 9);
        int x = int(hudvirtualheight(h)*w/h) - 500, y = 540;
        
        string bufs[numplayers];

        int stepw, steph;
        text_bounds("", stepw, steph);
        int endh = steph * numplayers;
        
        loopi(numplayers)
        {
            fpsent *o = sg->players[i];
            formatstring(bufs[i])("%s: %s%s", colorname(o), TEAM_COLOR_TEXT(o->team), game::getplayerclassinfo(o).name);
            int boundw, boundh;
            text_bounds(bufs[i], boundw, boundh);
            stepw = max(stepw, boundh);
        }
        
        static Texture *teamhudbg = NULL;
        if (!teamhudbg) teamhudbg = textureload("data/hud/teamhudbg.png", 0, true, false);
        glBindTexture(GL_TEXTURE_2D, teamhudbg->id);

        glColor4f(colorteam[dteamnum(d)][0], colorteam[dteamnum(d)][1], colorteam[dteamnum(d)][2], 0.5f);

        glBegin(GL_TRIANGLE_STRIP);

        glTexCoord2f(0.f, 0.f); glVertex2f(x-10,  y-10);
        glTexCoord2f(1.f, 0.f); glVertex2f(x+460, y-10);
        glTexCoord2f(0.f, 1.f); glVertex2f(x-10,  y+endh);
        glTexCoord2f(1.f, 1.f); glVertex2f(x+460, y+endh);

        glEnd();

        loopi(numplayers)
        {
            fpsent *o = sg->players[i];
            draw_textx("%d", x, y, 255, 255, 255, 244, TEXT_LEFT_JUSTIFY, -1, -1, o->frags);
            draw_text(bufs[i], x+stepw, y, 255, 255, 255, 244, -1, -1);
            y += steph;
        }

        popfont();
    }

    int lastguts=0, lastgutschangemillis=0, lastgutschange=0;
    FVARP(h_body_scale, 0, 1, 100);

    // --- RPG: Shattered Shield inventory (milestone step 4, additive; see src/rpg) ---
    // RPG HUD overlay, drawn on RPG maps only: health + mana bars skinned with
    // the kit art, the two ability icons with live cooldown feedback. This
    // replaces the FPS ammo/health readouts while in RPG play (those are gated
    // off on RPG maps below); the FPS HUD is untouched everywhere else.
    static Texture *rpg_loadtex(const char *path) { return textureload(path, 3, true, false); }
    static void rpg_fillrect(float x, float y, float w, float h, float r, float g, float b, float a = 1.0f)
    {
        glDisable(GL_TEXTURE_2D);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glColor4f(r, g, b, a);
        glBegin(GL_QUADS);
        glVertex2f(x, y); glVertex2f(x+w, y); glVertex2f(x+w, y+h); glVertex2f(x, y+h);
        glEnd();
        glEnable(GL_TEXTURE_2D);
    }
    // TEST-ONLY: direct walk control (the `forward` console command does not move the headless player; this sets the physics flag directly).
    ICOMMAND(rpgwalk, "i", (int *d), { if(player1) { player1->k_up = *d!=0; player1->move = *d!=0 ? 1 : 0; } });

    // --- character select (ITEM 5): CubeScript bindings for the menu ---
    // rpg_charlist populates aliases: rpg_charn (count), rpg_charname0..2, rpg_charlevel0..2, rpg_chararch0..2, rpg_charmodel0..2 (dir name) and rpg_charmodelidx0..2 (playermodel INDEX; resolved data-driven from data/game_fps.cfg playermodeldir<i> aliases, so new archetypes only need playermodeldir entries to resolve)
    // Separate-model rule (Ed, Nov 15): each class loads ONLY its own
    // model from its own folder. A model dir that is not registered in
    // game_fps.cfg playermodeldir must NEVER silently fall back to
    // index 0 (ranger_male) — that is the "one model for both" bug
    // (Note 112): a Warrior whose dir fails to resolve renders as a
    // Ranger, and its Warrior armor then mismatches the Ranger body
    // (sameskeleton FALSE -> LINK_TAG, broken body). Return -1 on
    // failure, mirroring the server-side rpg_modelidx, so callers
    // must handle the miss explicitly instead of loading Ranger.
    static int rpg_modelidx(const char *modeldir)
    {
        if(!modeldir || !modeldir[0]) return -1;
        for(int i = 0; i < 32; i++)
        {
            defformatstring(an)("playermodeldir%d", i);
            const char *d = getalias(an);
            if(!d || !d[0]) break;
            if(!strcmp(modeldir, d)) return i;
        }
        return -1;
    }
    // v0.1.8: current character's archetype (for class-aware HUD)
    ICOMMAND(rpg_myarch, "", (),
    {
        char arch[32]; arch[0] = '\0';
        if(player1 && player1->name[0]) rpg::chararchetype(player1->name, arch, sizeof(arch));
        result(arch);
    });
    // Account login (protocol 280, Dec 12): online-only. The
    // account is the identity (characters owned by
    // "acct:<username>" server-side); the persistent per-install
    // client id (rpg_clientid.txt in the engine home dir, next to
    // rpg.db, a random 32-hex string generated once on first run)
    // is only an identifier naming pre-account local rows so the
    // server can transfer/import them into the account. It is
    // sent with N_RPG_HELLO at SERVINFO time, inside N_RPG_LOGIN,
    // and inside every character request. The CHARACTER NAME is
    // the unique key server-side (characters.name PRIMARY KEY):
    // creation checks it, deletion frees it.
    //
    // Routing: list/create/delete/enter require a remote server
    // link AND a logged-in account, over direct packets
    // (pre-N_CONNECT safe — addmsg drops pre-N_CONNECT messages).
    // Replies are async: the handlers below populate the
    // rpg_char* aliases and drive the menu. There is no local
    // fallback: offline or logged out, the commands set
    // rpg_loginerror and stay on the login/main screens. The
    // local rpg.db is only an import source.
    static string rpg_clientid_buf = "";
    static bool rpg_clientid_loaded = false;

    const char *rpg_clientid()
    {
        if(rpg_clientid_loaded) return rpg_clientid_buf;
        rpg_clientid_loaded = true;
        rpg_clientid_buf[0] = '\0';
        const char *p = findfile("rpg_clientid.txt", "w");
        if(p && p[0])
        {
            FILE *f = fopen(p, "r");
            if(f)
            {
                char line[64]; line[0] = '\0';
                if(fgets(line, sizeof(line), f))
                {
                    // strip trailing newline/space
                    int n = (int)strlen(line);
                    while(n > 0 && (line[n-1] == '\n' || line[n-1] == '\r' || line[n-1] == ' ' || line[n-1] == '\t')) line[--n] = '\0';
                    if(n == 32) copystring(rpg_clientid_buf, line, sizeof(rpg_clientid_buf));
                }
                fclose(f);
            }
            if(!rpg_clientid_buf[0])
            {
                // First run: 128 bits from the engine PRNG + clock, as hex.
                unsigned a = (unsigned)rnd(0x7fffffff), b = (unsigned)rnd(0x7fffffff), c = (unsigned)rnd(0x7fffffff), d = (unsigned)(time(NULL) & 0xffffffff);
                formatstring(rpg_clientid_buf)("%08x%08x%08x%08x", a, b, c, d);
                FILE *w = fopen(p, "w");
                if(w) { fputs(rpg_clientid_buf, w); fclose(w); }
                conoutf("rpg: new client id %s (saved to %s)", rpg_clientid_buf, p);
            }
        }
        if(!rpg_clientid_buf[0])
        {
            // No writable home dir: fall back to a per-process id (the
            // server still enforces name uniqueness; only the "my
            // characters" scoping degrades to this session).
            formatstring(rpg_clientid_buf)("tmp-%08x%08x", (unsigned)rnd(0x7fffffff), (unsigned)(time(NULL) & 0xffffffff));
            conoutf("rpg: no client id file, using session id %s", rpg_clientid_buf);
        }
        return rpg_clientid_buf;
    }

    // --- account login (protocol 280, Dec 12): online-only ---
    // The server account is the identity; characters are owned by
    // "acct:<username>" server-side. The remembered session token
    // lives in rpg_account.txt (username + token, engine home dir
    // next to rpg_clientid.txt) and auto-logs-in on every HELLO,
    // including the battleground redirect reconnect. Aliases for
    // the menus: rpg_loggedin (0/1), rpg_accountname,
    // rpg_loginerror (display text, "" = none),
    // rpg_resetcode_shown (plain reset code after create/reset,
    // "" otherwise). The local rpg.db is only an import source:
    // charlist sends local rows for the server to register into
    // the account, and create/delete mirror locally for the
    // model lookup. No local list/create/delete/enter fallback.
    static string rpg_account_name = "";
    static string rpg_account_token = "";
    static bool rpg_account_loggedin = false;
    static bool rpg_account_loaded = false;
    static bool rpg_login_pending = false;

    static void rpg_account_aliases()
    {
        defformatstring(cmd)("alias rpg_loggedin %d", rpg_account_loggedin ? 1 : 0); execute(cmd);
        defformatstring(an)("alias rpg_accountname (concatword \"%s\")", rpg_account_name); execute(an);
    }
    // Display text only: callers pass fixed literals (never wire
    // text), so the CubeScript string is safe by construction.
    static void rpg_login_error_set(const char *display)
    {
        defformatstring(cmd)("alias rpg_loginerror \"%s\"", display ? display : ""); execute(cmd);
    }
    static void rpg_resetcode_alias(const char *code)
    {
        // Reset codes are [0-9A-F-] by construction; validate
        // anyway before putting wire text into CubeScript.
        bool valid = code && code[0];
        if(valid) for(const char *c = code; *c; c++)
            if(!((*c >= '0' && *c <= '9') || (*c >= 'A' && *c <= 'F') || *c == '-')) valid = false;
        defformatstring(cmd)("alias rpg_resetcode_shown (concatword \"%s\")", valid ? code : ""); execute(cmd);
    }
    static void rpg_account_load()
    {
        if(rpg_account_loaded) return;
        rpg_account_loaded = true;
        const char *p = findfile("rpg_account.txt", "w");
        if(p && p[0])
        {
            FILE *f = fopen(p, "r");
            if(f)
            {
                char user[64] = "", token[128] = "";
                if(fgets(user, sizeof(user), f) && fgets(token, sizeof(token), f))
                {
                    int n = (int)strlen(user);
                    while(n > 0 && (user[n-1] == '\n' || user[n-1] == '\r' || user[n-1] == ' ' || user[n-1] == '\t')) user[--n] = '\0';
                    n = (int)strlen(token);
                    while(n > 0 && (token[n-1] == '\n' || token[n-1] == '\r' || token[n-1] == ' ' || token[n-1] == '\t')) token[--n] = '\0';
                    bool uvalid = strlen(user) >= 3 && strlen(user) <= 24;
                    for(const char *c = user; uvalid && *c; c++)
                        uvalid = (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '_';
                    bool tvalid = strlen(token) == 64;
                    for(const char *c = token; tvalid && *c; c++)
                        tvalid = (*c >= '0' && *c <= '9') || (*c >= 'a' && *c <= 'f');
                    if(uvalid) copystring(rpg_account_name, user, sizeof(rpg_account_name));
                    if(uvalid && tvalid) copystring(rpg_account_token, token, sizeof(rpg_account_token));
                }
                fclose(f);
            }
        }
        rpg_account_aliases();
        rpg_login_error_set("");
        rpg_resetcode_alias("");
    }
    static void rpg_account_save()
    {
        const char *p = findfile("rpg_account.txt", "w");
        if(!p || !p[0]) return;
        FILE *w = fopen(p, "w");
        if(w) { fprintf(w, "%s\n%s\n", rpg_account_name, rpg_account_token); fclose(w); }
    }
    static void rpg_account_forget_token()
    {
        rpg_account_token[0] = '\0';
        const char *p = findfile("rpg_account.txt", "w");
        if(p && p[0]) remove(p);
    }
    static void rpg_charlist_server();
    static void rpg_clear_server_cache(); // defined with the charlist cache below
    // Send N_RPG_LOGIN (direct packet: pre-N_CONNECT safe, and
    // logout also works in-world). Returns false with the login
    // error alias set when there is no server link.
    static bool rpg_send_login(int mode, const char *user, const char *secret, const char *extra)
    {
        if(rpg_login_pending) return false;
        if(!isconnected(false, false))
        {
            rpg_login_error_set("Connecting to the server, try again in a moment.");
            rpg_start_autoconnect();
            execute("showgui login");
            return false;
        }
        rpg_login_pending = true;
        packetbuf p(MAXTRANS, ENET_PACKET_FLAG_RELIABLE);
        putint(p, N_RPG_LOGIN);
        putint(p, mode);
        sendstring(user ? user : "", p);
        sendstring(secret ? secret : "", p);
        sendstring(extra ? extra : "", p);
        sendstring(rpg_clientid(), p);
        sendclientpacket(p.finalize(), 1);
        return true;
    }
    // LOGINOK reply. Empty token = logout ack. bgredirect: the
    // redirect re-enter (client.cpp) owns the screen, no menu gui.
    void rpg_on_loginok(const char *username, const char *token, const char *resetcode, bool bgredirect)
    {
        rpg_login_pending = false;
        rpg_login_error_set("");
        if(!token || !token[0])
        {
            rpg_account_loggedin = false;
            rpg_clear_server_cache();
            rpg_account_forget_token();
            rpg_resetcode_alias("");
            rpg_account_aliases();
            conoutf("rpg: logged out");
            if(rpg_introsent()) { disconnect(); localdisconnect(); }
            execute("showgui login");
            return;
        }
        rpg_account_loggedin = true;
        if(username && username[0]) copystring(rpg_account_name, username, sizeof(rpg_account_name));
        copystring(rpg_account_token, token, sizeof(rpg_account_token));
        rpg_account_save();
        rpg_account_aliases();
        conoutf("rpg: logged in as %s", rpg_account_name);
        rpg_clear_server_cache(); // never show a previous account's list
        // Fetch the account's characters (also imports local rows
        // into the account server-side) so select is ready.
        rpg_charlist_server();
        if(bgredirect) return;
        if(resetcode && resetcode[0])
        {
            rpg_resetcode_alias(resetcode);
            execute("showgui resetcode");
        }
        else
        {
            rpg_resetcode_alias("");
            if(!rpg_introsent()) execute("showgui main");
        }
    }
    // LOGINFAIL reply: reason is a code, mapped to fixed display
    // text here (wire text never reaches CubeScript).
    void rpg_on_loginfaill(const char *reason, bool bgredirect)
    {
        rpg_login_pending = false;
        if(rpg_account_loggedin && reason && !strcmp(reason, "alreadyconnected")) return; // duplicate attempt race
        rpg_account_loggedin = false;
        const char *display = "Login failed. Try again.";
        if(reason)
        {
            if(!strcmp(reason, "badusername")) display = "Username must be 3-24 letters, numbers or underscores.";
            else if(!strcmp(reason, "weakpassword")) display = "Password must be at least 6 characters.";
            else if(!strcmp(reason, "usertaken")) display = "That username is taken.";
            else if(!strcmp(reason, "badcredentials")) display = "Wrong username or password.";
            else if(!strcmp(reason, "badtoken")) display = "Your saved login expired. Log in again.";
            else if(!strcmp(reason, "badresetcode")) display = "That reset code is not valid.";
            else if(!strcmp(reason, "ratelimited")) display = "Too many attempts. Wait a minute and try again.";
            else if(!strcmp(reason, "notloggedin")) display = "Log in to your account first.";
            else if(!strcmp(reason, "alreadyconnected")) display = "Already logged in.";
            else if(!strcmp(reason, "servererror")) display = "The server could not process the login. Try again.";
        }
        if(reason && (!strcmp(reason, "badtoken") || !strcmp(reason, "notloggedin")))
            rpg_account_forget_token(); // dead token: stop auto-trying it
        rpg_account_aliases();
        rpg_login_error_set(display);
        conoutf("rpg: login refused: %s", display);
        if(bgredirect || !rpg_introsent()) execute("showgui login");
    }
    ICOMMAND(rpg_login, "ss", (char *user, char *pass),
    {
        rpg_account_load();
        if(rpg_account_loggedin) { execute("showgui main"); return; }
        if(!user || !user[0] || !pass || !pass[0])
        {
            rpg_login_error_set("Enter your username and password.");
            execute("showgui login");
            return;
        }
        rpg_login_error_set("");
        rpg_send_login(0, user, pass, "");
    });
    ICOMMAND(rpg_createaccount, "ss", (char *user, char *pass),
    {
        rpg_account_load();
        if(rpg_account_loggedin) { execute("showgui main"); return; }
        if(!user || !user[0] || !pass || !pass[0])
        {
            rpg_login_error_set("Choose a username and password.");
            execute("showgui login");
            return;
        }
        rpg_login_error_set("");
        rpg_send_login(1, user, pass, "");
    });
    ICOMMAND(rpg_resetpassword, "sss", (char *user, char *code, char *newpass),
    {
        rpg_account_load();
        if(!user || !user[0] || !code || !code[0] || !newpass || !newpass[0])
        {
            rpg_login_error_set("Enter your username, reset code and a new password.");
            execute("showgui login");
            return;
        }
        rpg_login_error_set("");
        rpg_send_login(3, user, code, newpass);
    });
    ICOMMAND(rpg_logout, "", (),
    {
        rpg_account_load();
        if(isconnected(false, false) && rpg_account_loggedin)
        {
            // Server revokes the token and acks with LOGINOK +
            // empty token; the handler clears the saved token,
            // disconnects if in-world, and shows the login gui.
            rpg_send_login(4, rpg_account_name, rpg_account_token, "");
            return;
        }
        // Not connected/logged in: forget the remembered token
        // locally (the server copy expires on its own).
        rpg_account_loggedin = false;
        rpg_account_forget_token();
        rpg_resetcode_alias("");
        rpg_account_aliases();
        rpg_login_error_set("");
        execute("showgui login");
    });

    // Send N_RPG_HELLO: register this install's client id with the
    // server before N_CONNECT (direct packet: N_CONNECT has not
    // been sent yet, so addmsg would drop it), then auto-login
    // with the remembered token when one is saved. No character
    // list is requested until LOGINOK. Returns true when a token
    // login was sent (the BG redirect waits for its LOGINOK).
    bool rpg_send_hello()
    {
        if(!isconnected()) return false;
        packetbuf p(MAXTRANS, ENET_PACKET_FLAG_RELIABLE);
        putint(p, N_RPG_HELLO);
        sendstring(rpg_clientid(), p);
        sendclientpacket(p.finalize(), 1);
        if(!isconnected(false, false)) return false; // local listen server: no account flow
        rpg_account_load();
        rpg_account_aliases();
        // SERVINFO means a brand-new server connection: any
        // loggedin flag is stale from the previous server (BG
        // redirect), so always token-login when a token is saved.
        if(rpg_account_name[0] && rpg_account_token[0])
            return rpg_send_login(2, rpg_account_name, rpg_account_token, "");
        if(!rpg_account_loggedin && !rpg_introsent()) execute("showgui login");
        return false;
    }

    // --- character select aliases (shared by the local + server paths) ---
    static void rpg_setcharlist(char names[3][64], int levels[3], char archs[3][32], char models[3][64], int n)
    {
        defformatstring(cmd)("alias rpg_charn %d", n); execute(cmd);
        loopi(3)
        {
            defformatstring(an)("alias rpg_charname%d (concatword \"%s\")", i, i < n ? names[i] : ""); execute(an);
            defformatstring(al)("alias rpg_charlevel%d %d", i, i < n ? levels[i] : 0); execute(al);
            defformatstring(aa)("alias rpg_chararch%d (concatword \"%s\")", i, i < n ? archs[i] : ""); execute(aa);
            defformatstring(am)("alias rpg_charmodel%d (concatword \"%s\")", i, i < n ? models[i] : ""); execute(am);
            defformatstring(mi)("alias rpg_charmodelidx%d %d", i, i < n ? rpg_modelidx(models[i]) : -1); execute(mi);
        }
    }
    // Last server-side character list (the reply cache). The menu
    // shows this while a fresh list is in flight.
    static char rpg_server_names[3][64];
    static int rpg_server_levels[3];
    static char rpg_server_archs[3][32];
    static char rpg_server_models[3][64];
    static int rpg_server_n = 0;
    static void rpg_clear_server_cache() { rpg_server_n = 0; }
    static bool rpg_charlist_pending = false;
    // Pending server create: the name/model the reply belongs to, so
    // the success path can mirror the character into the local DB
    // (solo fallback) and the failure path can report the name.
    static string rpg_create_pending_name = "";
    static string rpg_create_pending_arch = "";
    static string rpg_create_pending_model = "";
    static bool rpg_create_pending = false;
    // Pending server delete: the name the reply belongs to.
    static string rpg_delete_pending_name = "";
    static bool rpg_delete_pending = false;

    // Online-only (protocol 280): no local character list. The
    // select screen shows the account's server list, or empty.
    static void rpg_charlist_empty()
    {
        char names[3][64]; int levels[3]; char archs[3][32]; char models[3][64];
        loopi(3) { names[i][0] = '\0'; levels[i] = 0; archs[i][0] = '\0'; models[i][0] = '\0'; }
        rpg_setcharlist(names, levels, archs, models, 0);
    }


    // --- Getting Started tutorial pending/seen (Dec 15 fix) ---
    // rpg_tutorial_pending was a SINGLE name slot: creating a second
    // character overwrote the first one's pending tutorial, and a
    // create reply that never arrived (disconnect/import/claim path)
    // never armed it at all -- Ed's father-in-law's brand-new account
    // got no tutorial. Both vars are now '|'-separated name lists.
    // Arming happens on create success AND on character-list receipt
    // for level-1 characters not yet seen, so a missed arm self-heals
    // at next login; closing moves the name pending -> seen.
    extern int rpg_tutorial_dontshow;
    extern char *rpg_tutorial_pending;
    extern char *rpg_tutorial_seen;
    static char rpg_tutorial_showing[64] = "";
    static bool rpg_tut_contains(const char *list, const char *name)
    {
        if(!list || !name || !name[0]) return false;
        size_t nlen = strlen(name);
        const char *s = list;
        while(*s)
        {
            const char *sep = strchr(s, '|');
            size_t len = sep ? (size_t)(sep - s) : strlen(s);
            if(len == nlen && !strncasecmp(s, name, len)) return true;
            if(!sep) break;
            s = sep + 1;
        }
        return false;
    }
    static void rpg_tut_add(const char *varname, const char *list, const char *name)
    {
        if(!name || !name[0] || rpg_tut_contains(list, name)) return;
        char buf[512];
        if(list && list[0]) formatstring(buf)("%s|%s", list, name);
        else copystring(buf, name, sizeof(buf));
        setsvar(varname, buf);
    }
    static void rpg_tut_remove(const char *varname, const char *list, const char *name)
    {
        if(!list || !name || !name[0]) return;
        char buf[512]; buf[0] = '\0';
        size_t nlen = strlen(name);
        const char *s = list;
        while(*s)
        {
            const char *sep = strchr(s, '|');
            size_t len = sep ? (size_t)(sep - s) : strlen(s);
            if(!(len == nlen && !strncasecmp(s, name, len)))
            {
                if(buf[0]) concatstring(buf, "|", sizeof(buf));
                char entry[64];
                if(len >= sizeof(entry)) len = sizeof(entry) - 1;
                memcpy(entry, s, len); entry[len] = '\0';
                concatstring(buf, entry, sizeof(buf));
            }
            if(!sep) break;
            s = sep + 1;
        }
        setsvar(varname, buf);
    }
    static void rpg_tutorial_arm(const char *name)
    {
        if(!name || !name[0]) return;
        if(rpg_tut_contains(rpg_tutorial_seen, name)) return;
        rpg_tut_add("rpg_tutorial_pending", rpg_tutorial_pending, name);
    }
    void rpg_tutorial_maybe_show(const char *name)
    {
        if(!name || !name[0] || rpg_tutorial_dontshow) return;
        if(!rpg_tut_contains(rpg_tutorial_pending, name)) return;
        copystring(rpg_tutorial_showing, name, sizeof(rpg_tutorial_showing));
        conoutf("rpg: tutorial: opening for new character '%s'", name);
        execute("lua_ui_frame_tutorial");
    }
    // Called by the tutorial panel on close (X or DONE). Manual opens
    // have no showing name and consume nothing.
    ICOMMAND(rpg_tutorial_closed, "", (),
    {
        if(rpg_tutorial_showing[0])
        {
            rpg_tut_remove("rpg_tutorial_pending", rpg_tutorial_pending, rpg_tutorial_showing);
            rpg_tut_add("rpg_tutorial_seen", rpg_tutorial_seen, rpg_tutorial_showing);
            rpg_tutorial_showing[0] = '\0';
            execute("writecfg");
        }
    });

    // Server character list: client id + our local character
    // details (\x1f-separated) so the server can import local
    // rows into the account / claim legacy rows for it. Direct
    // packet (pre-N_CONNECT safe). Login required.
    static void rpg_charlist_server()
    {
        if(!rpg_account_loggedin || !isconnected(false, false)) { rpg_charlist_empty(); return; }
        char names[3][64]; int levels[3]; int xps[3]; int coppers[3]; int embers[3]; char archs[3][32]; char models[3][64]; char hotbars[3][128];
        loopi(3) { names[i][0] = '\0'; levels[i] = 0; xps[i] = 0; coppers[i] = 0; embers[i] = 0; archs[i][0] = '\0'; models[i][0] = '\0'; hotbars[i][0] = '\0'; }
        int n = rpg::charlist_details(names, levels, xps, coppers, embers, archs, models, hotbars, 3);
        // Behind-scenes local import (Dec 12): each entry carries the
        // local row details so the server can register local-only
        // characters silently. Name-only entries from older clients
        // still claim legacy rows server-side.
        char localnames[1024]; localnames[0] = '\0';
        bool firstentry = true;
        loopi(n)
        {
            // Delete-resurrection fix (Dec 23 2026): never offer a
            // character whose server delete is still in flight for
            // behind-scenes import. A charlist refresh in that
            // window used to re-upload the just-deleted character
            // (its local row still existed then) and the server
            // re-registered it the same second; a stale list reply
            // re-mirroring the row locally must not reopen that.
            // (The server also tombstones deleted names, so a
            // stale row from another install cannot resurrect it
            // either; this keeps the common path clean.)
            if(rpg_delete_pending && rpg_delete_pending_name[0] && !strcasecmp(names[i], rpg_delete_pending_name)) continue;
            if(!firstentry) concatstring(localnames, "\x1f", sizeof(localnames));
            firstentry = false;
            defformatstring(entry)("%s|%d|%d|%d|%d|%s|%s|%s", names[i], levels[i], xps[i], coppers[i], embers[i], archs[i], models[i], hotbars[i]);
            concatstring(localnames, entry, sizeof(localnames));
        }
        // Mark the request in flight BEFORE sending: the local listen
        // server answers synchronously inside sendclientpacket
        // (localclienttoserver processes the packet inline, and the
        // reply handler runs before this function returns), so setting
        // pending after the send would overwrite the reply's clear and
        // the "Contacting server..." line would never go away.
        rpg_charlist_pending = true;
        execute("alias rpg_charlist_pending 1");
        packetbuf p(MAXTRANS, ENET_PACKET_FLAG_RELIABLE);
        putint(p, N_RPG_CHARLIST);
        sendstring(rpg_clientid(), p);
        sendstring(localnames, p);
        sendclientpacket(p.finalize(), 1);
        // Show the last server list while the fresh one is in flight
        // (empty on first run); the reply refreshes it. (In the local
        // case the reply has already run by now, and this re-shows the
        // just-updated cache — the handler refreshes it first.)
        rpg_setcharlist(rpg_server_names, rpg_server_levels, rpg_server_archs, rpg_server_models, rpg_server_n);
    }

    static void rpg_send_create(const char *name, const char *arch, const char *model)
    {
        copystring(rpg_create_pending_name, name, sizeof(rpg_create_pending_name));
        copystring(rpg_create_pending_arch, arch, sizeof(rpg_create_pending_arch));
        copystring(rpg_create_pending_model, model ? model : "", sizeof(rpg_create_pending_model));
        rpg_create_pending = true;
        packetbuf p(MAXTRANS, ENET_PACKET_FLAG_RELIABLE);
        putint(p, N_RPG_CHARCREATE);
        sendstring(name, p);
        sendstring(arch, p);
        sendstring(model ? model : "", p);
        sendstring(rpg_clientid(), p);
        sendclientpacket(p.finalize(), 1);
    }

    // Disconnect: clear menu request state and the account
    // session (the remembered token stays for auto-login on the
    // next connect). Online-only: no local list to fall back to,
    // so a dropped logged-in session returns to the login screen
    // and retries the autoconnect once (token login lands back
    // on main). A battleground redirect keeps the session state:
    // the token re-login on the new server continues it.
    void rpg_menu_disconnected(bool bgredirect)
    {
        rpg_charlist_pending = false;
        rpg_create_pending = false;
        rpg_delete_pending = false;
        rpg_login_pending = false;
        execute("alias rpg_charlist_pending 0");
        rpg_server_n = 0;
        rpg_charlist_empty();
        if(bgredirect)
        {
            // BG redirect fix (Dec 13): the old server's session is
            // over, so we are NOT logged in on the new server yet.
            // Keeping loggedin=true made rpg_send_hello skip the
            // token re-login, and the SERVINFO handler then
            // synthesized "saved login expired" and dumped the
            // player at the login screen instead of the match.
            // Clear it (token stays saved) so hello re-logs-in.
            rpg_account_loggedin = false;
            rpg_account_aliases();
            return;
        }
        bool wasloggedin = rpg_account_loggedin;
        rpg_account_loggedin = false;
        rpg_account_aliases();
        if(wasloggedin)
        {
            rpg_login_error_set("Connection lost. Reconnecting...");
            execute("showgui login");
            if(!isconnected(true, false)) rpg_start_autoconnect();
        }
    }

    // Server character-list reply: payload is one
    // "name|level|arch|model" entry per character, \x1f-separated
    // ("" = no characters). Refreshes the select-screen aliases.
    void rpg_on_charlistres(const char *payload)
    {
        rpg_charlist_pending = false;
        execute("alias rpg_charlist_pending 0");
        char names[3][64]; int levels[3]; char archs[3][32]; char models[3][64];
        loopi(3) { names[i][0] = '\0'; levels[i] = 0; archs[i][0] = '\0'; models[i][0] = '\0'; }
        int n = 0;
        if(payload && payload[0])
        {
            // Split on \x1f (no re-entrant split helper in the engine;
            // entries are short, so a local scan is enough).
            const char *s = payload;
            while(*s && n < 3)
            {
                const char *sep = strchr(s, '\x1f');
                int len = sep ? (int)(sep - s) : (int)strlen(s);
                char entry[160];
                if(len >= (int)sizeof(entry)) len = sizeof(entry)-1;
                memcpy(entry, s, len); entry[len] = '\0';
                // fields: name|level|arch|model
                char *f1 = strchr(entry, '|');
                char *f2 = f1 ? strchr(f1+1, '|') : NULL;
                char *f3 = f2 ? strchr(f2+1, '|') : NULL;
                if(f1 && f2 && f3)
                {
                    *f1 = '\0'; *f2 = '\0'; *f3 = '\0';
                    copystring(names[n], entry, 64);
                    levels[n] = atoi(f1+1);
                    copystring(archs[n], f2+1, 32);
                    copystring(models[n], f3+1, 64);
                    n++;
                }
                if(!sep) break;
                s = sep+1;
            }
        }
        // Cache the server list (shown while the next refresh is in flight).
        loopi(3)
        {
            copystring(rpg_server_names[i], names[i], 64);
            rpg_server_levels[i] = levels[i];
            copystring(rpg_server_archs[i], archs[i], 32);
            copystring(rpg_server_models[i], models[i], 64);
        }
        rpg_server_n = n;
        // Mirror archetype/appearance into the local DB (Dec 18
        // 2026): a character created on another install (or blocked
        // by stale local rows at charcreate's 3-row cap) had no local
        // row, so classforname came back empty and the class-filtered
        // shops showed nothing. Upsert only those two columns,
        // bypassing the cap; the server list is the authority.
        loopi(n)
            if(!rpg::charmirror(names[i], archs[i], models[i]))
                conoutf("rpg: WARNING: could not mirror character '%s' archetype/appearance into the local DB", names[i]);
        // Tutorial catch-up: a level-1 character that has not seen
        // the tutorial gets armed here even if its create reply was
        // missed or it arrived via import/claim.
        loopi(n) if(levels[i] <= 1) rpg_tutorial_arm(names[i]);
        rpg_setcharlist(names, levels, archs, models, n);
        conoutf("rpg: character list from server: %d character(s)", n);
    }

    // Server create reply: ok 1 = created (name registered), 0 =
    // refused with reason ("not available" / "slots full"). Drives
    // the menu: success lands on character select, refusal on the
    // create-failed screen with the reason. A success also mirrors
    // the character into the local DB (import source / model
    // lookup cache only — the account row is the authority).
    void rpg_on_charcreateres(int ok, const char *reason)
    {
        // Ignore a reply with no request in flight (stray/duplicate).
        if(!rpg_create_pending) return;
        rpg_create_pending = false;
        defformatstring(cmd)("alias rpg_createok %d", ok ? 1 : 0); execute(cmd);
        if(ok)
        {
            if(rpg_create_pending_name[0])
            {
                // Log a failed local mirror (Dec 18 2026): it used to
                // fail silently (3-row cap / name taken locally) and
                // the character then had no local class row. The
                // charlist refresh below re-mirrors archetype/
                // appearance via charmirror, bypassing the cap.
                if(!rpg::charcreate(rpg_create_pending_name, rpg_create_pending_arch, rpg_create_pending_model))
                    conoutf("rpg: WARNING: local mirror create failed for '%s' (cap or existing local row); charlist mirror will retry archetype/appearance", rpg_create_pending_name);
                // Arm the Getting Started tutorial for this new
                // character's first load (Ed, Dec 13). Append, never
                // overwrite another character's pending tutorial.
                // writecfg so a crash before first entry doesn't lose it.
                rpg_tutorial_arm(rpg_create_pending_name);
                execute("writecfg");
            }
            rpg_create_pending_name[0] = '\0'; rpg_create_pending_arch[0] = '\0'; rpg_create_pending_model[0] = '\0';
            execute("rpg_charlist; showgui characters");
        }
        else
        {
            // Fixed display strings (the wire reason is a code, not
            // display text — never trust it into a CubeScript string).
            const char *display = "This name is not available, or all 3 character slots are full.";
            if(reason && !strcmp(reason, "not available")) display = "This name is not available.";
            else if(reason && !strcmp(reason, "slots full")) display = "All 3 character slots are full.";
            else if(reason && !strcmp(reason, "not logged in")) display = "Log in to your account first.";
            defformatstring(ec)("alias rpg_createerror \"%s\"", display); execute(ec);
            rpg_create_pending_name[0] = '\0'; rpg_create_pending_arch[0] = '\0'; rpg_create_pending_model[0] = '\0';
            conoutf("rpg: character creation refused: %s", display);
            execute("showgui charcreatefailed");
        }
    }

    // Server delete reply: ok 1 = the server removed the character
    // (the name is available again). Mirror the delete locally and
    // refresh the list either way (a refusal re-shows the character
    // from the server list).
    void rpg_on_chardeleteres(int ok)
    {
        // Ignore a reply with no request in flight (stray/duplicate).
        if(!rpg_delete_pending) return;
        if(ok && rpg_delete_pending_name[0])
        {
            rpg::chardelete(rpg_delete_pending_name);
            rpg_tut_remove("rpg_tutorial_pending", rpg_tutorial_pending, rpg_delete_pending_name);
        }
        if(!ok) conoutf("rpg: character delete refused by the server");
        rpg_delete_pending_name[0] = '\0';
        rpg_delete_pending = false;
        execute("rpg_charlist");
    }

    static void rpg_start_autoconnect()
    {
        // Startup connect: fetch the master list and connect to
        // the dedicated server when it names one. The updateworld
        // retry re-tries each frame; on timeout the login screen
        // shows the error (online-only, no local fallback).
        // Called from the main menu at startup (data/menus/main.cfg)
        // and after a dropped session / offline login attempt.
        rpg_account_load();
        rpg_account_aliases();
        if(isconnected(false, false) || rpg_autoconnect_pending) return;
        // Public-master migration (Dec 11): installs that saved the old
        // tailnet mastername would never reach the master off-tailnet.
        // Rewrite exactly that stale value to the public default; any
        // other user-set mastername is left alone.
        execute("if (=s $mastername \"100.99.77.23\") [mastername \"" RR_MASTER_HOST "\"]");
        execute("if (=s $mastername \"216.49.129.38\") [mastername \"" RR_MASTER_HOST "\"]");
        if(!rpg_tryautoconnect())
        {
            execute("updatefrommaster");
            rpg_autoconnect_pending = true;
            rpg_autoconnect_start = totalmillis;
        }
    }
    ICOMMAND(rpg_autoconnect, "", (), { rpg_start_autoconnect(); });
    ICOMMAND(rpg_charlist, "", (),
    {
        // Online-only (protocol 280): the account's server list,
        // or nothing. Logged out / offline sets the login error
        // and shows an empty list; the caller owns the gui (the
        // PLAY button follows with showgui characters, and the
        // login screen is where a logged-out player belongs).
        if(rpg_account_loggedin && isconnected(false, false)) rpg_charlist_server();
        else if(rpg_autoconnect_pending || rpg_login_pending || isconnected(true, false))
        {
            // Connect/login still in flight: show "Contacting
            // server..."; LOGINOK fetches the list.
            rpg_charlist_pending = true;
            execute("alias rpg_charlist_pending 1");
            rpg_charlist_empty();
        }
        else
        {
            execute("alias rpg_charlist_pending 0");
            rpg_charlist_empty();
            rpg_login_error_set(isconnected(false, false) ? "Log in to your account first." : "Not connected to the server.");
        }
    });
    ICOMMAND(rpg_createchar, "ss", (char *name, char *model),
    {
        // model like "ranger_male"; archetype = capitalized prefix before the
        // first '_' - generic, no per-archetype list. First, not last:
        // model dirs carry outfit/race suffixes (warrior_male_dwarf,
        // warrior_male_ranger) and the class is always the first token. Magi class (Ed, Oct 21):
        // wizard/sorceress are one class, so both model dirs ("wizard_male",
        // "sorceress_female") map to the "Magi" archetype (ability gating and
        // display compare against "Magi").
        char archbuf[32]; archbuf[0] = '\0';
        if(model && model[0])
        {
            copystring(archbuf, model, sizeof(archbuf));
            char *u = strchr(archbuf, '_');
            if(u) *u = '\0';
            if(!strcmp(archbuf, "wizard") || !strcmp(archbuf, "sorceress")) copystring(archbuf, "magi", sizeof(archbuf));
            if(archbuf[0] >= 'a' && archbuf[0] <= 'z') archbuf[0] -= 32;
        }
        if(!name || !name[0])
        {
            defformatstring(cmd)("alias rpg_createok 0"); execute(cmd);
            execute("alias rpg_createerror \"Enter a name for your hero.\"");
            execute("showgui charcreatefailed");
            return;
        }
        // Filter the name the same way the server does, so the name
        // the client shows is the name the server registered.
        filtertext(name, name, NAMEALLOWSPACES, MAXNAMELEN);
        if(!name[0])
        {
            defformatstring(cmd)("alias rpg_createok 0"); execute(cmd);
            execute("alias rpg_createerror \"Enter a name for your hero.\"");
            execute("showgui charcreatefailed");
            return;
        }
        if(!rpg_account_loggedin || !isconnected(false, false))
        {
            // Online-only: no local creation. Stay on login/main.
            defformatstring(cmd)("alias rpg_createok 0"); execute(cmd);
            rpg_login_error_set(isconnected(false, false) ? "Log in to your account first." : "Not connected to the server.");
            if(!isconnected(false, false)) rpg_start_autoconnect();
            execute("showgui login");
            return;
        }
        // Server-side create: the server checks the name against
        // its player database ("not available" when taken) and
        // registers the character under the account. Async:
        // rpg_on_charcreateres drives the menu. Direct packet
        // (pre-N_CONNECT safe).
        rpg_send_create(name, archbuf, model);
    });
    ICOMMAND(rpg_deletechar, "s", (char *name),
    {
        if(!name || !name[0]) return;
        if(!rpg_account_loggedin || !isconnected(false, false))
        {
            // Online-only: never delete the local row as a fallback.
            rpg_login_error_set(isconnected(false, false) ? "Log in to your account first." : "Not connected to the server.");
            return;
        }
        {
            // Server-side delete: the server removes the character
            // from its database, so the name becomes available again.
            // Async: rpg_on_chardeleteres mirrors locally + refreshes.
            // Direct packet (pre-N_CONNECT safe).
            copystring(rpg_delete_pending_name, name, sizeof(rpg_delete_pending_name));
            rpg_delete_pending = true;
            // Remove the local mirror row NOW, before sending, not
            // only on the delete reply (Dec 23 2026 resurrection
            // fix): the local row is the behind-scenes import
            // source, so leaving it until the reply let the
            // charlist refresh fired right after this delete
            // re-upload the character and the server re-registered
            // it. Before the send, because the local listen server
            // answers synchronously inside sendclientpacket and
            // its reply refresh must already see the row gone.
            // The server row is the authority and this row is only
            // a cache: if the server refuses the delete, the reply
            // refresh re-mirrors archetype/appearance from the
            // server list (rpg_on_charlistres). The reply handler
            // deletes locally again, harmlessly.
            rpg::chardelete(name);
            packetbuf p(MAXTRANS, ENET_PACKET_FLAG_RELIABLE);
            putint(p, N_RPG_CHARDELETE);
            sendstring(name, p);
            sendstring(rpg_clientid(), p);
            sendclientpacket(p.finalize(), 1);
        }
    });
    // ENTER WORLD: set name to the character, connect (local or server alias), load rpg_01
    ICOMMAND(rpg_enterworld, "s", (char *name),
    {
        if(!name || !name[0]) return;
        // Account login (protocol 280): entering requires a
        // remote server link and a logged-in account; the server
        // checks the character against the account at N_CONNECT
        // and refuses another player's character. Online-only:
        // no local fallback, stay on the login screen.
        if(!rpg_account_loggedin || !isconnected(false, false))
        {
            rpg_login_error_set(isconnected(false, false) ? "Log in to your account first." : "Not connected to the server.");
            if(!isconnected(false, false)) rpg_start_autoconnect();
            execute("showgui login");
            return;
        }
        diaglog("rpg_enterworld(%s): entry", name);
        // Presentation-cache reset (Nov 15, Note 113 phantom cape): the
        // vwep/armor/cape maps survive a character switch, so the client
        // keeps rendering the previous character's gear. Clear them here,
        // BEFORE switchname sends the new name to the server, so the
        // server's fresh weapon + armor state (sent on the name change)
        // refills the caches and the render can never show stale gear.
        rpg::clearpresentation();
        // Load-path profiling (Oct 22, fix-list item 1): gated, silent by
        // default. The heavy work lands in changemapserv/load_world (client)
        // and rpg::onconnect (server); those log their own stages.
        extern int rpg_loadprofile;
        if(rpg_loadprofile) conoutf("rpgprof: rpg_enterworld(%s): connect+changemap issued", name);
        // character name is the persistence key
        string cname; copystring(cname, name);
        // ITEM 5 fix: the server reads player1->name (sent in N_CONNECT),
        // not the persisted "name" var — setsvar alone left the stale name.
        // switchname() updates the live entity (and persists the var too).
        switchname(cname);
        setsvar("name", cname);
        // v0.1.8 fix (Ed's playtest): the player model was never set from the
        // character's appearance — everyone got the default (or stale)
        // playermodel. Look up the character's model dir and set playermodel
        // to the matching index before entering.
        {
            char modeldir[64]; modeldir[0] = '\0';
            // Model dir: the account server list first (the
            // authority; a character created on another install
            // has no local row), local DB as the import cache.
            loopi(3) if(i < rpg_server_n && !strcmp(rpg_server_names[i], cname))
                copystring(modeldir, rpg_server_models[i], sizeof(modeldir));
            if(!modeldir[0]) rpg::charmodel(cname, modeldir, sizeof(modeldir));
            if(modeldir[0])
            {
                int idx = rpg_modelidx(modeldir);
                // Separate-model rule (Ed, Nov 15): only set playermodel
                // when the dir resolves to a registered index. A failed
                // lookup returns -1 and must NOT set playermodel to 0
                // (ranger_male) — that silent fallback is the "one model
                // for both" bug (Note 112). Leave playermodel unchanged
                // and log the bad dir so the problem is visible.
                if(idx >= 0) playermodel = idx;
                else conoutf("rpg: WARNING: character '%s' has unregistered model dir '%s', keeping playermodel %d", cname, modeldir, playermodel);
            }
            diaglog("rpg_enterworld: charmodel modeldir='%s' playermodel=%d", modeldir, playermodel);
        }
        // Online-only (protocol 280): the gate above already
        // required the remote link + account, so there is no
        // autoconnect/local fallback here.
        // N_CONNECT (sendintro) was deferred at SERVINFO until
        // login + character pick; send it now.
        if(!rpg_introsent()) sendintro();
        diaglog("rpg_enterworld: connected, calling changemap(rpg_01)");
        // Stronger gate (Oct 26, Ed): ENTER WORLD always loads RPG play.
        // Turn edit off if on. Mode is forced to DEFAULT_MODE (Dec 11, Ed):
        // inheriting nextmode/localmode let a stale saved mode 0 load the
        // world as FFA (black load-in with console chatter, Dec 11 note 1).
        if(editmode) toggleedit();
        changemap("rpg_01", DEFAULT_MODE);
        diaglog("rpg_enterworld: changemap returned");
        cleargui();
    });

    // Kit-strip RPG HUD (user design, Oct 19; gauge swap Oct 19): one bottom-center
    // strip. Blue orb (left) = mana, RED orb (right) = health with cur/max numerals,
    // yellow/green bar across the middle recess = XP (level progress). 10 action
    // slots (keys 1-0) in the lower recess. Color language: blue=mana, red=health,
    // yellow/green=XP. RPG maps only; FPS/battleground maps keep the stock HUD untouched.
    static void rpg_drawtexuv(float x, float y, float w, float h, float u0, float v0, float u1, float v1)
    {
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glColor4f(1, 1, 1, 1);
        drawquad(x, y, w, h, u0, v0, u1, v1, false, false);
    }
    // Tinted solid quad via the 1x1 white texture: the HUD pipeline needs a
    // bound texture for quads to rasterize (bare glVertex quads silently fail
    // in drawrpgtarget's GL state), so solid bars go through this helper.
    static void rpg_solidquad(float x, float y, float w, float h, float r, float g, float b, float a = 1.0f)
    {
        glBindTexture(GL_TEXTURE_2D, rpg_loadtex("packages/ui/rpg/hud/blank.png")->id);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glColor4f(r, g, b, a);
        drawquad(x, y, w, h, 0, 0, 1, 1, false, false);
        glColor4f(1, 1, 1, 1);
    }

    // Glass HUD plate: rounded corners and a hairline edge, built from solid quads.
    static void rpg_plate(float x, float y, float w, float h, float a)
    {
        const int r = int(min(14.0f, min(w, h)/2));
        const float edge = 2.0f, ea = 0.16f*min(1.0f, a*1.2f);
        loopk(r)
        {
            float d = r - k - 0.5f, in = r - sqrtf(float(r*r) - d*d);
            float ys[2] = { y + k, y + h - k - 1 };
            loopj(2)
            {
                rpg_solidquad(x + in, ys[j], w - 2*in, 1, 0.055f, 0.067f, 0.086f, a);
                rpg_solidquad(x + in, ys[j], edge, 1, 1, 1, 1, ea);
                rpg_solidquad(x + w - in - edge, ys[j], edge, 1, 1, 1, 1, ea);
            }
        }
        rpg_solidquad(x, y + r, w, h - 2*r, 0.055f, 0.067f, 0.086f, a);
        rpg_solidquad(x, y + r, edge, h - 2*r, 1, 1, 1, ea);
        rpg_solidquad(x + w - edge, y + r, edge, h - 2*r, 1, 1, 1, ea);
        rpg_solidquad(x + r, y, w - 2*r, edge, 1, 1, 1, ea);
        rpg_solidquad(x + r, y + h - edge, w - 2*r, edge, 1, 1, 1, ea);
    }

    // HUD text containment (user fix, Oct 19): draw strip text at an explicit
    // pixel height sized to its section (health recess, slot, hint line) so
    // nothing crosses a section boundary. Sizes derive from the strip geometry,
    // not the engine's leftover text scale; the incoming scale is restored.
    static void rpg_hudtext(const char *str, int left, int top, float pxh)
    {
        float save = gtextscale;
        float baseh = (curfont && curfont->scale > 0) ? float(curfont->scale) : 59.0f;
        settextscale(pxh/baseh);
        draw_text(str, left, top);
        settextscale(save);
    }
    static void rpg_hudtextc(const char *str, float cx, float cy, float pxh)
    {
        // v0.1.30: true centering by measured width. The old strlen*0.5
        // estimate assumes a fixed-width font, but digit_white/digital
        // are proportional, so "120/120" sat off center and clipped at
        // the orb rims in Ed's Oct 27 photo. text_widthf at the same
        // scale rpg_hudtext draws with gives the true extent.
        float save = gtextscale;
        float baseh = (curfont && curfont->scale > 0) ? float(curfont->scale) : 59.0f;
        settextscale(pxh/baseh);
        float wpx = text_widthf(str);
        settextscale(save);
        rpg_hudtext(str, int(cx - wpx/2), int(cy - pxh/2), pxh);
    }

    // Tooltip fit (Dec 1, drag-and-drop step 3): draw text at pxh, but
    // shrink it just enough to fit maxw when it would overflow the box
    // (Spells panel guitextfit precedent). Line height is unchanged, so
    // the box layout never reflows; only the over-long line gets smaller.
    // Call only with the tooltip font ("digital") current.
    static void rpg_hudtextfit(const char *str, int left, int top, float pxh, float maxw)
    {
        float save = gtextscale;
        float baseh = (curfont && curfont->scale > 0) ? float(curfont->scale) : 59.0f;
        settextscale(pxh/baseh);
        float wpx = text_widthf(str);
        if(wpx > maxw && wpx > 0) settextscale(pxh/baseh * maxw/wpx);
        draw_text(str, left, top);
        settextscale(save);
    }

    // Hotbar tooltip lines (Dec 1, step 3): the draw block and the
    // rpgtesttipfit harness share this builder, so the measured lines can
    // never drift from the drawn ones. Lines: name (1.15x), description,
    // damage/range/type, mana/cooldown, DoT when applicable, delivery.
    // Ground/self AoE damage wraps onto TWO lines (Dec 1 measurement:
    // the single-line AoE form ran up to 1.58x the 420-wide box, e.g.
    // Blizzard 1664 vs 1056 budget units, so it wraps instead of
    // shrinking to ~15*s; the split halves measure 619-818 units).
    static const int RPG_TIP_MAXLINES = 7;
    struct rpg_tipline { string text; float scale; };
    static int rpg_tiplines(int aid, rpg_tipline *lines, int maxlines)
    {
        if(aid < 0 || aid >= rpg::ABILITY_COUNT || !rpg::validability(aid) || !lines || maxlines <= 0) return 0;
        const rpg::abilitydef &ab = rpg::ability(aid);
        const rpg::dotdef *dot = rpg::abilitydot(aid);
        const rpg::aoedef *aetip = rpg::abilityaoe(aid);
        int n = 0;
        if(n < maxlines) { copystring(lines[n].text, ab.name); lines[n].scale = 1.15f; n++; }
        if(n < maxlines) { copystring(lines[n].text, ab.desc ? ab.desc : ""); lines[n].scale = 1.0f; n++; }
        if(ab.delivery == rpg::DELIVERY_AOE_SELF && aetip)
        {
            if(n < maxlines) { formatstring(lines[n].text)("%d damage  |  Self", ab.damage); lines[n].scale = 1.0f; n++; }
            if(n < maxlines) { formatstring(lines[n].text)("Radius %.0f  |  %s", aetip->radius, ab.melee ? "Melee" : "Ranged"); lines[n].scale = 1.0f; n++; }
        }
        else if(ab.delivery == rpg::DELIVERY_AOE_GROUND && aetip)
        {
            if(n < maxlines) { formatstring(lines[n].text)("%d damage  |  Range %.0f", ab.damage, ab.range); lines[n].scale = 1.0f; n++; }
            if(n < maxlines) { formatstring(lines[n].text)("Radius %.0f  |  %s", aetip->radius, ab.melee ? "Melee" : "Ranged"); lines[n].scale = 1.0f; n++; }
        }
        else if(n < maxlines) { formatstring(lines[n].text)("%d damage  |  Range %.0f  |  %s", ab.damage, ab.range, ab.melee ? "Melee" : "Ranged"); lines[n].scale = 1.0f; n++; }
        if(n < maxlines) { formatstring(lines[n].text)("Mana: %d  |  Cooldown: %.1f sec", ab.manacost, ab.cooldownms/1000.0f); lines[n].scale = 1.0f; n++; }
        if(dot && n < maxlines) { formatstring(lines[n].text)("%s: %d damage per sec for %d sec", dot->resist, dot->tickdmg, dot->durationms/1000); lines[n].scale = 1.0f; n++; }
        if(n < maxlines)
        {
            const char *delstr = ab.delivery == rpg::DELIVERY_PROJECTILE ? "Projectile" : ab.delivery == rpg::DELIVERY_AOE_SELF ? "Self burst" : ab.delivery == rpg::DELIVERY_AOE_GROUND ? "Ground AoE" : "Instant";
            formatstring(lines[n].text)("%s  |  %s", delstr, ab.damagetype);
            lines[n].scale = 1.0f; n++;
        }
        return n;
    }

    // v0.1.42-test-fixes (Nov 3, Ed: the hud-cleanup plates look terrible
    // as boxes on round globes and over the sky): same centered text,
    // but contrast comes from the engine's own TEXT_SHADOW (black copy
    // at -2,-2, then the normal white copy) instead of a drawn plate.
    // Same idiom the battleground queue overlay already uses; the
    // 3-arg draw_text defaults to white, so this renders exactly like
    // rpg_hudtextc plus the shadow.
    static void rpg_hudtextshadow(const char *str, float cx, float cy, float pxh)
    {
        float save = gtextscale;
        float baseh = (curfont && curfont->scale > 0) ? float(curfont->scale) : 59.0f;
        settextscale(pxh/baseh);
        float wpx = text_widthf(str);
        draw_text(str, int(cx - wpx/2), int(cy - pxh/2), 255, 255, 255, 255, TEXT_SHADOW, -1, -1);
        settextscale(save);
    }


    // --- Party frames (Dec 16, Ed): left-side group frames like the
    // WoW reference he sent - portrait, name above, health bar, mana
    // bar, one frame per member (leader first as sent), plus a
    // clickable Accept/Decline prompt while an invite is pending.
    // Roster state comes from N_RPG_PARTY (server push on membership
    // change + 1s hp/mana refresh); this file only stores and draws.
    struct rpg_partymember
    {
        string name, modeldir;
        int leader, hp, maxhp, mana, maxmana, level, online;
    };
    static rpg_partymember rpg_party_members[5];
    static int rpg_party_n = 0;
    static string rpg_party_invitefrom = "";
    static float rpg_party_accept_rect[4] = {-1,-1,-1,-1};
    static float rpg_party_decline_rect[4] = {-1,-1,-1,-1};
    // Clan invite prompt (Dec 29, Ed): mirrors the group prompt. The
    // server rides the pending invite on N_RPG_PARTY as a
    // "claninvite\x1f<inviter>\x1f<clan name>\x1f<tag>" line (empty
    // inviter = cleared), so no protocol bump; clan state is
    // independent of the roster and a roster-only sync never clears
    // it. Server clears it on accept/decline/expire/disband and
    // re-syncs it with every party sync (reconnect self-heals).
    static string rpg_clan_invitefrom = "";
    static string rpg_clan_inviteclan = "";
    static string rpg_clan_invitetag = "";
    static float rpg_clan_accept_rect[4] = {-1,-1,-1,-1};
    static float rpg_clan_decline_rect[4] = {-1,-1,-1,-1};
    static float rpg_party_frame_rect[5][4];
    // Right-click player menu (Dec 16, Ed, WoW style): Whisper /
    // Group Invite / Clan Invite / Cancel for one named player,
    // opened by right-clicking the player in the world or their
    // party frame. Options run the same commands the social window
    // buttons run; the server validates (leader-only group invite,
    // clan rank, blocks) and toasts the result.
    static string rpg_menu_target = "";
    static float rpg_menu_x = 0, rpg_menu_y = 0;
    static float rpg_menu_rect[4][4];
    // Target-frame group icon (Dec 16, Ed): clicking a player in the
    // world selects them and shows just a group icon beside the
    // target name/bar; clicking the icon opens the same player menu
    // (Whisper / Group Invite / Clan Invite). Rect+name written by
    // drawrpgtarget each frame it draws a player target.
    static float rpg_targeticon_rect[4] = {-1,-1,-1,-1};
    static string rpg_targeticon_name = "";
    static string rpg_testtarget_name = ""; // TEST-ONLY fixture target
    void rpg_playermenuopen(const char *name, float vx, float vy);
    static bool rpg_inmyparty(const char *name)
    {
        if(!name || !name[0] || (player1 && !strcmp(name, player1->name))) return false;
        loopi(rpg_party_n) if(!strcmp(rpg_party_members[i].name, name)) return true;
        return false;
    }
    bool rpg_targeticonclick(float vx, float vy)
    {
        if(!rpg::mapactive(getclientmap())) return false;
        if(rpg_targeticon_name[0] && rpg_targeticon_rect[0] >= 0 &&
           vx >= rpg_targeticon_rect[0] && vx < rpg_targeticon_rect[2] &&
           vy >= rpg_targeticon_rect[1] && vy < rpg_targeticon_rect[3])
        {
            rpg_playermenuopen(rpg_targeticon_name, vx, vy);
            return true;
        }
        return false;
    }
    void rpg_playermenuopen(const char *name, float vx, float vy)
    {
        if(!name || !name[0]) return;
        copystring(rpg_menu_target, name);
        rpg_menu_x = vx; rpg_menu_y = vy;
    }
    bool rpg_partyframeclick(float vx, float vy)
    {
        if(!rpg::mapactive(getclientmap())) return false;
        loopi(rpg_party_n)
        {
            if(rpg_party_frame_rect[i][0] >= 0 && vx >= rpg_party_frame_rect[i][0] && vx < rpg_party_frame_rect[i][2] &&
               vy >= rpg_party_frame_rect[i][1] && vy < rpg_party_frame_rect[i][3])
            {
                if(player1 && !strcmp(rpg_party_members[i].name, player1->name)) return true; // own frame: no menu
                rpg_playermenuopen(rpg_party_members[i].name, vx, vy);
                return true;
            }
        }
        return false;
    }

    void rpg_partysync(const char *payload)
    {
        if(!payload || !payload[0])
        {
            rpg_party_n = 0;
            rpg_party_invitefrom[0] = '\0';
            return;
        }
        // A payload carrying roster state (party/invite/none line)
        // resets the roster; a claninvite-only payload must not wipe
        // the party frames, and a roster payload without a claninvite
        // line must not clear a pending clan prompt. The server
        // appends the claninvite line to every party sync, so in
        // practice both always arrive together and stay authoritative.
        bool hasroster = !strncmp(payload, "party\x1f", 6) || !strncmp(payload, "invite\x1f", 7) ||
            !strncmp(payload, "none", 4) || strstr(payload, "\nparty\x1f") || strstr(payload, "\ninvite\x1f");
        if(hasroster)
        {
            rpg_party_n = 0;
            rpg_party_invitefrom[0] = '\0';
        }
        // lines split on \n, fields on \x1f (social sync precedent)
        char buf[2048]; copystring(buf, payload, sizeof(buf));
        // manual split (strtok_r is not portable to the Windows build)
        for(char *line = buf; line && *line; )
        {
            char *nl = strchr(line, '\n');
            if(nl) *nl = '\0';
            char *f[10]; int nf = 0;
            for(char *tok = line; tok && nf < 10; )
            {
                f[nf++] = tok;
                char *sep = strchr(tok, '\x1f');
                if(sep) { *sep = '\0'; tok = sep + 1; } else tok = NULL;
            }
            // Dec 29 (Ed: group invite crashed BOTH clients): never
            // `continue` here. The for loop has no increment, so a
            // continue skipped the line advance below and re-parsed
            // the "party" header forever -- the inviter hung on
            // /pinvite (party sync) and the invitee hung on Accept
            // (roster sync), 100% CPU until killed. Header/invite/
            // claninvite lines fall through to the unconditional advance.
            if(nf >= 2 && !strcmp(f[0], "invite")) copystring(rpg_party_invitefrom, f[1]);
            else if(nf >= 1 && !strcmp(f[0], "claninvite"))
            {
                copystring(rpg_clan_invitefrom, nf >= 2 ? f[1] : "");
                copystring(rpg_clan_inviteclan, nf >= 3 ? f[2] : "");
                copystring(rpg_clan_invitetag, nf >= 4 ? f[3] : "");
            }
            else if(nf >= 1 && (!strcmp(f[0], "party") || !strcmp(f[0], "none"))) { /* roster header: no state */ }
            else if(hasroster && nf >= 9 && rpg_party_n < 5)
            {
                rpg_partymember &m = rpg_party_members[rpg_party_n++];
                copystring(m.name, f[0]);
                m.leader = atoi(f[1]); m.hp = atoi(f[2]); m.maxhp = atoi(f[3]);
                m.mana = atoi(f[4]); m.maxmana = atoi(f[5]); m.level = atoi(f[6]);
                copystring(m.modeldir, f[7]); m.online = atoi(f[8]);
            }
            line = nl ? nl + 1 : NULL;
        }
    }
    // TEST-ONLY: inject a sample roster so the proof fixture can
    // screenshot the frames without a second client (rpgtest* idiom).
    ICOMMAND(rpgtestparty, "", (),
    {
        rpg_partysync("party\x1f" "1\x1f" "WildWindzz\n"
            "WildWindzz\x1f" "1\x1f" "186\x1f" "240\x1f" "92\x1f" "120\x1f" "6\x1f" "wizard_male\x1f" "1\n"
            "Abby\x1f" "0\x1f" "145\x1f" "180\x1f" "40\x1f" "80\x1f" "5\x1f" "ranger_female\x1f" "1\n"
            "Borin\x1f" "0\x1f" "260\x1f" "300\x1f" "30\x1f" "50\x1f" "7\x1f" "warrior_male_dwarf\x1f" "1\n"
            "Eli\x1f" "0\x1f" "0\x1f" "150\x1f" "0\x1f" "90\x1f" "4\x1f" "sorceress_female\x1f" "0");
        conoutf("rpgtestparty: %d members", rpg_party_n);
    });
    ICOMMAND(rpgtestpartyinvite, "", (), { rpg_partysync("invite\x1f" "Abby"); });
    ICOMMAND(rpgtestclaninvite, "", (), { rpg_partysync("claninvite\x1f" "Abby\x1f" "Broken Shield\x1f" "BRKN"); });
    ICOMMAND(rpgtestplayermenu, "s", (char *n), { rpg_playermenuopen(n && n[0] ? n : "Abby", 920, 600); });
    ICOMMAND(rpgtesttargetplayer, "s", (char *n), { copystring(rpg_testtarget_name, n && n[0] ? n : "Abby"); });

    bool rpg_partyclick(float vx, float vy)
    {
        if(!rpg::mapactive(getclientmap())) return false;
        if(rpg_menu_target[0])
        {
            loopi(4)
            {
                if(rpg_menu_rect[i][0] >= 0 && vx >= rpg_menu_rect[i][0] && vx < rpg_menu_rect[i][2] &&
                   vy >= rpg_menu_rect[i][1] && vy < rpg_menu_rect[i][3])
                {
                    string target; copystring(target, rpg_menu_target);
                    rpg_menu_target[0] = '\0';
                    if(i == 0) { defformatstring(cmd)("rpgchat \"/w %s \"", target); execute(cmd); }
                    else if(i == 1)
                    {
                        // In my party already: the invite slot flips to
                        // Kick from Party (Ed, Dec 16); server enforces
                        // leader-only and toasts either way.
                        if(rpg_inmyparty(target)) { defformatstring(cmd)("rpgsocialcmd /pkick %s", target); execute(cmd); }
                        else { defformatstring(cmd)("rpgsocialcmd /pinvite %s", target); execute(cmd); }
                    }
                    else if(i == 2) { defformatstring(cmd)("rpgsocialcmd /claninvite %s", target); execute(cmd); }
                    return true; // i == 3 is Cancel
                }
            }
            rpg_menu_target[0] = '\0'; // click elsewhere closes, click proceeds
        }
        if(rpg_party_accept_rect[0] >= 0 && vx >= rpg_party_accept_rect[0] && vx < rpg_party_accept_rect[2] &&
           vy >= rpg_party_accept_rect[1] && vy < rpg_party_accept_rect[3])
        { execute("rpgsocialcmd /paccept"); return true; }
        if(rpg_party_decline_rect[0] >= 0 && vx >= rpg_party_decline_rect[0] && vx < rpg_party_decline_rect[2] &&
           vy >= rpg_party_decline_rect[1] && vy < rpg_party_decline_rect[3])
        { execute("rpgsocialcmd /pdecline"); return true; }
        if(rpg_clan_accept_rect[0] >= 0 && vx >= rpg_clan_accept_rect[0] && vx < rpg_clan_accept_rect[2] &&
           vy >= rpg_clan_accept_rect[1] && vy < rpg_clan_accept_rect[3])
        { execute("rpgsocialcmd /clanaccept"); return true; }
        if(rpg_clan_decline_rect[0] >= 0 && vx >= rpg_clan_decline_rect[0] && vx < rpg_clan_decline_rect[2] &&
           vy >= rpg_clan_decline_rect[1] && vy < rpg_clan_decline_rect[3])
        { execute("rpgsocialcmd /clandecline"); return true; }
        return false;
    }

// Race/class portrait stem (Dec 17): model dirs are class-first
    // (ranger_male_elf, magi_female_dwarf, legacy wizard_male...);
    // portraits are portrait_<race>_<class>_<gender>.png. Mirrors
    // __char_modelportrait in data/menus/main.cfg.
    static const char *rpg_portraitstem(const char *modeldir)
    {
        static const struct { const char *dir, *stem; } map[] =
        {
            { "ranger_male", "human_ranger_male" }, { "ranger_female", "human_ranger_female" },
            { "ranger_male_elf", "forest-elf_ranger_male" }, { "ranger_female_elf", "forest-elf_ranger_female" },
            { "ranger_male_dwarf", "mountain-dwarf_ranger_male" }, { "ranger_female_dwarf", "mountain-dwarf_ranger_female" },
            { "warrior_male_dwarf", "mountain-dwarf_warrior_male" }, { "warrior_female_dwarf", "mountain-dwarf_warrior_female" },
            { "warrior_male_elf", "forest-elf_warrior_male" }, { "warrior_female_elf", "forest-elf_warrior_female" },
            { "warrior_male_human", "human_warrior_male" }, { "warrior_female_human", "human_warrior_female" },
            { "wizard_male", "forest-elf_magi_male" }, { "sorceress_female", "forest-elf_magi_female" },
            { "magi_male_dwarf", "mountain-dwarf_magi_male" }, { "magi_female_dwarf", "mountain-dwarf_magi_female" },
            { "magi_male_human", "human_magi_male" }, { "magi_female_human", "human_magi_female" },
        };
        loopi(sizeof(map)/sizeof(map[0])) if(!strcmp(modeldir, map[i].dir)) return map[i].stem;
        return modeldir;
    }

    // One invite prompt window (Dec 29, Ed): who invited you, what
    // to, Accept (burnt orange main) / Decline. Shared by the group
    // and clan prompts so they read identically; returns the window
    // height so a second pending prompt stacks below the first.
    static float rpg_drawinvitewindow(float X, float by, const char *line1, const char *line2,
                                     float *acceptrect, float *declinerect)
    {
        float bw = 1120, bh = line2 && line2[0] ? 372 : 300, bx = X/2 - bw/2;
        rpg_plate(bx, by, bw, bh, 0.92f);
        // Shrink long names/clan names to fit the window instead of
        // bleeding past its edges (32-char clan names at 64px).
        {
            float save = gtextscale;
            float baseh = (curfont && curfont->scale > 0) ? float(curfont->scale) : 59.0f;
            settextscale(68.0f/baseh);
            float w1 = text_widthf(line1);
            settextscale(save);
            rpg_hudtextshadow(line1, X/2, by + 76, w1 > bw - 64 ? 68.0f*(bw - 64)/w1 : 68.0f);
            if(line2 && line2[0])
            {
                settextscale(64.0f/baseh);
                float w2 = text_widthf(line2);
                settextscale(save);
                rpg_hudtextshadow(line2, X/2, by + 152, w2 > bw - 64 ? 64.0f*(bw - 64)/w2 : 64.0f);
            }
        }
        float btnw = 380, btnh = 104, btny = by + bh - btnh - 36;
        float ax = X/2 - btnw - 28, dx = X/2 + 28;
        rpg_solidquad(ax, btny, btnw, btnh, 0.62f, 0.30f, 0.08f, 1.0f); // burnt orange main action
        rpg_solidquad(dx, btny, btnw, btnh, 0.16f, 0.16f, 0.20f, 1.0f);
        rpg_hudtextshadow("Accept", ax + btnw/2, btny + btnh/2, 64);
        rpg_hudtextshadow("Decline", dx + btnw/2, btny + btnh/2, 64);
        acceptrect[0] = ax; acceptrect[1] = btny;
        acceptrect[2] = ax + btnw; acceptrect[3] = btny + btnh;
        declinerect[0] = dx; declinerect[1] = btny;
        declinerect[2] = dx + btnw; declinerect[3] = btny + btnh;
        return bh;
    }

    void drawrpgparty(fpsent *d, int w, int h)
    {
        loopi(4) rpg_party_accept_rect[i] = rpg_party_decline_rect[i] = rpg_clan_accept_rect[i] = rpg_clan_decline_rect[i] = -1;
        loopi(5) loopj(4) rpg_party_frame_rect[i][j] = -1;
        loopi(4) loopj(4) rpg_menu_rect[i][j] = -1;
        { extern int rpg_testforce; if(!rpg_testforce && !rpg::mapactive(getclientmap())) return;
          if(d->state == CS_SPECTATOR && !rpg_testforce) return; } // frames stay up while dead (WoW)
        float X = w*hudvirtualheight(h)/h;
        pushfont(); setfont("oswald");
        // Pending invite prompts: centered under the target area.
        // Group first, clan below it when both are pending (Dec 29).
        float invitey = 380;
        if(rpg_party_invitefrom[0])
        {
            defformatstring(line)("%s invites you to a group.", rpg_party_invitefrom);
            invitey += rpg_drawinvitewindow(X, invitey, line, NULL,
                                            rpg_party_accept_rect, rpg_party_decline_rect) + 24;
        }
        if(rpg_clan_invitefrom[0])
        {
            defformatstring(line)("%s invites you to join a clan:", rpg_clan_invitefrom);
            defformatstring(clanline)("%s%s%s%s", rpg_clan_inviteclan[0] ? rpg_clan_inviteclan : "a clan",
                rpg_clan_invitetag[0] ? " [" : "", rpg_clan_invitetag, rpg_clan_invitetag[0] ? "]" : "");
            invitey += rpg_drawinvitewindow(X, invitey, line, clanline,
                                            rpg_clan_accept_rect, rpg_clan_decline_rect) + 24;
        }
        // Member frames down the left side (Ed's reference layout).
        float fx = 48, fy = 420, fw = 760, fh = 184, gap = 28; // dropped Dec 16 so system alerts/console stay readable above
        loopi(rpg_party_n)
        {
            rpg_partymember &m = rpg_party_members[i];
            float y = fy + i*(fh + gap);
            rpg_party_frame_rect[i][0] = fx; rpg_party_frame_rect[i][1] = y;
            rpg_party_frame_rect[i][2] = fx + fw; rpg_party_frame_rect[i][3] = y + fh;
            float dim = m.online ? 1.0f : 0.45f;
            // plate + steel-ish border
            rpg_plate(fx, y, fw, fh, 0.82f*dim);
            // portrait (class art; top crop so the face shows in the square)
            float ps = fh - 32, px = fx + 16, py = y + 16;
            if(m.modeldir[0])
            {
                defformatstring(pp)("packages/ui/rpg/portraits/portrait_%s.png", rpg_portraitstem(m.modeldir));
                Texture *pt = rpg_loadtex(pp);
                if(pt)
                {
                    glBindTexture(GL_TEXTURE_2D, pt->id);
                    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
                    glColor4f(dim, dim, dim, 1);
                    drawquad(px, py, ps, ps, 0, 0, 1, 0.5f, false, false);
                    glColor4f(1, 1, 1, 1);
                }
            }
            rpg_solidquad(px - 1, py - 1, ps + 2, 2, 0.6f*dim, 0.62f*dim, 0.68f*dim, 1);
            rpg_solidquad(px - 1, py + ps - 1, ps + 2, 2, 0.6f*dim, 0.62f*dim, 0.68f*dim, 1);
            // level badge on the portrait corner
            defformatstring(lvl)("%d", m.level);
            rpg_hudtextshadow(lvl, px + ps - 24, py + ps - 24, 48);
            // name above the bars; leader in gold with a marker
            float tx = px + ps + 28, tw = fx + fw - tx - 24;
            defformatstring(nm)("%s%s%s", m.name, m.leader ? "  (Leader)" : "",
                m.online ? "" : "  (Offline)");
            rpg_hudtextfit(nm, int(tx), int(y + 16), 60, tw);
            // health bar (green, WoW party style) + numerals
            float bx = tx, bw2 = tw, hy = y + 88, hh = 36;
            float hpf = m.maxhp > 0 ? clamp(float(m.hp)/float(m.maxhp), 0.0f, 1.0f) : 0;
            rpg_solidquad(bx - 1, hy - 1, bw2 + 2, hh + 2, 0, 0, 0, 0.9f);
            rpg_solidquad(bx, hy, bw2, hh, 0.12f, 0.10f, 0.10f, 0.95f);
            if(hpf > 0) rpg_solidquad(bx, hy, bw2*hpf, hh, 0.16f*dim, 0.72f*dim, 0.22f*dim, 1);
            defformatstring(hps)("%d / %d", m.hp, m.maxhp);
            rpg_hudtextshadow(hps, bx + bw2/2, hy + hh/2, 40);
            // mana bar (blue) + numerals
            float my = hy + hh + 12, mh = 28;
            float mpf = m.maxmana > 0 ? clamp(float(m.mana)/float(m.maxmana), 0.0f, 1.0f) : 0;
            rpg_solidquad(bx - 1, my - 1, bw2 + 2, mh + 2, 0, 0, 0, 0.9f);
            rpg_solidquad(bx, my, bw2, mh, 0.08f, 0.08f, 0.14f, 0.95f);
            if(mpf > 0) rpg_solidquad(bx, my, bw2*mpf, mh, 0.14f*dim, 0.34f*dim, 0.92f*dim, 1);
            defformatstring(mps)("%d / %d", m.mana, m.maxmana);
            rpg_hudtextshadow(mps, bx + bw2/2, my + mh/2, 34);
        }
        // Right-click player menu, clamped on screen.
        if(rpg_menu_target[0])
        {
            const char *opts[4] = { "Whisper", rpg_inmyparty(rpg_menu_target) ? "Kick from Party" : "Group Invite", "Clan Invite", "Cancel" };
            float mw = 600, rowh = 92, titleh = 88;
            float mh2 = titleh + 4*rowh + 24;
            float mx = min(rpg_menu_x, X - mw - 12), my2 = min(rpg_menu_y, hudvirtualheight(h) - mh2 - 12);
            if(mx < 12) mx = 12;
            if(my2 < 12) my2 = 12;
            rpg_plate(mx, my2, mw, mh2, 0.94f);
            rpg_hudtextfit(rpg_menu_target, int(mx + 32), int(my2 + 16), 60, mw - 64);
            loopi(4)
            {
                float ry = my2 + titleh + i*rowh;
                rpg_menu_rect[i][0] = mx + 12; rpg_menu_rect[i][1] = ry;
                rpg_menu_rect[i][2] = mx + mw - 12; rpg_menu_rect[i][3] = ry + rowh - 8;
                rpg_solidquad(mx + 12, ry, mw - 24, rowh - 8, 0.13f, 0.13f, 0.17f, 1.0f);
                rpg_hudtextfit(opts[i], int(mx + 40), int(ry + 18), 56, mw - 80);
            }
        }
        popfont();
    }

    // v0.1.42 (tester feedback, Nov 1): clickable action bar. Hit-rects in
    // virtual coords (hudV-tall space), written by drawrpghud each frame it
    // draws and cleared (-1) at entry, so stale rects never eat clicks.
    // Only slots holding an ability get a rect (empty kit frames stay
    // click-through to the world pick, as before). rpg_hotbarclick is
    // called from rpg_doclick (client.cpp) after the radar check, before
    // the world pick, mirroring the chat-tab/radar routing. Clicking a
    // slot runs the SAME abilityN command its number key runs (which is
    // rpg_castslot in client.cpp), so cooldowns, mana, targeting and the
    // server validation are identical to the key path by construction.
    // NOTE: this block must stay above drawrpghud (which writes the rects);
    // the radar block below declares its own rects next to its click fn
    // because drawrpgradar follows it, but drawrpghud precedes this file's
    // radar section.
    static float rpg_hotbar_rect[10][4] = {{-1,-1,-1,-1},{-1,-1,-1,-1},{-1,-1,-1,-1},{-1,-1,-1,-1},{-1,-1,-1,-1},{-1,-1,-1,-1},{-1,-1,-1,-1},{-1,-1,-1,-1},{-1,-1,-1,-1},{-1,-1,-1,-1}};
    // Tooltip hover delay (Dec 1, drag-and-drop step 3, decision D3):
    // the inventory and character-sheet tooltips wait ~500 ms of
    // continuous hover on the same cell (rpg.cfg hover_since pattern);
    // the HUD tooltip popped instantly. Same rule here, in C++: the slot
    // and the totalmillis it was first hovered. Reset while dragging.
    static int rpg_tip_hover_slot = -1;
    static int rpg_tip_hover_since = 0;
    // Drag-and-drop step 2 (Dec 1): drag state lives in client.cpp; the
    // HUD reads it through these (same extern pattern as rpg_rmbsteering).
    extern bool rpg_hotbardraglive();
    extern int rpg_hotbardragsrc();
    extern int rpg_hotbardragability();
    extern void rpg_hotbardragupdate();
    // Hotbar slot at virtual coords, 0-based, or -1 (shared by the click
    // path and the drag drop-target pick, so both agree on the geometry).
    int rpg_hotbarslotat(float vx, float vy)
    {
        if(!rpg::mapactive(getclientmap())) return -1;
        loopi(10)
        {
            if(rpg_hotbar_rect[i][0] >= 0 && vx >= rpg_hotbar_rect[i][0] && vx < rpg_hotbar_rect[i][2] &&
               vy >= rpg_hotbar_rect[i][1] && vy < rpg_hotbar_rect[i][3]) return i;
        }
        return -1;
    }
    bool rpg_hotbarclick(float vx, float vy)
    {
        int i = rpg_hotbarslotat(vx, vy);
        if(i >= 0)
        {
            // Every slot has an abilityN command (Nov 27, assign-to-bar:
            // ability6-10 exist so assigned abilities on slots 6-10 have
            // a key/click path like slots 1-5). An empty slot falls
            // through to the world pick rather than casting nothing.
            defformatstring(cmd)("ability%d", i+1); execute(cmd); return true;
        }
        return false;
    }


    // --- Breath meter (Dec 26, WoW-adapted drowning): server owns
    // breath (server.cpp env tick, N_RPG_BREATH sync); this is display
    // only. Between syncs the shown value extrapolates at the same
    // drain/refill rates so the bar moves smoothly; the next sync
    // corrects it. Bar draws in drawrpghud above the HUD strip while
    // submerged or refilling, blue normally, red flashing at/below
    // the warn threshold.
    static int rpg_breath_ms = rpg::env::BREATH_MAX_MS;
    static int rpg_breath_maxms = rpg::env::BREATH_MAX_MS;
    static int rpg_breath_submerged = 0;
    static int rpg_breath_synctime = 0;
    void rpg_breathsync(int breathms, int maxms, int submerged)
    {
        rpg_breath_ms = breathms;
        if(maxms > 0) rpg_breath_maxms = maxms;
        rpg_breath_submerged = submerged;
        rpg_breath_synctime = lastmillis;
    }
    // Display breath right now (extrapolated), -1 = meter hidden.
    static int rpg_breathdisplay()
    {
        int age = lastmillis - rpg_breath_synctime;
        if(age < 0) age = 0;
        if(age > 10000) return -1; // stale sync (disconnect/map change): hide
        int shown = rpg::env::breathstep(rpg_breath_ms, rpg_breath_submerged != 0, age);
        if(!rpg_breath_submerged && shown >= rpg_breath_maxms) return -1;
        return shown;
    }

    void drawrpghud(fpsent *d, int w, int h)
    {
        // v0.1.42: clear the action-bar hit-rects FIRST, before any early
        // return, so a dead/spectator/off-map frame never leaves stale
        // rects behind to eat clicks. The slot loop below rewrites them.
        loopi(10) loopj(4) rpg_hotbar_rect[i][j] = -1;
        // Drag-and-drop step 2 (Dec 1): per-frame drag update here as well
        // as in cursormove, so cursor moves made via cursorset (harness)
        // trip the 12 px threshold and a GUI/death cancels the drag even
        // between mouse events.
        rpg_hotbardragupdate();
        if(!rpg::mapactive(getclientmap())) return;
        if(d->state == CS_DEAD || d->state == CS_SPECTATOR)
        {
            // v0.1.24: Diablo-style death vignette - fullscreen red tint,
            // darker at the edges, behind the death window (drawn by the
            // g3d deathgui on top of the HUD pass).
            if(d->state == CS_DEAD)
            {
                float X = w*hudvirtualheight(h)/h;
                Texture *vig = textureload("data/hud/death_vignette.png", 3);
                if(vig) { glBindTexture(GL_TEXTURE_2D, vig->id); rpg_drawtexuv(0, 0, X, hudvirtualheight(h), 0, 0, 1, 1); }
                // KOTH respawn countdown (Ed, Dec 25): same death
                // screen style as the world, 5s to team base. Display
                // only, clamped 5..1 and never 0 while dead; the
                // server's deadflush/N_TRYSPAWN gate is authoritative
                // and the death window button mirrors this count.
                if(m_koth && d == player1)
                {
                    int remain = 5000 - (lastmillis - d->lastpain);
                    int secs = remain > 0 ? (remain + 999)/1000 : 1;
                    if(secs > 5) secs = 5;
                    pushfont(); setfont("oswald_bold"); settextscale(1.2f);
                    draw_textx("Respawn at your base in %d...", X/2.0f,
                               hudvirtualheight(h)*0.72f, 255, 255, 221, 255,
                               TEXT_CENTER_UP|TEXT_SHADOW, -1, -1, secs);
                    settextscale(1.f); popfont();
                }
            }
            return;
        }
        // v0.1.16: use the readable digital font for all HUD text
        // (health/mana globe numerals, cooldowns, hints) - Ed: make sure
        // the globe text is legible.
        pushfont();
        setfont("oswald_bold"); // v0.1.22: use clean digital font (was default/blocky)
        int mana = 0, maxmana = 0;
        rpg::getclientmana(mana, maxmana);
        float hpf = d->maxhealth > 0 ? float(d->health) / float(d->maxhealth) : 0;
        float mpf = maxmana > 0 ? float(mana) / float(maxmana) : 0;
        int clevel = 1, cxp = 0;
        rpg::getclientstats(clevel, cxp);
        // XP progress within the current level, from the server-side XP table
        // (levels 1-10). Level 1 starts at 0; max level shows full.
        float xpf = 1.0f;
        {
            int base = clevel <= 1 ? 0 : rpg::xpforlevel(clevel);
            int next = clevel >= rpg::MAX_LEVEL ? -1 : rpg::xpforlevel(clevel + 1);
            if(next > base) xpf = clamp(float(cxp - base) / float(next - base), 0.0f, 1.0f);
        }
        hpf = clamp(hpf, 0.0f, 1.0f);
        mpf = clamp(mpf, 0.0f, 1.0f);

        float X = w*hudvirtualheight(h)/h;   // virtual width (hudV = virtual height)
        float sw = 1500.0f;                  // strip width (native art is 1024x156)
        float sh = sw*156.0f/1024.0f;
        float sx = (X - sw)/2, sy = hudvirtualheight(h) - sh - 24.0f;
        float s = sw/1024.0f;                // native-art -> virtual scale

        // Orb fills draw FIRST, generously sized, then the strip frame draws
        // OVER them (user call, Oct 19: "put them behind the hud"). The fills
        // used to draw on top of the frame, which left each disc visibly
        // pasted over the strip with its edge crossing the chrome ring.
        // Now the ring art masks the fill edges: each fill box (native
        // 6,8,136 left and 882,8,136 right) covers the full dark socket and
        // tucks under the rim, and the rim's opaque pixels hide the overflow,
        // so the fill reads as seated inside the socket. The health numerals
        // draw last, on top of everything, to stay readable. Fills grow
        // from the bottom as before.
        float osz = 136*s;
        float ox = sx + 6*s, oy = sy + 8*s;
        float xx = sx + 882*s, xy = sy + 8*s;
        glBindTexture(GL_TEXTURE_2D, rpg_loadtex("packages/ui/rpg/hud/globe_mana.png")->id);
        if(mpf > 0) rpg_drawtexuv(ox, oy + osz*(1-mpf), osz, osz*mpf, 0, 1-mpf, 1, 1);
        glBindTexture(GL_TEXTURE_2D, rpg_loadtex("packages/ui/rpg/hud/globe_hp.png")->id);
        if(hpf > 0) rpg_drawtexuv(xx, xy + osz*(1-hpf), osz, osz*hpf, 0, 1-hpf, 1, 1);

        // strip frame over the fills
        glBindTexture(GL_TEXTURE_2D, rpg_loadtex("packages/ui/rpg/hud/strip.png")->id);
        rpg_drawtexuv(sx, sy, sw, sh, 0, 0, 1, 1);

        // health numerals on top of everything (v0.1.27: 12% of orb diameter,
        // down from v0.1.25's 16% - Ed: "mana and health font is too big
        // still". The v0.1.26 editor merge did NOT revert the v0.1.25 sizes
        // (no font lines in the v0.1.25->v0.1.26 diff); 16% was simply
        // still too big, so this goes visibly smaller, not sideways.)
        defformatstring(hps)("%d/%d", d->health, d->maxhealth);
        rpg_hudtextshadow(hps, xx + osz/2, xy + osz/2, osz*0.12f);

        // v0.1.17: mana numerals on the mana globe (Ed: mana has no text)
        // v0.1.27: same 16% -> 12% reduction as health, above.
        defformatstring(mps)("%d/%d", mana, maxmana);
        rpg_hudtextshadow(mps, ox + osz/2, oy + osz/2, osz*0.12f);

        // experience bar (middle thin recess), native x 153-870, y 28-48
        // User design change Oct 19: center bar is XP (was health); fills toward level-up.
        float bx0 = sx + 153*s, by0 = sy + 28*s, bw = (870-153)*s, bh = (48-28)*s;
        // XP bar uses the yellow/green bar_xp.png (matches globe_xp orb).
        // Red is reserved for health only.
        glBindTexture(GL_TEXTURE_2D, rpg_loadtex("packages/ui/rpg/hud/bar_xp.png")->id);
        if(xpf > 0) rpg_drawtexuv(bx0, by0, bw*xpf, bh, 0, 0, xpf, 1);

        // Breath meter (Dec 26): centered above the strip, WoW-style
        // blue bar with seconds; red flashing at/below the warn
        // threshold, "Drowning" once empty. Hidden at full breath on
        // the surface. Geometry in strip scale s so it tracks the HUD.
        {
            int breathshown = rpg_breathdisplay();
            if(breathshown >= 0 && rpg_breath_maxms > 0)
            {
                float bw2 = 420*s, bh2 = 26*s;
                float bx2 = sx + (sw - bw2)/2, by2 = sy - 50*s;
                float frac = clamp(float(breathshown)/float(rpg_breath_maxms), 0.0f, 1.0f);
                bool warn = breathshown <= rpg::env::BREATH_WARN_MS;
                // frame + dark track
                rpg_solidquad(bx2 - 2*s, by2 - 2*s, bw2 + 4*s, bh2 + 4*s, 0.75f, 0.78f, 0.82f, 0.9f);
                rpg_solidquad(bx2, by2, bw2, bh2, 0.04f, 0.07f, 0.12f, 0.85f);
                if(frac > 0)
                {
                    if(warn)
                    {
                        // red flash: alternate bright/dim twice a second
                        float a = ((lastmillis/250) % 2) ? 1.0f : 0.45f;
                        rpg_solidquad(bx2, by2, bw2*frac, bh2, 0.9f, 0.12f, 0.08f, a);
                    }
                    else rpg_solidquad(bx2, by2, bw2*frac, bh2, 0.15f, 0.45f, 0.95f, 0.95f);
                }
                // label + seconds (default font: digit_white has no letters)
                pushfont(); setfont("oswald_bold");
                if(breathshown <= 0)
                    rpg_hudtextshadow("Drowning", bx2 + bw2/2, by2 + bh2/2, 19*s);
                else
                {
                    defformatstring(brs)("Breath %d", (breathshown + 999)/1000);
                    rpg_hudtextshadow(brs, bx2 + bw2/2, by2 + bh2/2, 19*s);
                }
                popfont();
                setfont("oswald_bold"); // restore HUD font for slots below
            }
        }

        // action slots (lower recess): 10 slots on keys 1-0; v0.1.8: the
        // character's class abilities fill slots 1..N in classabilities()
        // order (v0.1.146: filler first — Warrior: Quick Slash, Power
        // Strike, Rend; Magi: Spark/Arcane/Ice Bolt; Ranger: Quick Shot,
        // Arrow Shot, Venom Shot). Remaining slots are empty kit frames.
        // Nov 27 (assign-to-bar): the slots show the RESOLVED hotbar map
        // (rpg::hotbarmap) instead of the fixed class order — an assigned
        // ability takes its chosen slot, unassigned slots keep the
        // auto-fill, and nothing assigned = the old order exactly.
        Texture *slottex = rpg_loadtex("packages/ui/rpg/slots/slot.png");
        static const char *abiconfiles[19] = {
            "packages/ui/rpg/hud/icon_powerstrike.png", // 0 Power Strike
            "packages/ui/rpg/hud/icon_sparkbolt.png",   // 1 Spark Bolt
            NULL,                                       // 2 Basic (right-click)
            "packages/ui/rpg/hud/icon_arcanebolt.png",  // 3 Arcane Bolt
            "packages/ui/rpg/hud/icon_icebolt.png",     // 4 Ice Bolt
            "packages/ui/rpg/hud/icon_arrowshot.png",   // 5 Arrow Shot
            "packages/ui/rpg/hud/icon_venomshot.png",   // 6 Venom Shot (v0.1.8)
            "packages/ui/rpg/hud/icon_rend.png",        // 7 Rend (v0.1.8)
            "packages/ui/rpg/hud/icon_quickshot.png",   // 8 Quick Shot (bow art on the HUD tile, Nov 27)
            "packages/ui/rpg/hud/icon_quickslash.png",  // 9 Quick Slash (sword art on the HUD tile, Nov 27)
            "packages/ui/rpg/hud/icon_arcanenova.png",  // 10 Arcane Nova (Magi AoE, Nov 29)
            "packages/ui/rpg/hud/icon_flamestrike.png", // 11 Flamestrike (Magi AoE, Nov 29)
            "packages/ui/rpg/hud/icon_blizzard.png",    // 12 Blizzard (Magi AoE, Nov 29)
            "packages/ui/rpg/hud/icon_cripplingshot.png", // 13 Crippling Shot (Ranger trio, Nov 29)
            "packages/ui/rpg/hud/icon_volley.png",      // 14 Volley (Ranger trio, Nov 29)
            "packages/ui/rpg/hud/icon_heartseeker.png", // 15 Heartseeker (Ranger trio, Nov 29)
            "packages/ui/rpg/hud/icon_shieldsmash.png", // 16 Shield Smash (Warrior trio, Nov 29)
            "packages/ui/rpg/hud/icon_concussiveblow.png", // 17 Concussive Blow (Warrior trio, Nov 29)
            "packages/ui/rpg/hud/icon_sweepingblow.png", // 18 Sweeping Blow (Warrior trio, Nov 29)
        };
        int hudids[10];
        if(player1 && player1->name[0]) rpg::hotbarmap(player1->name, hudids, 10);
        else loopi(10) hudids[i] = -1;
        // v0.1.30: larger slot boxes, still inside the HUD frame.
        // 64*s boxes moved up to 84*s keep the bottom at sy+148*s,
        // inside the strip (strip height is ~156*s, bottom margin kept).
        // v0.1.31 (Ed, Oct 27): slots still sat below the strip's
        // black area in game. The strip art is black only from
        // y 48 to 144 (native 1024x156), transparent below 144, so
        // 84-148 boxes hung 4px into transparency. At 64*s the
        // boxes sit 64-128, fully over black with margin both sides,
        // clear of the XP bar (28-48).
        float slotn = 64*s, sloty = sy + 64*s;
        loopi(10)
        {
            float qx = sx + (160 + i*70)*s;
            glBindTexture(GL_TEXTURE_2D, slottex->id);
            rpg_drawtexuv(qx, sloty, slotn, slotn, 0, 0, 1, 1);
            if(hudids[i] >= 0)
            {
                // v0.1.42: action-bar hit-rect for the click handler (same
                // geometry as the drawn slot frame and the hover tooltip).
                rpg_hotbar_rect[i][0] = qx; rpg_hotbar_rect[i][1] = sloty;
                rpg_hotbar_rect[i][2] = qx + slotn; rpg_hotbar_rect[i][3] = sloty + slotn;
                // Drag-and-drop step 2 (Dec 1): the drag source slot shows
                // an empty frame while the drag is live (the icon rides
                // with the cursor as the ghost, drawn below); the hit
                // rect stays, so dropping back on the source is a no-op.
                if(rpg_hotbardragsrc() != i)
                {
                    int aid = hudids[i];
                    if(aid >= 0 && aid < rpg::ABILITY_COUNT && abiconfiles[aid])
                    {
                        Texture *abtex = rpg_loadtex(abiconfiles[aid]);
                        glBindTexture(GL_TEXTURE_2D, abtex->id);
                        // v0.1.30: icon drops below the top strip reserved
                        // for the key number inside the box, so number and
                        // icon never overlap.
                        rpg_drawtexuv(qx + 9*s, sloty + 18*s, slotn - 18*s, slotn - 18*s, 0, 0, 1, 1);
                    }
                    int cd = rpg::cooldownleft(aid, totalmillis);
                    if(cd > 0)
                    {
                        rpg_fillrect(qx, sloty, slotn, slotn, 0.0f, 0.0f, 0.0f, 0.65f);
                        defformatstring(cds)("%d", (cd+999)/1000); // v0.1.24: whole seconds - digit_white has no "." glyph (it rendered as "0", so 2.5 showed as 205)
                        // cooldown numeral contained in the slot (v0.1.27: 26% of
                        // slot size, down from v0.1.25's 32% - same "still too big"
                        // call as the globe numerals, above)
                        rpg_hudtextc(cds, qx + slotn/2, sloty + slotn/2, slotn*0.26f);
                    }
                }
            }
            defformatstring(knum)("%d", (i+1)%10);
            // v0.1.30: key number inside the slot box, horizontally
            // centered, in the top strip above the icon. Agreed design
            // Oct 26: numbers inside, boxes larger, all inside the frame.
            rpg_hudtextc(knum, qx + slotn/2, sloty + 9*s, 14*s);
        }

        // Drag-and-drop step 2 (Dec 1): while a Shift+drag is live, the
        // dragged ability's icon follows the cursor (same tile as the
        // slot, 75% opacity so the world shows through) and the slot
        // under the cursor gets a gold highlight frame. The source slot
        // itself was left an empty frame by the loop above.
        if(rpg_hotbardraglive())
        {
            float cx = 0, cy = 0;
            rpg::cursorget(cx, cy);
            rpg::cursorclamp(cx, cy, w, h);
            rpg::cursorget(cx, cy);
            float vx = cx * hudvirtualheight(h) / h;
            float vy = cy * hudvirtualheight(h) / h;
            int hoverSlot = rpg_hotbarslotat(vx, vy);
            if(hoverSlot >= 0)
            {
                float hx = sx + (160 + hoverSlot*70)*s;
                float hb = 3*s; // gold frame, 3 virtual px thick
                rpg_fillrect(hx - hb, sloty - hb, slotn + 2*hb, hb, 1.0f, 0.8f, 0.2f, 1.0f);
                rpg_fillrect(hx - hb, sloty + slotn, slotn + 2*hb, hb, 1.0f, 0.8f, 0.2f, 1.0f);
                rpg_fillrect(hx - hb, sloty, hb, slotn, 1.0f, 0.8f, 0.2f, 1.0f);
                rpg_fillrect(hx + slotn, sloty, hb, slotn, 1.0f, 0.8f, 0.2f, 1.0f);
            }
            int daid = rpg_hotbardragability();
            if(daid >= 0 && daid < rpg::ABILITY_COUNT && abiconfiles[daid])
            {
                Texture *abtex = rpg_loadtex(abiconfiles[daid]);
                glBindTexture(GL_TEXTURE_2D, abtex->id);
                // rpg_drawtexuv resets the colour to opaque, so the
                // translucent ghost draws via drawquad directly.
                glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
                glColor4f(1, 1, 1, 0.75f);
                drawquad(vx - slotn/2, vy - slotn/2, slotn, slotn, 0, 0, 1, 1, false, false);
                glColor4f(1, 1, 1, 1);
            }
        }

        // HUD ability tooltip (Ed, Oct 24): hover over an action bar slot to see
        // what the ability does. Same pattern as character page tooltip: hover
        // shows info, click still activates. Tooltip appears above the slot.
        // FIX (Nov 13): the tooltip never showed because this read
        // ::g3d_cursorpos, which returns (0.5, 0.5) - screen centre -
        // whenever no 2D GUI is open, i.e. during all of normal mouselook
        // play, so the hover point sat at the crosshair and never reached
        // a hotbar slot. The RPG free cursor (rpg::cursorget, screen px)
        // is the one that actually moves with the mouse during play
        // (game::cursormove -> cursoraccum), it is the same source the
        // hotbar click path and the drawn world cursor use, and it is
        // visible on screen - so hover and click now agree. Convert px
        // to virtual exactly like rpg_doclick does.
        {
            float cx = 0, cy = 0;
            rpg::cursorget(cx, cy);
            rpg::cursorclamp(cx, cy, w, h);
            rpg::cursorget(cx, cy);
            float vx = cx * hudvirtualheight(h) / h;
            float vy = cy * hudvirtualheight(h) / h;
            int hoverSlot = -1;
            int hoverAid = -1;
            loopi(10)
            {
                if(hudids[i] < 0) continue;
                float qx = sx + (160 + i*70)*s;
                if(vx >= qx && vx < qx + slotn && vy >= sloty && vy < sloty + slotn)
                {
                    hoverSlot = i;
                    hoverAid = hudids[i];
                    break;
                }
            }
            // v0.1.24: tooltip + hint line use digital (full charset).
            // digit_white is digits/punctuation only, so ability names and
            // the hint line were invisible in v0.1.23.
            pushfont();
            setfont("oswald");
            // Hover delay (Dec 1, step 3, D3): 0.5 s of continuous hover
            // on the same slot before the tooltip shows (the inventory /
            // sheet pattern, rpg.cfg hover_since). A live drag resets the
            // timer, so no tooltip pops the moment a drag ends over a slot.
            if(rpg_hotbardraglive()) { rpg_tip_hover_slot = -1; rpg_tip_hover_since = 0; }
            else if(hoverSlot != rpg_tip_hover_slot) { rpg_tip_hover_slot = hoverSlot; rpg_tip_hover_since = totalmillis; }
            bool tip_ready = hoverSlot >= 0 && (totalmillis - rpg_tip_hover_since) >= 500;
            if(tip_ready && hoverAid >= 0 && hoverAid < rpg::ABILITY_COUNT && rpg::validability(hoverAid))
            {
                float tpxh = 24*s;  // tooltip text height (v0.1.25: was 28*s)
                float tpad = 12*s;  // padding
                // Lines come from rpg_tiplines (shared with rpgtesttipfit);
                // AoE damage already wraps onto two lines there.
                rpg_tipline tlines[RPG_TIP_MAXLINES];
                int nlines = rpg_tiplines(hoverAid, tlines, RPG_TIP_MAXLINES);
                float tw = 420*s;  // tooltip width
                float th = nlines * (tpxh + 4*s) + tpad*2;
                // Position: centered on slot, above it, clamped to screen
                float slotCx = sx + (160 + hoverSlot*70)*s + slotn/2;
                float tx = slotCx - tw/2;
                if(tx < 10) tx = 10;
                if(tx + tw > X - 10) tx = X - 10 - tw;
                float ty = sloty - th - 12*s;
                if(ty < 10) ty = sloty + slotn + 12*s;  // below if no room above
                // Background: dark with border. NOTE (Dec 1): this used
                // rpg_fillrect, whose bare glDisable + glBegin quads
                // never rendered a visible box here (the same failure the
                // BG-cluster CANCEL button hit Nov 3); rpg_solidquad
                // (blank.png texture + drawquad) is the path that draws.
                rpg_solidquad(tx, ty, tw, th, 0.05f, 0.05f, 0.08f, 0.92f);
                // Border (top edge highlight)
                rpg_solidquad(tx, ty, tw, 2*s, 0.4f, 0.4f, 0.5f, 1.0f);
                rpg_solidquad(tx, ty + th - 2*s, tw, 2*s, 0.4f, 0.4f, 0.5f, 1.0f);
                rpg_solidquad(tx, ty, 2*s, th, 0.4f, 0.4f, 0.5f, 1.0f);
                rpg_solidquad(tx + tw - 2*s, ty, 2*s, th, 0.4f, 0.4f, 0.5f, 1.0f);
                // Text lines, fit-scaled to the box when over-long.
                float ly = ty + tpad;
                loopi(nlines)
                {
                    rpg_hudtextfit(tlines[i].text, int(tx + tpad), int(ly), tpxh*tlines[i].scale, tw - 2*tpad);
                    ly += tpxh*tlines[i].scale + 4*s;
                }
            }
        }

        // v0.1.25: the "[I] inventory [C] character" hint line is GONE - it is
        // replaced by the clickable radar icons (item 4, drawrpgradar below).
        popfont(); // end digital (tooltip), restores digit_white context
        popfont();
    }

    // TEST-ONLY (harness, Dec 1 step 3): engine-measured tooltip line
    // widths for every ability, in digital-font units against the
    // 1056-unit body budget (396*s of text at 24*s) and the 918-unit
    // name budget, plus the fit-scale factor the draw path applies
    // (1.000 = fits as-is). Measures rpg_tiplines, so the measured
    // lines are the drawn lines. s cancels (ratios only).
    ICOMMAND(rpgtesttipfit, "", (),
    {
        float save = gtextscale;
        pushfont(); setfont("oswald");
        float baseh = (curfont && curfont->scale > 0) ? float(curfont->scale) : 59.0f;
        loopi(rpg::ABILITY_COUNT)
        {
            rpg_tipline tlines[RPG_TIP_MAXLINES];
            int n = rpg_tiplines(i, tlines, RPG_TIP_MAXLINES);
            loopj(n)
            {
                float pxh = 24.0f * tlines[j].scale;
                settextscale(pxh/baseh);
                float w = text_widthf(tlines[j].text);
                // Budget is the text area in the same (s=1) units as w:
                // tw - 2*tpad = 396; w already carries the pxh scale, so
                // the budget does NOT divide by pxh (a 1056 here would be
                // the unscaled advance sum, 2.667x too generous).
                float budget = 420.0f - 24.0f;
                float fit = w > budget ? budget/w : 1.0f;
                conoutf("rpgtesttipfit: id=%d line=%d w=%.0f budget=%.0f fit=%.3f %s", i, j, w, budget, fit, tlines[j].text);
            }
        }
        settextscale(save);
        popfont();
    });
    // TEST-ONLY (harness, Dec 1 step 3): hover-delay state for the
    // tooltip (slot, ms since hover started, ready = 500 ms elapsed).
    ICOMMAND(rpgtesttipstate, "", (),
    {
        int elapsed = rpg_tip_hover_slot >= 0 ? totalmillis - rpg_tip_hover_since : -1;
        int ready = (rpg_tip_hover_slot >= 0 && elapsed >= 500 && !rpg_hotbardraglive()) ? 1 : 0;
        conoutf("rpgtesttipstate: hoverSlot=%d elapsed=%d ready=%d drag=%d", rpg_tip_hover_slot, elapsed, ready, rpg_hotbardraglive() ? 1 : 0);
    });

    // RPG chat box v1 (user design, Oct 19): tabbed World | Clan | System panel,
    // bottom-right of the screen on RPG maps only. Console lines are tapped via
    // rpg_chat_tap (hooked in conoutfv): CON_CHAT -> World, CON_TEAMCHAT -> Clan,
    // WoW chat Phase 3 (Nov 25): the active tab is a VARP so the chat
    // prompt (rpgchat in data/menus/rpg.cfg) can route input: World -> say,
    // Clan -> sayclan, Whisper -> reply to the last whisperer, System is
    // read-only and falls back to World.
    VARP(rpg_chattab, 0, 0, 4); // 0 World 1 Clan 2 Party 3 Whisper 4 System
    // WoW chat Phase 3 (Nov 25): dock corner, persisted via VARP (config.cfg).
    // 0 = docked bottom-right (the v1 position), 1 = docked bottom-left.
    // The box is C++-drawn, not a 2D menu, so the dock anchor lives here in
    // place (engine-reference §1: extend the box, do not rebuild it as a
    // guiframe); the model mirrors guidockright — dock to an edge with a
    // fixed 24px gap. Changed with `rpgchatdock <0|1>`.
    VARP(rpg_chatdock, 0, 0, 1);
    // WoW chat Phase 2 (Nov 23): timestamps default OFF, fading default ON
    // (WoW defaults). Both persist via VARP.
    VARP(rpg_chattimestamps, 0, 0, 1);
    VARP(rpg_chatfade, 0, 1, 1);
    // Stock WoW behavior (Ed, Dec 22): chat history does NOT persist
    // across sessions by default -- login starts with a fresh scrollback
    // (clan MOTD / system notices are server-sent fresh and unaffected).
    // Set rpg_chathistory 1 to opt back into the Phase 2 add-on-style
    // save/replay of config/chathistory.cfg. When off, the file is
    // neither loaded nor written, so a stale file is simply ignored.
    VARP(rpg_chathistory, 0, 0, 1);
    // WoW chat Phase 2 (Nov 23): substring filter — a line containing this
    // text is blocked from all tabs. Empty = no filtering. Persists.
    SVARP(rpg_chatfilter, "");
    // Getting Started tutorial (Ed, Dec 13): rpg_tutorial_pending
    // holds the name of a just-created character awaiting its first
    // load into the world; the spawn handler (client.cpp) opens the
    // tutorial for that character unless rpg_tutorial_dontshow (the
    // panel's checkbox) is set. Both persist in config.cfg, so the
    // checkbox applies to the next new character on this PC.
    VARP(rpg_tutorial_dontshow, 0, 0, 1);
    SVARP(rpg_tutorial_pending, "");
    SVARP(rpg_tutorial_seen, "");

    // Tab ids live in game.h (shared with the slash parser, client.cpp).
    // WoW chat Phase 2 (Nov 23): millis = lastmillis at arrival (fade age),
    // or -1 for replayed history (stamped on first draw, so the fade clock
    // starts when the player first sees the line); stamp = "[HH:MM]"
    // wall-clock prefix at arrival ("" for replayed history).
    struct rpg_chatline { string text; string stamp; int millis; };
    struct rpg_chatrow { string text; int millis; }; // wrapped visual row (Phase B)
    static vector<rpg_chatline> rpg_chatbuf[RPG_CHAT_NTABS];
    // WoW chat Phase 1 (Nov 14): scrollback cap 500/tab (was 50), and a
    // per-tab scroll offset for wheel scrolling. 0 = locked to the newest
    // line (auto-scroll); >0 = scrolled up by that many lines. The visible
    // window is RPG_CHAT_VISIBLE lines.
    static const int RPG_CHAT_CAP = 500;
    static const int RPG_CHAT_VISIBLE = 8;
    static int rpg_chatscroll[RPG_CHAT_NTABS] = { 0, 0, 0, 0, 0 };
    static const char *rpg_chatnames[RPG_CHAT_NTABS] = { "World", "Clan", "Party", "Whisper", "System" };
    // channel colors: warm white / green / pink / amber (WoW whisper pink,
    // research report §7.1: whisper = pink/purple)
    static const float rpg_chancol[RPG_CHAT_NTABS][3] = {
        { 1.00f, 0.93f, 0.86f }, { 0.55f, 1.00f, 0.55f }, { 0.62f, 0.55f, 1.00f }, { 1.00f, 0.55f, 1.00f }, { 1.00f, 0.78f, 0.42f }
    };
    // tab hit-rects from the last draw (virtual coords), for click routing
    static float rpg_chattabs[RPG_CHAT_NTABS][4];
    static int rpg_chatunread[RPG_CHAT_NTABS] = { 0, 0, 0, 0, 0 }; // Dec 11: unread counts for inactive tabs
    // chat box rect from the last draw (virtual coords), for wheel hover
    static float rpg_chatboxrect[4] = { 0, 0, 0, 0 };

    // Chat surface (user ruling, Oct 19): the tabbed box is the chat surface
    // on EVERY map (world + battlegrounds). While active, player chat lives
    // only in the box; the engine suppresses the stock left-side feed and
    // bottom-left input line (console.cpp). HUD strip/radar/target keep
    // their per-map behavior - this gate covers the CHAT surface only.
    bool chatboxactive()
    {
        // TEST-ONLY: rpg_testforce (defined in client.cpp) allows harness testing on stock maps
        extern int rpg_testforce;
        if(rpg_testforce && player1 && player1->state == CS_ALIVE) return true;
        return rpg::connected() && player1 && player1->state == CS_ALIVE;
    }

    bool rpg_serverline(const char *line); // defined below, next to rpg_chattabclick

    // WoW chat Phase 2 (Nov 23): "[HH:MM]" wall-clock prefix, local time.
    // Same time()/localtime()/strftime idiom as the radar clock (fps.cpp ~3904).
    static void rpg_chatstamp(string &dst)
    {
        time_t now = time(NULL);
        struct tm *lt = localtime(&now);
        if(lt)
        {
            char tbuf[16];
            if(strftime(tbuf, sizeof(tbuf), "[%H:%M]", lt) > 0) { copystring(dst, tbuf); return; }
        }
        dst[0] = '\0';
    }

    // WoW chat Phase 2 (Nov 23): AddChatFilter hook — runs in rpg_chat_tap
    // BEFORE routing. Return true to block the line from every tab (WoW
    // ChatFrame_AddMessageEventFilter semantics: true = suppress, and a
    // blocked line reaches no further filter). The stock rule is the
    // rpg_chatfilter substring var (empty = no filtering); add-on or
    // engine filters plug in here.
    static bool rpg_chatfilterline(int type, const char *line)
    {
        if(rpg_chatfilter[0] && line && strstr(line, rpg_chatfilter)) return true;
        return false;
    }

    void rpg_chat_tap(int type, const char *line)
    {
        if(!rpg::connected()) return;
        // WoW chat Phase 2 (Nov 23): filters run before routing — a blocked
        // line reaches no tab.
        if(rpg_chatfilterline(type, line)) return;
        int tab = -1;
        if(type & CON_CHAT) tab = RPG_CHAT_WORLD;
        else if(type & CON_TEAMCHAT) tab = RPG_CHAT_CLAN;
        else if(type & CON_PARTY) tab = RPG_CHAT_PARTY;
        else if(type & CON_WHISPER) tab = RPG_CHAT_WHISPER; // WoW chat Phase 3 (Nov 25)
        else if(!strncmp(line, "rpg: ", 5))
        {
            // keep the System tab readable: skip high-frequency debug chatter
            if(!strncmp(line, "rpg: hover", 10)) return;
            if(strstr(line, "auto-attack tick")) return;
            if(strstr(line, "hotbar drag") || strstr(line, "moves inventory")) return;
            if(!strncmp(line, "rpg: selected", 13) || !strncmp(line, "rpg: deselected", 15)) return;
            if(strstr(line, "rpg: placing") || strstr(line, "rpg: frame:")) return;
            tab = RPG_CHAT_SYSTEM;
        }
        // v0.1.9: specific server status lines go to the System tab, not the
        // main feed (mirrored in game::rpg_ownline, client.cpp). CON_INFO only.
        else if((type & CON_INFO) && rpg_serverline(line)) tab = RPG_CHAT_SYSTEM;
        if(tab < 0) return;
        if(tab != rpg_chattab && rpg_chatunread[tab] < 99) rpg_chatunread[tab]++;
        vector<rpg_chatline> &b = rpg_chatbuf[tab];
        rpg_chatline cl; copystring(cl.text, line);
        cl.millis = lastmillis;
        rpg_chatstamp(cl.stamp);
        b.add(cl);
        int dropped = 0;
        while(b.length() > RPG_CHAT_CAP) { b.remove(0); dropped++; }
        // WoW chat Phase 1 (Nov 14): anchor. If the user scrolled up, keep
        // the same lines visible: a new line pushes the window down by 1
        // (offset++), a dropped line pulls it up by 1 (offset--). Net
        // offset += 1 - dropped. At the bottom (offset 0) nothing changes
        // and the view auto-scrolls to the newest line.
        if(rpg_chatscroll[tab] > 0)
        {
            rpg_chatscroll[tab] += 1 - dropped;
            if(rpg_chatscroll[tab] < 0) rpg_chatscroll[tab] = 0;
        }
    }

    // WoW chat Phase 3 (Nov 25): CHAT_MSG_* event routing. One entry point
    // per incoming server chat event (client.cpp parsemessages); the event
    // selects the tab (via the conoutf type) and the prefix, and the print
    // goes through conoutf so the Phase 2 filter hook (rpg_chat_tap) and
    // per-tab persistence apply unchanged. `sender` is the colorname() of
    // the other party; `tag` is the clan tag for CHAT_MSG_GUILD, else NULL.
    void rpg_chat_event(int ev, const char *sender, const char *text, const char *tag)
    {
        if(!text) return;
        // Chat Phase B: typed event for subscribers (actor = sender
        // without colour codes, target = clan tag, a = CHAT_MSG_*).
        {
            char plain[64]; int pi = 0;
            for(const char *s = sender ? sender : ""; *s && pi < (int)sizeof(plain) - 1; s++)
            {
                if(*s == '\f' && s[1]) { s++; continue; }
                plain[pi++] = *s;
            }
            plain[pi] = '\0';
            rpg::events::emit(rpg::events::EV_CHAT_MESSAGE, plain, tag ? tag : "", ev, 0, 0, 0, 0, text);
        }
        switch(ev)
        {
            case CHAT_MSG_SAY: // World
                conoutf(CON_CHAT, "%s:\f0 %s", sender ? sender : "", text);
                break;
            case CHAT_MSG_GUILD: // Clan
                if(tag && tag[0]) conoutf(CON_TEAMCHAT, "[%s] %s:\f1 %s", tag, sender ? sender : "", text);
                else conoutf(CON_TEAMCHAT, "%s:\f1 %s", sender ? sender : "", text);
                break;
            case CHAT_MSG_PARTY: // Party (violet, WoW party blue/purple family)
                conoutf(CON_PARTY, "[Party] %s:\fv %s", sender ? sender : "", text);
                break;
            case CHAT_MSG_WHISPER: // incoming whisper
                conoutf(CON_WHISPER, "[Whisper] From %s:\f5 %s", sender ? sender : "", text);
                break;
            case CHAT_MSG_WHISPER_INFORM: // outgoing whisper copy from the server
                conoutf(CON_WHISPER, "[Whisper] To %s:\f5 %s", sender ? sender : "", text);
                break;
            case CHAT_MSG_SYSTEM: // System ("rpg: " prefix is what the tap routes on)
                conoutf("rpg: %s", text);
                break;
            default: break;
        }
    }

    // WoW chat Phase 3 (Nov 25): set the active tab from the slash parser
    // (client.cpp). Clamped; the tab strip is 0..RPG_CHAT_NTABS-1.
    void rpg_chatsettab(int tab)
    {
        if(tab < 0) tab = 0;
        if(tab >= RPG_CHAT_NTABS) tab = RPG_CHAT_NTABS-1;
        rpg_chattab = tab;
        rpg_chatunread[tab] = 0;
    }

    // Tab while the chat input is open cycles the sticky channel
    // (WoW Tab channel cycling, Dec 22). Called only from consolekey
    // when a chat-box input is open, so Tab target cycling outside
    // chat is untouched. System is read-only, so the cycle skips it:
    // World -> Clan -> Party -> Whisper -> World.
    void rpg_chattabcycle()
    {
        int next = rpg_chattab + 1;
        if(next >= RPG_CHAT_SYSTEM) next = RPG_CHAT_WORLD;
        rpg_chatsettab(next);
    }

    // WoW chat Phase 3 (Nov 25): dock the chat box (rpgchatdock <0|1>).
    // 0 = bottom-right (the v1 position), 1 = bottom-left. Persists via
    // the rpg_chatdock VARP (config.cfg). Prints a System-tab note so the
    // player sees the change took.
    ICOMMAND(rpgchatdock, "i", (int *v),
    {
        int d = *v;
        if(d < 0) d = 0;
        if(d > 1) d = 1;
        rpg_chatdock = d;
        conoutf("rpg: chat docked %s.", d == 1 ? "bottom-left" : "bottom-right");
    });

    // TEST-ONLY (harness): print the dock corner + box rect recorded by the
    // last drawrpgchat, so a headless run can prove the dock geometry.
    ICOMMAND(rpgtestchatrect, "", (),
    {
        conoutf("rpgtestchatrect: dock %d box [%.0f %.0f %.0f %.0f] tab %d", rpg_chatdock,
            rpg_chatboxrect[0], rpg_chatboxrect[1], rpg_chatboxrect[2], rpg_chatboxrect[3], rpg_chattab);
    });

    // TEST-ONLY (harness): print a chat tab's buffered lines to the console
    // (stdout in a headless run), so a probe can prove which tab a line
    // landed in. Prints the tab name, line count and the last 3 lines.
    void rpg_chatdump(int tab)
    {
        if(tab < 0 || tab >= RPG_CHAT_NTABS) { conoutf("rpgtestchatdump: bad tab %d", tab); return; }
        vector<rpg_chatline> &b = rpg_chatbuf[tab];
        conoutf("rpgtestchatdump: tab %d (%s) %d lines", tab, rpg_chatnames[tab], b.length());
        int start = max(0, b.length() - 3);
        loopi(b.length() - start) conoutf("rpgtestchatdump: [%d] %s", start+i, b[start+i].text);
    }

    // colored text helpers (the strip helpers are white-only)
    static void rpg_chattext(const char *str, int left, int top, float pxh, float r, float g, float b)
    {
        // v0.1.8: shadow for readability (Ed: quest tracker unreadable)
        // v0.1.30: shadow offset cut from 2px to 1px. Ed, Oct 27: the
        // 2px black copy read as a double line on chat and the quest
        // tracker, hard to read. Both use this helper, so one change
        // covers both; the black plates behind both already give contrast.
        glColor4f(0, 0, 0, 1.0f);
        rpg_hudtext(str, left+1, top+1, pxh);
        glColor4f(r, g, b, 1.0f);
        rpg_hudtext(str, left, top, pxh);
        glColor4f(1, 1, 1, 1.0f);
    }
    static void rpg_chattextc(const char *str, float cx, float cy, float pxh, float r, float g, float b, float maxw = 0)
    {
        // True centering by measured width (rpg_hudtextc precedent):
        // the old strlen*0.5*pxh estimate assumes a fixed-width font,
        // but digital is proportional, so "Whisper"/"System" sat right
        // of their tab centres. With maxw > 0 the label also shrinks
        // just enough to fit its box (guitextfit idiom) as a guard;
        // the tab bar itself sizes all five labels at one uniform
        // height (see drawrpgchat), so the guard never fires there.
        float save = gtextscale;
        float baseh = (curfont && curfont->scale > 0) ? float(curfont->scale) : 59.0f;
        settextscale(pxh/baseh);
        float wpx = text_widthf(str);
        settextscale(save);
        if(maxw > 0 && wpx > maxw && wpx > 0) { pxh *= maxw/wpx; wpx = maxw; }
        rpg_chattext(str, int(cx - wpx/2), int(cy - pxh/2), pxh, r, g, b);
    }

    // WoW chat Phase 2 (Nov 23): fade alpha for a line stamped at `millis`.
    // Fully visible 12 s, linear fade over the next 3 s, gone after 15 s.
    // When rpg_chatfade is off the line stays at full alpha until scrolled
    // out. A millis of -1 (replayed history not yet drawn) never fades —
    // drawrpgchat stamps it on first draw.
    static float rpg_chatfadealpha(int millis)
    {
        if(millis < 0) return 1.0f;
        if(!rpg_chatfade) return 1.0f;
        int age = lastmillis - millis;
        if(age <= 12000) return 1.0f;
        if(age >= 15000) return 0.0f;
        return float(15000 - age)/3000.0f;
    }

    // WoW chat Phase 2 (Nov 23): rpg_hudtext with an explicit alpha. The
    // glColor set by the caller is ignored by draw_text (it sets its own
    // colour from its r/g/b/a params), so fading must go through here.
    static void rpg_hudtexta(const char *str, int left, int top, float pxh, int alpha)
    {
        float save = gtextscale;
        float baseh = (curfont && curfont->scale > 0) ? float(curfont->scale) : 59.0f;
        settextscale(pxh/baseh);
        draw_text(str, left, top, 255, 255, 255, alpha);
        settextscale(save);
    }

    // Same two-pass layout as rpg_chattext (1px shadow offset), but with the
    // fade alpha applied to both passes. Renders identically to rpg_chattext
    // at full alpha.
    static void rpg_chattextf(const char *str, int left, int top, float pxh, float a)
    {
        int ai = int(a*255.0f);
        if(ai < 0) ai = 0;
        if(ai > 255) ai = 255;
        rpg_hudtexta(str, left+1, top+1, pxh, ai);
        rpg_hudtexta(str, left, top, pxh, ai);
    }
    // Chat Phase B line wrapping: word-wrap one logical line into
    // visual rows that fit the message area (the old rpg_chatfit
    // truncated at the right edge, losing the tail of long lines).
    // Colour codes (\fX) count as zero width; continuation rows are
    // indented two spaces and re-apply the last colour code seen, so
    // a wrapped whisper/clan line keeps its channel colour. Words
    // longer than a row hard-split.
    static int rpg_chatvislen(const char *s)
    {
        int n = 0;
        for(; *s; s++) { if(*s == '\f' && s[1]) { s++; continue; } n++; }
        return n;
    }
    static void rpg_chatwrap(const char *src, int maxchars, int millis, vector<rpg_chatrow> &out)
    {
        if(maxchars < 8) maxchars = 8;
        string cur; cur[0] = '\0';
        int curvis = 0;          // visible chars in cur (indent counts)
        bool hasword = false;    // cur holds a word (join with a space)
        char lastcolor = 0;
        const char *p = src ? src : "";
        while(*p)
        {
            while(*p == ' ') p++;
            if(!*p) break;
            const char *wend = p;
            while(*wend && *wend != ' ') wend++;
            int wlen = int(wend - p);
            char word[260];
            if(wlen > (int)sizeof(word) - 1) wlen = (int)sizeof(word) - 1;
            memcpy(word, p, wlen); word[wlen] = '\0';
            int wvis = rpg_chatvislen(word);
            if(hasword && curvis + 1 + wvis > maxchars)
            {
                { rpg_chatrow r; copystring(r.text, cur); r.millis = millis; out.add(r); }
                if(lastcolor) formatstring(cur)("  \f%c", lastcolor);
                else copystring(cur, "  ");
                curvis = 2; hasword = false;
            }
            if(curvis + (hasword ? 1 : 0) + wvis <= maxchars)
            {
                if(hasword) { concatstring(cur, " "); curvis++; }
                concatstring(cur, word);
                curvis += wvis; hasword = true;
                for(const char *s = word; *s; s++) if(*s == '\f' && s[1]) lastcolor = *++s;
            }
            else
            {
                // hard-split an over-long word across rows
                const char *s = word;
                while(*s)
                {
                    if(hasword) { concatstring(cur, " "); curvis++; hasword = false; }
                    int room = maxchars - curvis;
                    if(room < 1) room = 1;
                    int added = 0;
                    while(*s && added < room)
                    {
                        int cl = (int)strlen(cur);
                        if(*s == '\f' && s[1])
                        {
                            lastcolor = s[1];
                            if(cl < (int)sizeof(cur) - 3) { cur[cl] = *s; cur[cl+1] = s[1]; cur[cl+2] = '\0'; }
                            s += 2;
                            continue;
                        }
                        if(cl < (int)sizeof(cur) - 2) { cur[cl] = *s; cur[cl+1] = '\0'; }
                        s++; added++;
                    }
                    curvis += added; hasword = added > 0;
                    if(*s)
                    {
                        { rpg_chatrow r; copystring(r.text, cur); r.millis = millis; out.add(r); }
                        if(lastcolor) formatstring(cur)("  \f%c", lastcolor);
                        else copystring(cur, "  ");
                        curvis = 2; hasword = false;
                    }
                }
            }
            p = wend;
        }
        { rpg_chatrow r; copystring(r.text, cur); r.millis = millis; out.add(r); }
    }
    // Visual-row totals from the last draw, per tab (wheel scroll cap:
    // scroll offsets count visual rows now, not logical lines).
    static int rpg_chatvisrows[RPG_CHAT_NTABS] = { 0, 0, 0, 0 };

    bool rpg_chattabclick(float vx, float vy)
    {
        if(!chatboxactive()) return false;
        loopi(RPG_CHAT_NTABS)
            if(vx >= rpg_chattabs[i][0] && vx < rpg_chattabs[i][2] &&
               vy >= rpg_chattabs[i][1] && vy < rpg_chattabs[i][3])
            { rpg_chattab = i; rpg_chatunread[i] = 0; return true; }
        return false;
    }

    // WoW chat Phase 2 (Nov 23): click-to-open. Pure hit-test: true when the
    // point is inside the chat box rect recorded by drawrpgchat (tabs
    // included — the tab test above runs first, so this covers the message
    // area). The dispatcher (rpg_doclick, client.cpp) opens the input.
    bool rpg_chatboxclick(float vx, float vy)
    {
        if(!chatboxactive()) return false;
        return vx >= rpg_chatboxrect[0] && vx < rpg_chatboxrect[2] &&
               vy >= rpg_chatboxrect[1] && vy < rpg_chatboxrect[3];
    }

    // WoW chat Phase 2 (Nov 23): open the chat input prompt — the same
    // rpgchat input the Y / SLASH keys open (rpg.cfg).
    void rpg_chatopeninput()
    {
        execute("rpgchat \"\"");
    }

    // WoW chat Phase 2 (Nov 23): chat history persistence. The last
    // RPG_CHAT_HIST (100) lines per tab are saved to config/chathistory.cfg
    // (home dir, same config/ convention as config.cfg) on exit and replayed
    // on startup, with a "--- end of history ---" separator after the
    // replayed lines in each tab that had history. Lines are stored raw
    // (no timestamp prefix); replayed lines carry no stamp and age from
    // first draw, so they fade like any other line when fading is on.
    static const int RPG_CHAT_HIST = 100;
    static const char *RPG_CHAT_HISTFILE = "config/chathistory.cfg";
    static const char *RPG_CHAT_HISTSEP = "--- end of history ---";

    void rpg_chatsave()
    {
        if(!rpg_chathistory) return; // stock WoW: no cross-session history
        stream *f = openutf8file(RPG_CHAT_HISTFILE, "w");
        if(!f) return;
        f->printf("# Shattered Shield chat history — last %d lines per tab\n", RPG_CHAT_HIST);
        loopi(RPG_CHAT_NTABS)
        {
            f->printf("#tab %s\n", rpg_chatnames[i]);
            vector<rpg_chatline> &b = rpg_chatbuf[i];
            int start = max(0, b.length() - RPG_CHAT_HIST);
            for(int j = start; j < b.length(); j++)
            {
                // the separator is re-added on load, so it must not be
                // saved or it would accumulate a copy every session
                if(!strcmp(b[j].text, RPG_CHAT_HISTSEP)) continue;
                f->printf("%s\n", b[j].text);
            }
        }
        delete f;
    }

    void rpg_chatload()
    {
        static bool loaded = false;
        if(loaded) return;
        loaded = true;
        if(!rpg_chathistory) return; // stock WoW: fresh scrollback on login
        stream *f = openfile(RPG_CHAT_HISTFILE, "r");
        if(!f) return; // first run: no history file yet
        int tab = -1;
        string linebuf;
        while(f->getline(linebuf, sizeof(linebuf)))
        {
            // stream::getline keeps the trailing newline: strip it (and a
            // stray CR) so saved lines replay exactly as typed
            size_t n = strlen(linebuf);
            while(n > 0 && (linebuf[n-1] == '\n' || linebuf[n-1] == '\r')) linebuf[--n] = '\0';
            if(linebuf[0] == '#')
            {
                if(!strncmp(linebuf, "#tab ", 5))
                {
                    tab = -1;
                    loopi(RPG_CHAT_NTABS) if(!strcmp(linebuf+5, rpg_chatnames[i])) { tab = i; break; }
                }
                continue;
            }
            if(tab < 0 || !linebuf[0]) continue;
            vector<rpg_chatline> &b = rpg_chatbuf[tab];
            rpg_chatline cl; copystring(cl.text, linebuf);
            cl.millis = -1; // stamped on first draw (see drawrpgchat)
            cl.stamp[0] = '\0';
            b.add(cl);
            while(b.length() > RPG_CHAT_CAP) b.remove(0);
        }
        delete f;
        loopi(RPG_CHAT_NTABS)
        {
            vector<rpg_chatline> &b = rpg_chatbuf[i];
            if(b.empty()) continue;
            rpg_chatline cl; copystring(cl.text, RPG_CHAT_HISTSEP);
            cl.millis = -1;
            cl.stamp[0] = '\0';
            b.add(cl);
            while(b.length() > RPG_CHAT_CAP) b.remove(0);
        }
    }

    // WoW chat Phase 1 (Nov 14): mouse-wheel scrolling for the chat box.
    // Called from delta_game_0 (rpg.cfg) before the stock zoom/weapon
    // cycle. Returns 1 and scrolls the active tab when the cursor is over
    // the chat box, else 0 (the wheel falls through). dir +1 = wheel up
    // (older lines), -1 = wheel down (newer lines, toward the bottom).
    // The box rect is recorded each frame by drawrpgchat. Plain function,
    // not inline in the ICOMMAND: the macro parser splits on bare commas,
    // so multi-argument bodies live here instead (same as rpg_doclick).
    static bool rpg_chatwheel_impl(int dir)
    {
        if(!chatboxactive()) return false;
        int w = 0, h = 0;
        if(screen) SDL_GetWindowSize(screen, &w, &h);
        if(!w || !h) return false;
        float cx = 0, cy = 0;
        rpg::cursorget(cx, cy); rpg::cursorclamp(cx, cy, w, h);
        float vscale = hudvirtualheight(h)/h;
        float vx = cx*vscale, vy = cy*vscale;
        if(vx < rpg_chatboxrect[0] || vx >= rpg_chatboxrect[2] ||
           vy < rpg_chatboxrect[1] || vy >= rpg_chatboxrect[3]) return false;
        int tab = rpg_chattab;
        int totalrows = rpg_chatvisrows[tab] > 0 ? rpg_chatvisrows[tab] : (int)rpg_chatbuf[tab].length();
        int maxscroll = max(0, totalrows - RPG_CHAT_VISIBLE);
        rpg_chatscroll[tab] += (dir > 0) ? 1 : -1;
        if(rpg_chatscroll[tab] < 0) rpg_chatscroll[tab] = 0;
        if(rpg_chatscroll[tab] > maxscroll) rpg_chatscroll[tab] = maxscroll;
        return true;
    }
    ICOMMAND(rpg_chatwheel, "i", (int *dir), intret(rpg_chatwheel_impl(*dir) ? 1 : 0));

    // TEST-ONLY accessors (harness): the current tab and the tab hit-rect
    // recorded by the last drawrpgchat, for the rpgtesttabclick proof.
    int rpg_chattabval() { return rpg_chattab; }
    bool rpg_chattabrect(int i, float *r)
    {
        if(i < 0 || i >= RPG_CHAT_NTABS || !r) return false;
        r[0] = rpg_chattabs[i][0]; r[1] = rpg_chattabs[i][1];
        r[2] = rpg_chattabs[i][2]; r[3] = rpg_chattabs[i][3];
        return true;
    }

    // v0.1.9: server status lines that belong in the chat System tab rather
    // than the main on-screen feed. Specific known messages only - never
    // blanket CON_INFO (engine spam stays in the feed). Shared with
    // game::rpg_ownline (client.cpp) so the tap and the feed filter agree.
    bool rpg_serverline(const char *line)
    {
        if(!line) return false;
        static const char *prefixes[] = {
            "Server requests map integrity check.",
            "Server requests our items.",
            "All clients loaded the map",
            "Some clients were too slow", // same sendservmsg site as above
            "game is resumed",  // N_PAUSEGAME broadcast (client.cpp)
            "game is paused",
        };
        loopi(sizeof(prefixes)/sizeof(prefixes[0]))
        {
            size_t n = strlen(prefixes[i]);
            if(!strncmp(line, prefixes[i], n)) return true;
        }
        // N_PAUSEGAME with a named actor: "<name> resumed the game" -
        // colorname() prefixes color codes, so match the stable tail.
        if(strstr(line, "resumed the game")) return true;
        if(strstr(line, "paused the game")) return true;
        return false;
    }

    void drawrpgchat(fpsent *d, int w, int h)
    {
        rpg_chatload(); // once; no-op unless rpg_chathistory opted in
        if(!chatboxactive()) return;
        if(d->state == CS_DEAD || d->state == CS_SPECTATOR) return;
        // v0.1.9: chat text uses the "digital" face. data/fonts/default.png
        // turned out to be a BLACKLETTER font, not the stock readable face -
        // that was the gothic World/Clan/System tab labels (and chat body).
        // digital.png is the clean readable sans. Scoped to the chat box only -
        // the HUD strip keeps the GUI font.
        pushfont();
        setfont("oswald"); // v0.1.24: digital has the full charset; digit_white is digits-only and made chat text invisible in v0.1.23
        float X = w*hudvirtualheight(h)/h;   // virtual width (hudV = virtual height)
        // strip right edge, same geometry as drawrpghud (sw=1500 centered)
        float stripr = (X + 1500.0f)/2;
        float bw = min(851.84f, X - stripr - 48.0f); // Dec 29 (Ed): chat panel 10% larger overall (774.4*1.10)
        if(bw < 425.92f) bw = 425.92f; // 387.2*1.10
        if(bw > X - 48.0f) bw = max(X - 48.0f, 1.0f); // extreme narrow/custom-scale: box (and its tabs) stays on screen, tabs shrink to fit
        // WoW chat Phase 3 (Nov 25): dock anchor. Bottom-right is the v1
        // position; bottom-left mirrors it (the strip is centered, so the
        // free width is the same on both sides). rpg_chatdock persists.
        float bx0, bx1;
        if(rpg_chatdock == 1) { bx0 = 24.0f; bx1 = bx0 + bw; }
        else { bx1 = X - 36.0f; bx0 = bx1 - bw; } // Fortress Scout: tab strip clipped at right edge; inset box
        float tabh = 58.443f, lineh = 38.115f, pad = 15.246f; // each *1.10 (Dec 29)
        int nlines = RPG_CHAT_VISIBLE;
        // framed in-panel input field (MMO layout): the panel grows by the
        // field's height while a chat input is open, history above it.
        bool inputopen = consoleinputisbox();
        float fieldh = inputopen ? 71.148f : 0.0f; // 64.68*1.10
        float bh = tabh + pad + nlines*lineh + pad + fieldh;
        float by1 = hudvirtualheight(h) - 24.0f, by0 = by1 - bh;
        float msgby1 = by1 - fieldh; // message area bottom (above the field)
        // WoW chat Phase 1 (Nov 14): record the box rect (virtual coords)
        // for wheel hover detection (rpg_chatwheel).
        rpg_chatboxrect[0] = bx0; rpg_chatboxrect[1] = by0;
        rpg_chatboxrect[2] = bx1; rpg_chatboxrect[3] = by1;

        // black transparent plate behind the chat area (readability backing
        // over the 3D scene). v0.1.8: drawn via rpg_solidquad (texture-backed
        // quad) instead of the bare-quad rpg_fillrect - the plate was not
        // visibly rendering for Ed. Kept the thin steel border.
        rpg_plate(bx0, by0, bw, bh, 0.72f);

        // tab bar: clickable with the free cursor (routed in rpg_doclick).
        // All five tabs (World/Clan/Party/Whisper/System) share ONE
        // font height, and each slot is as wide as its measured label
        // (+16 padding) instead of an equal fifth of the box: equal
        // slots forced "Whisper" (117 virtual at the full 30.03
        // height) and "System" (106) to shrink alone to half height
        // inside an 80-wide slot at 1024x768 (box 402 virtual), while
        // World/Clan/Party stayed full size. Proportional slots tile
        // the box exactly at any width; when the natural total (523
        // plain, more with unread "(n)" suffixes) exceeds the box,
        // every label shrinks by the same factor (402/523 = 0.77 at
        // 1024x768, font 23.1 virtual = 9.9 screen px) and nothing
        // clips or overlaps. Grey "|" separators (UI standards) sit
        // on the slot boundaries, inside the 16-wide label gap.
        string tablbl[RPG_CHAT_NTABS];
        float tabnat[RPG_CHAT_NTABS], tabtotal = 0.0f;
        {
            float save = gtextscale;
            float baseh = (curfont && curfont->scale > 0) ? float(curfont->scale) : 59.0f;
            settextscale(33.033f/baseh);
            loopi(RPG_CHAT_NTABS)
            {
                if(rpg_chatunread[i] > 0 && i != rpg_chattab)
                    formatstring(tablbl[i])("%s (%d)", rpg_chatnames[i], rpg_chatunread[i]);
                else copystring(tablbl[i], rpg_chatnames[i]);
                tabnat[i] = text_widthf(tablbl[i]) + 16.0f;
                tabtotal += tabnat[i];
            }
            settextscale(save);
        }
        float tabfont = 33.033f * (tabtotal > bw ? (bw-16.0f)/tabtotal : 1.0f); // 16u guard so last tab unread suffix stays inside box
        float tx = bx0;
        loopi(RPG_CHAT_NTABS)
        {
            float tabw = (i == RPG_CHAT_NTABS-1) ? bx1 - tx : bw*tabnat[i]/tabtotal;
            float tx0 = tx; tx += tabw;
            rpg_chattabs[i][0] = tx0; rpg_chattabs[i][1] = by0;
            rpg_chattabs[i][2] = tx0 + tabw; rpg_chattabs[i][3] = by0 + tabh;
            float cr = rpg_chancol[i][0], cg = rpg_chancol[i][1], cb = rpg_chancol[i][2];
            if(i == rpg_chattab)
            {
                // v0.1.8: solidquad so the active-tab wash always rasterizes
                rpg_solidquad(tx0+2, by0+2, tabw-4, tabh-2, 0.12f, 0.13f, 0.18f, 0.9f);
                rpg_fillrect(tx0+8, by0+tabh-5, tabw-16, 3, cr, cg, cb, 1.0f);
            }
            else if(rpg_chatunread[i] > 0 && (lastmillis/500)%2 == 0) { /* flash channel color */ }
            else { cr = cg = cb = 0.55f; }
            if(i > 0) rpg_chattextc("|", tx0, by0 + tabh/2, tabfont, 0.55f, 0.55f, 0.55f);
            rpg_chattextc(tablbl[i], tx0 + tabw/2, by0 + tabh/2, tabfont, cr, cg, cb, tabw-8.0f);
        }

        rpg_chatunread[rpg_chattab] = 0; // active tab is read by definition
        // messages, bottom-aligned above the input field. Chat Phase B:
        // logical lines word-wrap into visual rows (rpg_chatwrap) and
        // the visible window + scroll offset count ROWS, so a long
        // line shows in full over 2+ rows instead of truncating.
        vector<rpg_chatline> &b = rpg_chatbuf[rpg_chattab];
        vector<rpg_chatrow> rows;
        int maxchars = int((bw - 2*pad)/(lineh*0.9f*0.5f)) - 2;
        loopv(b)
        {
            rpg_chatline &cl = b[i];
            // WoW chat Phase 2 (Nov 23): replayed history is stamped on
            // first draw, so its fade clock starts when the player sees it.
            if(cl.millis < 0) cl.millis = lastmillis;
            // Inline [HH:MM] prefix when the toggle is on; it counts
            // against the wrap width like the rest of the line.
            string disp;
            if(rpg_chattimestamps && cl.stamp[0]) formatstring(disp)("%s %s", cl.stamp, cl.text);
            else copystring(disp, cl.text);
            rpg_chatwrap(disp, maxchars, cl.millis, rows);
        }
        rpg_chatvisrows[rpg_chattab] = rows.length();
        int maxscroll = max(0, rows.length() - nlines);
        if(rpg_chatscroll[rpg_chattab] > maxscroll) rpg_chatscroll[rpg_chattab] = maxscroll;
        if(rpg_chatscroll[rpg_chattab] < 0) rpg_chatscroll[rpg_chattab] = 0;
        int end = rows.length() - rpg_chatscroll[rpg_chattab];
        int shown = min(nlines, end);
        loopi(shown)
        {
            rpg_chatrow &r = rows[end-shown+i];
            float alpha = rpg_chatfadealpha(r.millis);
            if(alpha <= 0.0f) continue; // fully faded: slot stays blank
            float ly = msgby1 - pad - (shown-i)*lineh;
            // rows carry their own \f color codes; default tint covers plain lines
            rpg_chattextf(r.text, int(bx0+pad), int(ly), lineh*0.9f, alpha);
        }

        // framed in-panel input field (user design, Oct 19): a real text-entry
        // box at the bottom of the panel - message history above, input below.
        // Typed text + caret render inside the field while typing.
        if(inputopen)
        {
            float fx0 = bx0 + 8, fx1 = bx1 - 8, fy1 = by1 - 8, fy0 = fy1 - 48.4f;
            // field fill + steel frame (v0.1.8: solidquad fill, same as panel)
            rpg_plate(fx0, fy0, fx1-fx0, fy1-fy0, 0.88f);
            // prompt + buffer + caret, same idiom as the stock rendercommand
            const char *liveprompt = rpg_chatpromptlive(); // reflects Tab/tab-click switches while typing
            defformatstring(is)("%s %s", liveprompt, consoleinputbuf());
            int cpos = consoleinputpos();
            int cursor = cpos >= 0 ? cpos + 1 + (int)strlen(liveprompt) : (int)strlen(is);
            float pxh = 33.033f;
            float save = gtextscale;
            float baseh = (curfont && curfont->scale > 0) ? float(curfont->scale) : 59.0f;
            settextscale(pxh/baseh);
            int tw, th; text_bounds(is, tw, th);
            draw_text(is, int(fx0+8), int(fy0 + (fy1-fy0-th)/2), 255, 255, 255, 255, cursor);
            settextscale(save);
        }
        popfont(); // restore the GUI font saved at the top of drawrpgchat
    }

    // RPG: free world cursor (mouse & targeting v1). Drawn from the kit cursor
    // set: default pointer, glove over loot, hostile marker over monsters.
    // Hidden while a 2D menu is open (menus own the mouse then) and off RPG maps.
    void drawrpgcursor(int w, int h)
    {
        if(!rpg::mapactive(getclientmap())) return;
        if(editmode) return; // stock editor owns the pointer while editing (Oct 20 camera carve-out)
        if(g3d_gui2dopen()) return;
        extern bool rpg_rmbsteering(); // client.cpp: hide the cursor while right-drag steering
        if(rpg_rmbsteering()) return;
        float cx, cy; rpg::cursorget(cx, cy); rpg::cursorclamp(cx, cy, w, h);
        float vscale = hudvirtualheight(h)/h;
        float sz = 64.0f*vscale;
        // hotspot: the arrow tip sits at the cell CENTER (32,32) in the 64px art
        // (measured on default/attack/glove textures); the old (8,8) value was the
        // stock-cursor convention and drew the visual tip ~24 cell-px down-right
        // of the real pick point (same defect as the menu cursor in rendergl.cpp).
        float vx = cx*vscale - 32.0f*vscale, vy = cy*vscale - 32.0f*vscale;
        const char *tex = "packages/ui/rpg/cursors/cursor_default.png";
        int hov = rpg::hoverstate();
        if(hov == rpg::RPG_HOVER_HOSTILE) tex = "packages/ui/rpg/cursors/cursor_attack.png";
        else if(hov == rpg::RPG_HOVER_LOOT) tex = "packages/ui/rpg/cursors/cursor_glove.png";
        // CLEANUP item 4: quest-giver hovers - "?" when the NPC has a quest
        // for you, "!" when you can turn one in. (cursor_quest.png /
        // cursor_turnin.png are new art made for this pass.)
        else if(hov == rpg::RPG_HOVER_QUEST) tex = "packages/ui/rpg/cursors/cursor_quest.png";
        else if(hov == rpg::RPG_HOVER_TURNIN) tex = "packages/ui/rpg/cursors/cursor_turnin.png";
        glBindTexture(GL_TEXTURE_2D, rpg_loadtex(tex)->id);
        rpg_drawtexuv(vx, vy, sz, sz, 0, 0, 1, 1);
    }

    // RPG: kit target frame for the selected monster (name + live HP).
    // HP is read from the client-side dynent state (display only; all damage
    // is server-authoritative as before).
    // Selected-target display (user design, Oct 19): SIMPLE. The target's
    // NAME on one clean line, a HEALTH BAR directly under it. The cramped
    // kit frame and the overlapping numeric HP text are gone. Compact,
    // top center, RPG maps only. Same name+bar treatment for any target
    // HUD notice (Nov 3, Ed: Insufficient Funds + craft failures need a
    // visible signal, not just a System-tab/in-window line): big red text
    // centered under the target area, fading out over 3 seconds. Set by
    // rpg_shownotice (N_RPG_NOTICE handler + craft-failure results in
    // client.cpp). Drawn from the HUD pass, so it shows while shop/craft
    // windows are open; y 192 sits above the centered shop window.
    // Toast stack (Dec 29, Ed: clan/group invite toasts must be
    // seen): up to 3 notices stacked under the target area, each on
    // a dark plate so yellow/red text reads over grass, sky and
    // buildings. The old single slot faded linearly from the first
    // frame over 3s (half-gone at 1.5s) and a second toast silently
    // replaced the first -- an invite toast behind a purchase line
    // was simply never seen. Now each toast holds full strength,
    // fades only in its last 700ms of 5s, and pushes older ones up
    // the stack instead of overwriting them. Identical repeats
    // refresh their slot instead of stacking duplicates.
    struct rpg_notice { string text; int time; bool ok; };
    static rpg_notice rpg_notices[3];
    static int rpg_nnotices = 0;
    void rpg_shownotice(const char *str)
    {
        if(!str || !str[0]) return;
        // Server success lines carry the \f2 (yellow) chat code;
        // strip it for the HUD and draw yellow instead of red.
        bool ok = str[0] == '\f' && str[1] == '2';
        const char *text = ok ? str + 2 : str;
        loopi(rpg_nnotices) if(!strcmp(rpg_notices[i].text, text))
        {
            rpg_notices[i].time = lastmillis;
            rpg_notices[i].ok = ok;
            return;
        }
        if(rpg_nnotices >= 3)
        {
            loopi(2) rpg_notices[i] = rpg_notices[i+1];
            rpg_nnotices = 2;
        }
        copystring(rpg_notices[rpg_nnotices].text, text, sizeof(rpg_notices[0].text));
        rpg_notices[rpg_nnotices].time = lastmillis;
        rpg_notices[rpg_nnotices].ok = ok;
        rpg_nnotices++;
    }
    // TEST-ONLY: stack sample toasts for the proof fixture.
    ICOMMAND(rpgtestnotice, "", (),
    {
        rpg_shownotice("\f2Abby invites you to a group.");
        rpg_shownotice("\f2Abby invites you to clan Broken Shield [BRKN].");
    });
    void drawrpgnotice(int w, int h)
    {
        // expire old toasts (5s life)
        for(int i = 0; i < rpg_nnotices; )
        {
            if(lastmillis - rpg_notices[i].time >= 5000)
            {
                for(int k = i; k < rpg_nnotices - 1; k++) rpg_notices[k] = rpg_notices[k+1];
                rpg_nnotices--;
            }
            else i++;
        }
        if(!rpg_nnotices) return;
        float X = w*hudvirtualheight(h)/h;
        float pxh = 52.0f; // large within reason: bigger than the 40 target name
        pushfont(); setfont("oswald"); // digital has the full charset; digit_white is digits-only
        float save = gtextscale;
        float baseh = (curfont && curfont->scale > 0) ? float(curfont->scale) : 59.0f;
        // Dec 28: in a battleground the mode banner + point chips +
        // capture bar occupy y10..226 and the target frame moves to
        // y250..298 (drawrpgtarget), so the notice centre drops to 340
        // instead of sitting over the Farm chip plate at 192.
        float ny = ((m_ctf || m_koth || m_tff) && !intermission) ? 340.0f : 192.0f;
        loopi(rpg_nnotices)
        {
            rpg_notice &nt = rpg_notices[i];
            int elapsed = lastmillis - nt.time;
            if(elapsed < 0) elapsed = 0;
            // hold full strength, fade only the last 700ms
            int alpha = elapsed > 4300 ? int(255*(5000 - elapsed)/700.0f) : 255;
            if(alpha < 0) alpha = 0;
            if(alpha > 255) alpha = 255;
            settextscale(pxh/baseh);
            float wpx = text_widthf(nt.text);
            // Social toasts run longer than purchase lines; shrink to
            // fit the screen instead of bleeding off both edges.
            float effpxh = pxh;
            if(wpx > X - 120) { effpxh = pxh*(X - 120)/wpx; settextscale(effpxh/baseh); wpx = text_widthf(nt.text); }
            float cy = ny + i*68.0f;
            // dark plate behind the text: contrast over any backdrop
            rpg_plate(X/2 - wpx/2 - 28, cy - effpxh/2 - 12, wpx + 56, effpxh + 24, 0.85f*alpha/255.0f);
            draw_text(nt.text, int(X/2 - wpx/2), int(cy - effpxh/2), 255, nt.ok ? 220 : 64, nt.ok ? 0 : 48, alpha, TEXT_SHADOW, -1, -1);
        }
        settextscale(save);
        popfont();
    }

    // type; the bar color follows the target (hostile red, NPC gold,
    // player green).
    void drawrpgtarget(int w, int h)
    {
        loopi(4) rpg_targeticon_rect[i] = -1;
        rpg_targeticon_name[0] = '\0';
        { extern int rpg_testforce;
          if(rpg_testforce && rpg_testtarget_name[0])
          {
              float X = w*hudvirtualheight(h)/h, cx = X/2;
              float bw = 420.0f, bh = 20.0f, bx = cx - bw/2, by = 104.0f;
              rpg_solidquad(bx - 2, by - 2, bw + 4, bh + 4, 0.0f, 0.0f, 0.0f, 0.75f);
              rpg_solidquad(bx, by, bw, bh, 0.10f, 0.08f, 0.08f, 0.85f);
              rpg_solidquad(bx, by, bw*0.8f, bh, 0.35f, 0.90f, 0.40f, 1.0f);
              rpg_hudtextshadow(rpg_testtarget_name, cx, 76, 40.0f);
              float isz = 144, ix = bx + bw + 24, iy = 24;
              rpg_solidquad(ix - 2, iy - 2, isz + 4, isz + 4, 0.45f, 0.38f, 0.22f, 0.95f);
              rpg_solidquad(ix, iy, isz, isz, 0.05f, 0.05f, 0.08f, 0.92f);
              glBindTexture(GL_TEXTURE_2D, rpg_loadtex("packages/ui/rpg/hud/icon_radar_social.png")->id);
              rpg_drawtexuv(ix + 8, iy + 8, isz - 16, isz - 16, 0.18f, 0.18f, 0.82f, 0.82f);
              rpg_targeticon_rect[0] = ix; rpg_targeticon_rect[1] = iy;
              rpg_targeticon_rect[2] = ix + isz; rpg_targeticon_rect[3] = iy + isz;
              copystring(rpg_targeticon_name, rpg_testtarget_name);
              return;
          } }
        if(!rpg::mapactive(getclientmap())) return;
        float X = w*hudvirtualheight(h)/h;
        float cx = X/2;
        // Mining prompt (Dec 29): same nearest-NPC-vs-vein decision
        // as the F key (rpg_gather_nearestboth), drawn above the HUD
        // strip (strip top = virtual height - 252) so it never fights
        // the target frame or the notice toasts at the top. While the
        // local swing runs it becomes the channel readout: vein name,
        // progress bar, and the Mining level/xp line under it (the
        // minimal skill readout; level-ups also toast via N_RPG_SKILL).
        bool mineprompt = false;
        if(player1 && player1->state == CS_ALIVE && !rpg::bgmap(getclientmap()))
        {
            int npcidx, nodeidx; float npcdist, nodedist;
            rpg_gather_nearestboth(npcidx, npcdist, nodeidx, nodedist);
            int startms, durationms, miningnode;
            bool mining = rpg_gather_mining(player1->clientnum, startms, durationms, miningnode);
            if(mining && miningnode >= 0) nodeidx = miningnode;
            if(nodeidx >= 0 && (mining || npcidx < 0 || nodedist < npcdist))
            {
                mineprompt = true;
                float vh = hudvirtualheight(h);
                defformatstring(prompt)(mining ? "Mining %s... (F to stop)" : "Press F to mine %s", rpg_gather_nodename(nodeidx));
                rpg_plate(cx - 300, vh - 362, 600, 96, 0.78f);
                rpg_hudtextshadow(prompt, cx, vh - 330, 34.0f);
                if(mining && durationms > 0)
                {
                    float frac = clamp(float(lastmillis - startms)/float(durationms), 0.0f, 1.0f);
                    rpg_solidquad(cx - 210, vh - 304, 420, 14, 0.0f, 0.0f, 0.0f, 0.75f);
                    if(frac > 0) rpg_solidquad(cx - 210, vh - 304, 420*frac, 14, 0.85f, 0.55f, 0.20f, 1.0f); // copper
                }
                int skillxp, skilllevel;
                if(rpg_gather_skillget(0, skillxp, skilllevel))
                {
                    defformatstring(skilline)("Mining level %d - %d XP", skilllevel, skillxp);
                    rpg_hudtextshadow(skilline, cx, vh - 278, 24.0f);
                }
            }
        }
        // NPC selection (quest chain v1): name + full gold bar + talk hint.
        // NPCs are static data, not entities, so there is no clientnum to resolve.
        int npci = rpg::selectednpc();
        if(npci >= 0)
        {
            const rpg::npcdef *nd = rpg::npcat(npci);
            if(!nd) { rpg::selectnpc(-1); return; }
            // Stale target bar (Dec 29 proof): dialogue auto-selects
            // its NPC and the selection never cleared, so Faelar's bar
            // stayed up across the map. Beyond the 60u tab/select
            // range the selection is stale: clear it, draw nothing.
            {
                float nx = nd->x, ny = nd->y, nz = nd->z, nyaw = nd->yaw; bool nmoving = false;
                rpg::npcpos(npci, nx, ny, nz, nyaw, nmoving);
                float dx = player1 ? player1->o.x - nx : 0.0f;
                float dy = player1 ? player1->o.y - ny : 0.0f;
                if(dx*dx + dy*dy > 60.0f*60.0f) { rpg::selectnpc(-1); return; }
            }
            float bw = 420.0f, bh = 20.0f, bx = cx - bw/2, by = 104.0f;
            rpg_plate(cx - 260, by - 60, 520, bh + 74, 0.78f);
            rpg_solidquad(bx - 2, by - 2, bw + 4, bh + 4, 0.0f, 0.0f, 0.0f, 0.75f);
            rpg_solidquad(bx, by, bw, bh, 0.10f, 0.08f, 0.08f, 0.85f);
            rpg_solidquad(bx, by, bw, bh, 0.95f, 0.75f, 0.25f, 1.0f); // NPC gold, full
            rpg_hudtextshadow(nd->name, cx, 76, 40.0f);
            // v0.1.25: prompt is distance-aware (same 16u horizontal range
            // as the server talk check) so it never promises F-talk that
            // will fail with a System-tab-only message.
            float hdist = player1 ? vec(player1->o.x, player1->o.y, 0.0f).dist(vec(nd->x, nd->y, 0.0f)) : 0.0f;
            // Suppressed while the mine prompt owns F (vein nearer
            // than this NPC): two prompts, one key, is a lie.
            if(!mineprompt) rpg_hudtextshadow(hdist <= 36.0f ? "Press F to talk" : "Move closer to talk", cx, 148, 26.0f);
            return;
        }
        int cn = rpg::selectedtarget();
        if(cn < 0) return;
        fpsent *d = NULL;
        loopv(clients)
        {
            fpsent *t = clients[i];
            if(t && t->clientnum == cn) { d = t; break; }
        }
        if(!d || d->state == CS_DEAD) return;
        // Dec 28: in a battleground the banner band (y10..138, CTF
        // y10..178) plus point chips/capture bar (to y226) own the top
        // centre; the world target frame at name y76 / bar y104 drew
        // over the banner timer. Drop it below the banner stack.
        bool bgbanner = (m_ctf || m_koth || m_tff) && !intermission;
        float bw = 420.0f, bh = 20.0f, bx = cx - bw/2, by = bgbanner ? 278.0f : 104.0f;
        float hpf = d->maxhealth > 0 ? clamp(float(d->health)/float(d->maxhealth), 0.0f, 1.0f) : 0;
        float fr = 0.85f, fg = 0.12f, fb = 0.10f; // hostile red
        if(d->ai.type != ai::AI_TYPE_MONSTER)
        {
            fr = 0.95f; fg = 0.75f; fb = 0.25f;   // NPC gold
            if(d->ai.type == ai::AI_TYPE_NONE) { fr = 0.35f; fg = 0.90f; fb = 0.40f; } // player green
        }
        rpg_plate(cx - 260, by - 60, 520, bh + 74, 0.78f);
        rpg_solidquad(bx - 2, by - 2, bw + 4, bh + 4, 0.0f, 0.0f, 0.0f, 0.75f);
        rpg_solidquad(bx, by, bw, bh, 0.10f, 0.08f, 0.08f, 0.85f);
        if(hpf > 0) rpg_solidquad(bx, by, bw*hpf, bh, fr, fg, fb, 1.0f);
        rpg_hudtextshadow(d->name, cx, bgbanner ? 250 : 76, 40.0f);
        // Player target: group icon beside the frame; click opens
        // Whisper / Group Invite (or Kick) / Clan Invite.
        if(d->ai.type == ai::AI_TYPE_NONE && d != player1)
        {
            float isz = 144, ix = bx + bw + 24, iy = bgbanner ? 238 : 24;
            rpg_solidquad(ix - 2, iy - 2, isz + 4, isz + 4, 0.45f, 0.38f, 0.22f, 0.95f);
            rpg_solidquad(ix, iy, isz, isz, 0.05f, 0.05f, 0.08f, 0.92f);
            glBindTexture(GL_TEXTURE_2D, rpg_loadtex("packages/ui/rpg/hud/icon_radar_social.png")->id);
            rpg_drawtexuv(ix + 8, iy + 8, isz - 16, isz - 16, 0.18f, 0.18f, 0.82f, 0.82f);
            rpg_targeticon_rect[0] = ix; rpg_targeticon_rect[1] = iy;
            rpg_targeticon_rect[2] = ix + isz; rpg_targeticon_rect[3] = iy + isz;
            copystring(rpg_targeticon_name, d->name);
        }
    }

    // Quest tracker (quest chain v1): current quest name + objective progress,
    // tucked under the radar in the upper right. Only while a quest is ACTIVE.
    // v0.1.9: readable digital face (Ed: the Cinzel GUI font is unreadable at
    // tracker sizes) + a transparent black plate behind the two text lines,
    // sized from the text extents (same idiom as the chat box plate).
    // Ed's frame art (Nov 1 redesign): shared minimap-cluster geometry.
    // The frame texture is his own 1254x1254 design (converted to RGBA,
    // packages/ui/rpg/hud/radar_frame.png) — a ring with a clock box
    // on top, four large button circles below, and two small zoom
    // sockets upper-right. Fractions measured off that art (1254-square):
    //   ring center (0.4952, 0.4856), terrain window ELLIPSE rx 0.3110, ry 0.3046
    //   clock inset center x 0.4992, text at 0.0862, inset height 0.1116 (unchanged)
    //   circles (center frac, dark-diameter frac):
    //     char  lower-left          (0.1499, 0.7658) 0.1435  // edge-fit refit, test-fixes
    //     bag   lower-right         (0.8405, 0.7678) 0.1435  // edge-fit refit, test-fixes
    //     (Nov 3 HUD cleanup: char/bag centers corrected from the shipped
    //     radar_frame.png art itself — dark-disc centroids measured
    //     (195,984)/(1050,984) vs the old (193,991)/(1053,991); the icons
    //     sat ~1.4 screen px low in their painted circles at 1080p.)
    //     (v0.1.42-test-fixes: edge-fit on the ring outer edges supersedes
    //     the dark-disc centroids above; the disc method was biased by ring
    //     shading, which is why the first correction fell short.)
    //     craft bottom-center-right (0.6480, 0.9040) 0.1435  // edge-fit refit, test-fixes
    //     social bottom-center-left (0.3469, 0.8963) 0.1435 (EMPTY)
    //     zoom+ upper-right small   (0.8153, 0.2184) 0.0877  // edge-fit refit, test-fixes
    //     zoom- upper-right small   (0.8655, 0.2921) 0.0877  // edge-fit refit, test-fixes
    //   bottom assembly's outer bottom: 0.9928
    // The composite scale is UNCHANGED (comp = s*0.39/0.2935, the old
    // window radius kept as the scale anchor), so the buff row, quest
    // plate (rim fraction updated to 0.9928), and banner anchors do not
    // move. The map rect stays s x s centered on the ring center. The
    // terrain fan is the window's bounding circle (radius 0.4132*s, see
    // rpg_drawminimap), so it fills the elliptical window edge-to-edge
    // with the ring hiding the excess; markers clamp at 0.78 as before,
    // inside the window on both axes (0.39*s < 0.4048*s short axis).
    // Anchors: composite right edge = old ring-box right edge (X - s/20),
    // composite top = old top margin (s/20), so the cluster never
    // clips off the top of the screen.
    static void rpg_mmgeom(int w, int h, float &s, float &compx, float &compy, float &comp, float &ringcx, float &ringcy, float &mapx, float &mapy)
    {
        float X = w*hudvirtualheight(h)/h;
        s = 427.0f; // int(1800/4*0.95f) since v0.1.31, unchanged
        comp = s*0.39f/0.2935f;
        compx = X - s/20 - comp;
        compy = s/20;
        ringcx = compx + 0.4952f*comp;
        ringcy = compy + 0.4856f*comp;
        mapx = ringcx - s*0.5f;
        mapy = ringcy - s*0.5f;
    }

    // Battlegrounds (v0.1.40): RPG minimap fan rect for CTF blip re-targeting.
    void getrpgminimaprect(int w, int h, float &s, float &x, float &y)
    {
        float compx, compy, comp, ringcx, ringcy;
        rpg_mmgeom(w, h, s, compx, compy, comp, ringcx, ringcy, x, y);
    }

    // Multi-quest tracker (ported from .43): up to 4 tracked quests stacked
    // down the right side, with a collapse button at the top of the box.
    // Hit-rect in virtual coords (hudV-tall space, shared with the rest
    // of the HUD), written by drawrpgquest each frame it draws and
    // cleared (-1) at entry, so a stale rect never eats clicks — same
    // pattern as the hotbar/radar rects. Collapse state is file-static
    // (persists across frames and map changes within the session, like
    // rpg_radarzoomidx); default is EXPANDED. No saved-settings persistence.
    static float rpg_questcollapse_rect[4] = {-1, -1, -1, -1};
    static bool rpg_questcollapsed = false;
    bool rpg_questcollapseclick(float vx, float vy)
    {
        if(!rpg::mapactive(getclientmap())) return false;
        if(rpg_questcollapse_rect[0] >= 0 && vx >= rpg_questcollapse_rect[0] && vx < rpg_questcollapse_rect[2] &&
           vy >= rpg_questcollapse_rect[1] && vy < rpg_questcollapse_rect[3])
        {
            rpg_questcollapsed = !rpg_questcollapsed;
            return true;
        }
        return false;
    }

    void drawrpgquest(int w, int h)
    {
        // Clear the collapse hit-rect FIRST, before any early return, so
        // an off-map / spectator / no-quest frame never leaves a stale
        // rect behind to eat clicks (hotbar pattern).
        loopi(4) rpg_questcollapse_rect[i] = -1;
        if(!rpg::mapactive(getclientmap())) return;
        // Multi-quest tracker: collect up to 4 in-progress quests
        // (lowest-id first, same order as the old single-quest lookup).
        // Show ONLY active ones (1-4 plates, never empty plates); draw
        // nothing when none are active (old behavior).
        int qids[4], sts[4], kills[4], needs[4];
        int nq = rpg::getclientquests(qids, sts, kills, needs, 4);
        if(nq <= 0) return;
        pushfont();
        setfont("oswald"); // v0.1.24: digital has the full charset; digit_white is digits-only and made quest names invisible in v0.1.23
        float X = w*hudvirtualheight(h)/h;
        // Ed's frame art (Oct 28): shared composite geometry from
        // rpg_mmgeom (above). The plates' right edge stays at the
        // composite's right edge (rx+rs = X - s/20, unchanged), and
        // the top drops below the bottom button circles (rim bottom
        // 0.9928 of the composite) plus one 24-unit gap — the old
        // position would sit on top of the circles.
        float s, compx, compy, comp, ringcx, ringcy, mapx, mapy;
        rpg_mmgeom(w, h, s, compx, compy, comp, ringcx, ringcy, mapx, mapy);
        int rs = int(s), rx = int(X - rs - rs/20);
        float ty0 = compy + 0.9928f*comp + 24.0f;
        // v0.1.26 (item 2): measure the REAL drawn widths. The old code
        // estimated width as strlen*0.5*size, but the digital font is
        // proportional — wide glyphs (caps, M, etc.) run wider than
        // 0.5x height, so "The Imps Keep Coming" overflowed the plate's
        // right edge. text_widthf at the same scale rpg_hudtext draws
        // with gives the true width, so the plate always contains the
        // text with 16px padding on each side.
        float baseh = (curfont && curfont->scale > 0) ? float(curfont->scale) : 59.0f;
        float saveScale = gtextscale;
        // Collapse button: a 30x30 header button at the TOP of the
        // tracker box, right edge flush with the plates' right edge
        // (rx+rs). Its top sits exactly where the old single plate's
        // top sat (ty0 - 10), which the Oct 28 geometry already proved
        // clear of the bottom button circles; the plates shift down by
        // button height + gap so the button never overlaps plate text.
        // The button position depends only on the minimap geometry, so
        // it is identical in expanded and collapsed states and the
        // hit-test always matches what is drawn.
        const float btn = 30.0f, btngap = 8.0f;
        float bxl = rx + rs - btn, bxr = rx + rs;
        float byt = ty0 - 10.0f, byb = byt + btn;
        rpg_plate(bxl, byt, btn, btn, 0.78f);
        rpg_chattextc(rpg_questcollapsed ? "+" : "-", bxl + btn/2, byt + btn/2, 26.0f, 1.0f, 1.0f, 1.0f);
        rpg_questcollapse_rect[0] = bxl; rpg_questcollapse_rect[1] = byt;
        rpg_questcollapse_rect[2] = bxr; rpg_questcollapse_rect[3] = byb;
        if(!rpg_questcollapsed)
        {
            // Stacked plates, full row height (no compaction: 4 plates
            // + gaps run ~410 units down the side in hudV-tall space,
            // which Ed explicitly approved). Each plate reuses the old
            // single-plate drawing (fonts, colors, padding, true-width
            // measurement, right-alignment), shifted down per quest.
            const float plateh = 38.0f + 26.0f + 20.0f, plategap = 12.0f;
            loopi(nq)
            {
                const rpg::questdef *qd = rpg::questdefbyid(qids[i]);
                if(!qd || !qd->name[0]) continue;
                float ty = ty0 + btn + btngap + i*(plateh + plategap);
                settextscale(30.0f/baseh); float nmw = text_widthf(qd->name);
                // quest engine v2: the server sends the objective display text
                // (N_RPG_QTEXT); kill quests fall back to kills/need.
                string progbuf;
                char objtext[160];
                const char *prog = NULL;
                if(rpg::getclientquesttext(qids[i], objtext, sizeof(objtext))) prog = objtext;
                else { formatstring(progbuf)("%d/%d", kills[i], needs[i]); prog = progbuf; }
                settextscale(26.0f/baseh); float pgw = text_widthf(prog);
                // plate behind both lines (right-aligned pair ending at rx+rs),
                // sized from the wider line's TRUE extent plus padding
                float platew = max(nmw, pgw);
                rpg_plate(rx + rs - platew - 16.0f, ty - 10.0f, platew + 32.0f, plateh, 0.78f);
                rpg_chattext(qd->name, int(rx + rs - nmw), int(ty), 30.0f, 1.0f, 0.78f, 0.42f);
                rpg_chattext(prog, int(rx + rs - pgw), int(ty + 38.0f), 26.0f, 1.0f, 1.0f, 1.0f);
            }
        }
        settextscale(saveScale);
        popfont();
    }

    void drawhudicons(fpsent *d, int w, int h)
    {
        if(d->state!=CS_DEAD)
        {
            // draw guts (RPG: hidden on RPG maps - the RPG HUD bars replace
            // the FPS readouts there; FPS/battleground modes are untouched)
            if(!rpg::mapactive(getclientmap()))
            {
                int guts = (d==player1)? d->guts: lastguts;
                defformatstring(gutss)("\f1Guts: \f3%d", guts);
                draw_text(gutss, w*hudvirtualheight(h)/h - 420, 1350);

                if (guts != lastguts)
                {
                    lastgutschange = guts-lastguts;
                    lastgutschangemillis = lastmillis;
                }

                if (lastgutschange && lastmillis-lastgutschangemillis<2550)
                {
                    formatstring(gutss)(lastgutschange>0? "\fg+%d": "\fe%d", lastgutschange);
                    draw_text(gutss, w*hudvirtualheight(h)/h - 262, 1300, 255, 255, 255, 255-((lastmillis-lastgutschangemillis)/10));
                }

                lastguts = guts;
            }

            // draw ammo
            if(d->quadmillis) drawicon(HICON_QUAD, 80, 1200);
            if(ammohud && !rpg::mapactive(getclientmap())) drawammohud(d, w, h);
            if(cmode && cmode->getRound() > 0) drawroundicon(w,h);
            if(shopopen())
            {
                defformatstring(shoptext)("SHOP: %ds", (shopend-lastmillis+999)/1000);
                draw_text(shoptext, w*hudvirtualheight(h)/h - 262, 150, 255, 220, 80);
            }
            // RPG: no center crosshair on RPG maps - the free cursor is the pointer there.
            if(!d->isInfected() && !rpg::mapactive(getclientmap())) drawcrosshairhud(d, w, h);

            // --- RPG: Shattered Shield inventory (milestone step 4): the FPS health body is hidden on RPG maps (the RPG bars replace it) ---
            if (!m_insta && !rpg::mapactive(getclientmap()))
            {
                static Texture *h_body_fire = NULL, *h_body = NULL, *h_body_white = NULL;
                if (d->isInfected())
                {
                    h_body_fire = textureload("data/hud/body_fire_inf.png", 0, true, false);
                    h_body = textureload("data/hud/body_inf.png", 0, true, false);
                    h_body_white = textureload("data/hud/body_white_inf.png", 0, true, false);
                }
                else
                {
                    h_body_fire = textureload("data/hud/body_fire.png", 0, true, false);
                    h_body = textureload("data/hud/body.png", 0, true, false);
                    h_body_white = textureload("data/hud/body_white.png", 0, true, false);
                }
                int width = 150*h_body_scale, height = 300*h_body_scale;

                glPushMatrix();
                glScalef(a_scale, a_scale, 1);

                int bx = HICON_X * 2,
                    by = HICON_Y/a_scale - height/a_scale;
                int bt = lastmillis - pmillis;

                // draw fire
                float falpha = d->onfire? (float)(abs(((lastmillis-d->burnmillis)%900)-450)+50)/500: 0.f;
                if (falpha)
                {
                    glBindTexture(GL_TEXTURE_2D, h_body_fire->id);
                    glColor4f(1.f, 1.f, 1.f, falpha);
                    // -20 works for "some reason"
                    drawhudbody(bx, HICON_Y/a_scale - height/a_scale - 20, width, height, 0);
                }

                // draw health
                lasthp += float((d->health>lasthp)? 1: (d->health<lasthp)? -1: 0) * min(curtime/10.f, float(abs(d->health-lasthp)));
                lasthp = min(lasthp, (float)d->maxhealth);
                float b = d->isInfected() ? 1.f : max(lasthp, 0.f) / d->maxhealth, ba = 1;
                if (b <= .4f)
                {
                    ba = ((float)bt-500) / 500 + 0.2;
                    if (ba < 0) ba *= -1;
                    if (bt >= 1000) pmillis = lastmillis;
                }

                glBindTexture(GL_TEXTURE_2D, h_body->id);
                drawhudbody(bx, by, width, height, 0);

                glBindTexture(GL_TEXTURE_2D, h_body_white->id);
                if (!d->isInfected()) glColor4f(1-b, max(b-0.6f, 0.f), 0.0, ba);
                else glColor4f(1.f, 1.f, 1.f, 0.5f);
                drawhudbody(bx, by + (1-b) * height, width, b * height, 1-b);

                // draw armour
                if (d->armour && !d->isInfected())
                {
                    vec col(1, 1, 1);
                    int maxarmour = 0;
                    if (d->armourtype == A_BLUE)
                    {
                        maxarmour = 50;
                        col = vec(0.5f, 0.5f, 1.f);
                    }
                    else if (d->armourtype == A_GREEN)
                    {
                        maxarmour = 100;
                        col = vec(0.5f, 1.f, 0.5f);
                    }
                    else if (d->armourtype == A_YELLOW)
                    {
                        maxarmour = 200;
                        col = vec(1.f, 0.75f, 0.f);
                    }
                    lastap += ((d->armour>lastap)? 1: (d->armour<lastap)? -1: 0) * min(curtime/10.f, float(abs(d->armour-lastap)));
                    lastap = min(lastap, (float)maxarmour);
                    float c = max(lastap, 0.f) / (float)maxarmour, aheight = 188*h_body_scale;
                    #define blend(a) min(c < a ? c*(1.f/a) : 1.f, 1.f)

                    static Texture *h_body_armour = NULL;
                    if (!h_body_armour) h_body_armour = textureload("data/hud/body_armour.png", 0, true, false);
                    glBindTexture(GL_TEXTURE_2D, h_body_armour->id);
                    glColor4f(0.f, 0.f, 0.f, blend(0.5f));
                    drawhudbody(bx, by, width, aheight, 0);
                    glColor4f(1.f, 1.f, 1.f, blend(0.25f));
                    drawhudbody(bx, by+((1.f-c)*aheight), width, c*aheight, 1.f-c);

                    static Texture *h_body_armour_col = NULL;
                    if (!h_body_armour_col) h_body_armour_col = textureload("data/hud/body_armour_col.png", 0, true, false);
                    glBindTexture(GL_TEXTURE_2D, h_body_armour_col->id);
                    glColor4f(col.x, col.y, col.z, blend(0.25f));
                    drawhudbody(bx, by+((1.f-c)*aheight), width, c*aheight, 1.f-c);
                }

                glPopMatrix();

                char tst[20];
                int tw, th;
                if (d->armour > 0)
                    sprintf(tst, "%d/%d", d->health, d->armour);
                else
                    sprintf(tst, "%d", d->health);
                text_bounds(tst, tw, th);
                draw_text(tst, bx + (width*a_scale)/2 - tw/2, by*a_scale + height*a_scale + 6);
            }
            // RPG: the "frags name: class" team list is FPS furniture; hidden on
            // RPG maps only. FPS/battleground modes are untouched.
            if(!rpg::mapactive(getclientmap())) drawhudplayers(d, w, h);
            drawhudevents(d, w, h);
       }
    }

    VARP(minradarscale, 0, 384, 10000);
    VARP(maxradarscale, 1, 1024, 10000);
    FVARP(minimapalpha, 0, 1, 1);

    float calcradarscale()
    {
        //return radarscale<=0 || radarscale>maxradarscale ? maxradarscale : max(radarscale, float(minradarscale));
        return clamp(max(minimapradius.x, minimapradius.y)/3, float(minradarscale), float(maxradarscale));
    }

    // RPG (world/PvE) radar scale: the whole map fits inside the stone ring
    // (user, Oct 19: the zoomed-in view showed only a neighborhood). The
    // ring's interior opening is 0.83 of the rect half-width, so dividing the
    // map half-extent by 0.72 seats the full map inside the opening at ~90%
    // (user, Oct 19: ring size is perfect, but the map image should sit a
    // touch smaller inside it with a small margin rather than bleeding to
    // the rim). Markers (rpg_drawmarker) use this same scale so they
    // plot in the same coordinate space as the terrain - truthful positions.
    // Battleground/stock radar path (drawblip/drawradarfull) untouched.
    float rpg_radarscale()
    {
        // Guard against a zero radius (minimap not generated yet): markers
        // divide by this scale, so it must never be 0.
        return max(max(minimapradius.x, minimapradius.y), 1.0f)/0.72f;
    }

    void drawminimap(fpsent *d, float x, float y, float s)
    {
        vec pos = vec(d->o).sub(minimapcenter).mul(minimapscale).add(0.5f), dir;
        vecfromyawpitch(camera1->yaw, 0, 1, 0, dir);
        float scale = calcradarscale();
        glBegin(GL_TRIANGLE_FAN);
        loopi(16)
        {
            vec tc = vec(dir).rotate_around_z(i/16.0f*2*M_PI);
            glTexCoord2f(pos.x + tc.x*scale*minimapscale.x, pos.y + tc.y*scale*minimapscale.y);
            vec v = vec(0, -1, 0).rotate_around_z(i/16.0f*2*M_PI);
            glVertex2f(x + 0.5f*s*(1.0f + v.x), y + 0.5f*s*(1.0f + v.y));
        }
        glEnd();
    }

    // Nov 1 frame: minimap zoom (tester feedback). Steps; 1.0 is today's
    // view and the farthest-out level — zoom never goes wider. The index
    // is file-static, so zoom persists across frames and map changes and
    // resets only on client restart. No scroll-wheel zoom (buttons only).
    static const float rpg_radarzoomsteps[4] = { 1.0f, 1.5f, 2.0f, 3.0f };
    static int rpg_radarzoomidx = 0;
    static float rpg_radarzoom() { return rpg_radarzoomsteps[rpg_radarzoomidx]; }

    // RPG radar minimap: same fan as drawminimap, but at the full-map
    // rpg_radarscale() so the whole map fits the ring.
    // Nov 1 frame: the terrain window is an ELLIPSE (rx 0.3110, ry 0.3046
    // of the composite), not a circle. The fan stays CIRCULAR at the
    // ellipse's bounding radius (rx = s*0.39*0.3110/0.2935 = 0.4132*s,
    // hence the 0.8264 factors below): the window is contained in that
    // circle, and the frame's opaque ring hides the fan's excess past
    // the short axis (0.4132*s - 0.4048*s = 3.6 virtual units). A truly
    // elliptical fan would stretch terrain ~2% and break the marker
    // agreement below; the bounding circle keeps the texture mapping
    // EXACTLY as before (texture radius / screen radius =
    // 2*rpg_radarscale()/s), so markers plot truthfully at any zoom.
    // Zoom divides the texture radius (magnified terrain) while the fan
    // circle stays fixed to the window; markers multiply dir by the same
    // zoom in rpg_drawmarker. 48 segments for a visibly smooth circle.
    void rpg_drawminimap(fpsent *d, float x, float y, float s)
    {
        vec pos = vec(d->o).sub(minimapcenter).mul(minimapscale).add(0.5f), dir;
        vecfromyawpitch(camera1->yaw, 0, 1, 0, dir);
        float scale = rpg_radarscale()*0.8264f/rpg_radarzoom();
        glBegin(GL_TRIANGLE_FAN);
        loopi(48)
        {
            vec tc = vec(dir).rotate_around_z(i/48.0f*2*M_PI);
            glTexCoord2f(pos.x + tc.x*scale*minimapscale.x, pos.y + tc.y*scale*minimapscale.y);
            vec v = vec(0, -1, 0).rotate_around_z(i/48.0f*2*M_PI);
            glVertex2f(x + 0.5f*s*(1.0f + 0.8264f*v.x), y + 0.5f*s*(1.0f + 0.8264f*v.y));
        }
        glEnd();
    }

    void drawradar(float x, float y, float s)
    {
        glBegin(GL_TRIANGLE_STRIP);
        glTexCoord2f(0.0f, 0.0f); glVertex2f(x,   y);
        glTexCoord2f(1.0f, 0.0f); glVertex2f(x+s, y);
        glTexCoord2f(0.0f, 1.0f); glVertex2f(x,   y+s);
        glTexCoord2f(1.0f, 1.0f); glVertex2f(x+s, y+s);
        glEnd();
    }

    void drawblip(fpsent *d, float x, float y, float s, const vec &pos, bool flagblip, float maxdist)
    {
        float scale = calcradarscale();
        vec dir = d->o;
        dir.sub(pos).div(scale);
        float size = flagblip ? 0.1f : 0.05f,
              xoffset = flagblip ? -2*(3/32.0f)*size : -size,
              yoffset = flagblip ? -2*(1 - 3/32.0f)*size : -size,
              dist = dir.magnitude2(); // battlegrounds: clamp is a parameter (FPS 0.86, RPG fan 0.83)
        if(dist >= maxdist) dir.mul(maxdist/dist);
        dir.rotate_around_z(-camera1->yaw*RAD);
        drawradar(x + s*0.5f*(1.0f + dir.x + xoffset), y + s*0.5f*(1.0f + dir.y + yoffset), size*s);
    }

    bool needscorebar(fpsent *d) { return d->state!=CS_EDITING && !editmode && m_teammode; }

    FVARP(scorebarsize, 0, 1, 1);
    void drawscorebar(fpsent *d, int w, int h)
    {
        if(!scorebarsize || !needscorebar(d)) return;
        
        int numgroups = groupplayers();
        if(numgroups < 2) return;
        
        float screenhalf = (hudvirtualheight(h)*w/h)/2.f, pad = 10, barw = 1536*scorebarsize, barh = 128*scorebarsize, barx = screenhalf-barw/2, bary = pad, blend = 1.f,
            iconw = 88*scorebarsize, icony = bary+(barh-iconw)/2, icongap = 4*scorebarsize, ioverw = 384*scorebarsize, ioverx = screenhalf-ioverw/2,
            wingbgw = 576*scorebarsize, textlogow = 486*scorebarsize, centeroverw = 192*scorebarsize, centeroverx = screenhalf-centeroverw/2,
            textscale = scorebarsize/0.75f;
        const char *teamname[3] = { "survivors", "scavengers", "infected" };

        // scorebar itself
        Texture *t = textureload("data/hud/scorebar.png", 3);
        glBindTexture(GL_TEXTURE_2D, t->id);
        glColor4f(1.f, 1.f, 1.f, blend);
        drawtexture(barx, bary, barw, barh);

        scoregroup *winning = NULL, *runnerup = NULL;
        loopi(numgroups) if(winning == NULL || winning->team == NULL || groups[i]->score > winning->score) winning = groups[i];
        loopi(numgroups) if(groups[i] != winning && (runnerup == NULL || groups[i]->score > runnerup->score)) runnerup = groups[i];
        if(winning && runnerup)
        {
            bool winissurviver = !strcmp(winning->team, TEAM_0);
            int tone = winissurviver ? 0 : 1, ttwo = winissurviver ? 1 : 0;
            if(m_infection)
            {
                tone *= 2;
                ttwo *= 2;
            }

            // team textlogo backdrops
            t = textureload("data/hud/scorebar_wingacc.png", 3);
            glBindTexture(GL_TEXTURE_2D, t->id);
            glColor4f(colorteam[tone][0], colorteam[tone][1], colorteam[tone][2], blend);
            drawtexture(barx, bary, wingbgw, barh);
            glBindTexture(GL_TEXTURE_2D, t->id);
            glColor4f(colorteam[ttwo][0], colorteam[ttwo][1], colorteam[ttwo][2], blend);
            drawtexture(barx+barw, bary, -wingbgw, barh);

            if(d->state!=CS_SPECTATOR)
            {
                bool iswinteam = winissurviver ? !strcmp(d->team, TEAM_0) : !strcmp(d->team, TEAM_1);
                int teamd = iswinteam ? tone : ttwo;
                t = textureload("data/hud/scorebar_curteam.png", 3);
                glBindTexture(GL_TEXTURE_2D, t->id);
                glColor4f(colorteam[teamd][0], colorteam[teamd][1], colorteam[teamd][2], blend);
                drawtexture(barx+(iswinteam ? 0 : barw), bary, (iswinteam ? 1 : -1)*barh, barh);
            }

            // team textlogos
            defformatstring(textlogoone)("data/hud/scorebar_%s.png", teamname[tone]);
            t = textureload(textlogoone, 3);
            glBindTexture(GL_TEXTURE_2D, t->id);
            glColor4f(colorteam[tone][0], colorteam[tone][1], colorteam[tone][2], blend);
            drawtexture(barx, bary, textlogow, barh);
            defformatstring(textlogotwo)("data/hud/scorebar_%s.png", teamname[ttwo]);
            t = textureload(textlogotwo, 3);
            glBindTexture(GL_TEXTURE_2D, t->id);
            glColor4f(colorteam[ttwo][0], colorteam[ttwo][1], colorteam[ttwo][2], blend);
            drawtexture(barx+barw-textlogow, bary, textlogow, barh);

            // team numerical scores will go here
            bool teamwon = winning->score>=10000;
            float lscorex = ioverx, rscorex = ioverx+ioverw, scorescale = 1.5f, scorey = bary+barh*0.5f+barh*0.25f*(0.875f+0.125f*textscale);
            pushfont();
            setfont("oswald_bold");
            settextscale((teamwon ? 0.7 : scorescale)*textscale);
            if(teamwon)
            {
                draw_textx("WIN", lscorex, scorey, colorteam[tone][0]*255.f, colorteam[tone][1]*255.f, colorteam[tone][2]*255.f, 255.f*blend, TEXT_RIGHT_UP);
            }
            else
            {
                draw_textx("%d", lscorex, scorey, colorteam[tone][0]*255.f, colorteam[tone][1]*255.f, colorteam[tone][2]*255.f, 255.f*blend, TEXT_RIGHT_UP, -1, -1, winning->score);
            }
            settextscale(1.f);
            popfont();
            pushfont();
            setfont("oswald_bold");
            settextscale(scorescale*textscale);
            draw_textx("%d", rscorex, scorey, colorteam[ttwo][0]*255.f, colorteam[ttwo][1]*255.f, colorteam[ttwo][2]*255.f, 255.f*blend, TEXT_LEFT_UP, -1, -1, runnerup->score);
            settextscale(1.f);
            popfont();

            // team icons
            defformatstring(teamiconone)("data/hud/team_%s.png", teamname[tone]);
            t = textureload(teamiconone, 3);
            glBindTexture(GL_TEXTURE_2D, t->id);
            glColor4f(colorteam[tone][0], colorteam[tone][1], colorteam[tone][2], blend);
            drawtexture(ioverx+icongap, icony-icongap, iconw, iconw);
            defformatstring(teamicontwo)("data/hud/team_%s.png", teamname[ttwo]);
            t = textureload(teamicontwo, 3);
            glBindTexture(GL_TEXTURE_2D, t->id);
            glColor4f(colorteam[ttwo][0], colorteam[ttwo][1], colorteam[ttwo][2], blend);
            drawtexture(ioverx-icongap+ioverw-iconw, icony-icongap, iconw, iconw);
        }

        // team icons overlay
        t = textureload("data/hud/scorebar_iconover.png", 3);
        glBindTexture(GL_TEXTURE_2D, t->id);
        glColor4f(1.f, 1.f, 1.f, blend);
        drawtexture(ioverx, bary, ioverw, barh);

        // gametype image
        float dispwait = 2000, fadeinmillis = 1000, admillis = 2000+fadeinmillis+dispwait, shiftmillis = 1000, overmillis = 500,
            timeframe = admillis+shiftmillis, timemillis = lastmillis-maptime,
            blendin = (timemillis < fadeinmillis+dispwait ? (timemillis-dispwait)/float(fadeinmillis) : 1.f),
            blendout = timemillis < admillis ? 1.f : (timemillis > admillis+shiftmillis/2.f ? 0.f : 1.f-((timemillis-admillis)/float(shiftmillis/2.f))),
            scale = timemillis > timeframe ? 0.f : (timemillis < admillis ? 1.f : 1.f-((timemillis-admillis)/float(shiftmillis))),
            logow = 192*scorebarsize, logoh = 64*scorebarsize, gamelogoy = bary+((hudvirtualheight(h)/3.f)*scale), gamelogoh = logoh+logoh*scale,
            gamelogox = centeroverx-(logow/2)*scale, gamelogow = logow+logow*scale;

        if(blendout != 0)
        {
            t = textureload("data/hud/gm_back.png", 3);
            glBindTexture(GL_TEXTURE_2D, t->id);
            glColor4f(1.f, 1.f, 1.f, blendin*blendout*blend);
            drawtexture(gamelogox, gamelogoy, gamelogow, gamelogoh);
        }

        defformatstring(gamelogo)("data/hud/gamemode_%s.png", getGameMode(gamemode)->shortName);
        t = textureload(gamelogo, 3);
        glBindTexture(GL_TEXTURE_2D, t->id);
        glColor4f(1.f, 1.f, 1.f, blendin*blend);
        drawtexture(gamelogox, gamelogoy, gamelogow, gamelogoh);

        if(blendout > 0)
        {
            t = textureload("data/hud/gm_over.png", 3);
            glBindTexture(GL_TEXTURE_2D, t->id);
            glColor4f(1.f, 1.f, 1.f, blendin*blendout*blend);
            drawtexture(gamelogox, gamelogoy, gamelogow, gamelogoh);
        }

        // center display & overlay
        if(timemillis > timeframe)
        {
            float centerscale = min((timemillis-timeframe)/float(overmillis), 1.f);
            int secs = max(maplimit-lastmillis, 0)/1000, mins = secs/60;
            secs %= 60;

            pushfont();
            setfont("oswald_bold");
            settextscale(textscale*0.9f);
            draw_textx("%d:%02d", screenhalf, bary+barh/2.f, 255, 255, 255, 255.f*centerscale*blend, TEXT_CENTERED, -1, -1, mins, secs);
            settextscale(1.f);
            popfont();

            t = textureload("data/hud/scorebar_centerover.png", 3);
            glBindTexture(GL_TEXTURE_2D, t->id);
            glColor4f(1.f, 1.f, 1.f, centerscale*blend);
            drawtexture(centeroverx, bary, centeroverw, barh);
        }
    }

    FVARP(radartexalpha, 0, 1, 1);
    void drawradarfull(fpsent *d, int w, int h)
    {
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        int s = 1800/4, x = int(hudvirtualheight(h)*w/h) - s - s/10, y = s/10;
        glColor4f(1, 1, 1, minimapalpha);
        if(minimapalpha >= 1) glDisable(GL_BLEND);
        bindminimap();
        drawminimap(d, x, y, s);
        if(minimapalpha >= 1) glEnable(GL_BLEND);
        float margin = 0.04f, roffset = s*margin, rsize = s + 2*roffset, blend = clamp((lastmillis%5000)/5000.f, 0.f, 1.f), fade = 1.f-blend, rpoffset = rsize*0.5f*(1.f-blend);
        settexture("data/hud/radarping.png", 3);
        glColor4f(1, 1, 1, fade > 0.75f ? 0.75f : fade);
        drawradar(x - roffset + rpoffset, y - roffset + rpoffset, rsize*blend);
        // Shattered Shield frame: the CLASSIC stone-ring art (the
        // pre-Oct-28 radar_frame.png, kept as radar_frame_classic.png).
        // The RPG radar slot now holds Ed's own cluster art, which is
        // drawn over a composite rect there — it must NOT be stretched
        // over this FPS square (its window would not match the FPS fan
        // and its clock box / circles would sit empty). Cosmetic only.
        glBindTexture(GL_TEXTURE_2D, rpg_loadtex("packages/ui/rpg/hud/radar_frame_classic.png")->id);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glColor4f(1, 1, 1, radartexalpha);
        drawradar(x - roffset, y - roffset, rsize);
        loopi(2)
        {
            if(i) settexture("data/hud/compass.png", 3);
            else settexture("data/hud/compass_accent.png");
            glPushMatrix();
            glTranslatef(x - roffset + 0.5f*rsize, y - roffset + 0.5f*rsize, 0);
            glRotatef(camera1->yaw + 180, 0, 0, -1);
            if(i) glColor4f(1, 1, 1, radartexalpha);
            else glColor4f(colorteam[dteamnum(d)][0], colorteam[dteamnum(d)][1], colorteam[dteamnum(d)][2], 1.f);
            // Dial sits inside the new frame's interior opening (0.83 of the
            // frame rect), so it draws slightly smaller than the frame.
            float crsize = rsize*0.89f;
            drawradar(-0.5f*crsize, -0.5f*crsize, crsize);
            glPopMatrix();
        }

        glColor4f(1.f, 1.f, 1.f, 1.f);

        settexture(!strcmp(d->team, TEAM_0) ? "data/hud/blip_blue.png" : "data/hud/blip_red.png");
        loopv(players) if (players[i] != d && isteam(players[i]->team, d->team) && players[i]->state == CS_ALIVE)
        {
            drawblip(d, x, y, s, players[i]->o, false);
        }

        extentity *ent;
        int lastc = 0;
        float rscale = calcradarscale();
        rscale *= rscale;
        loopv(entities::ents)
        {
            ent = entities::ents[i];
            if (!ent->spawned || ent->o.squaredist(d->o) > rscale) continue;

            if (ent->type >= I_HEALTH && ent->type <= I_HEALTH3)
            {
                if (lastc != 1) settexture("data/hud/blip_health.png");
                else lastc = 1;
            }
            else if (ent->type >= I_AMMO && ent->type <= I_AMMO4)
            {
                if (lastc != 2) settexture("data/hud/blip_ammo.png");
                else lastc = 2;
            }
            else if (ent->type == I_GREENARMOUR)
            {
                if (lastc != 3) settexture("data/hud/blip_garmour.png");
                else lastc = 3;
            }
            else if (ent->type == I_YELLOWARMOUR)
            {
                if (lastc != 4) settexture("data/hud/blip_yarmour.png");
                else lastc = 4;
            }
            else if (ent->type == I_MORTAR)
            {
                if (lastc != 5) settexture("data/hud/blip_red.png");
                else lastc = 5;
            }
            else
            {
                if (lastc != 6) settexture("data/hud/blip_quad.png");
                else lastc = 6;
            }

            drawblip(d, x, y, s, ent->o, false);
        }

        if (cmode) cmode->drawblips(d, w, h, x, y, s, rscale);
    }

    // RPG radar (user design, Oct 19): PvE tracker in the upper-right corner on
    // RPG maps only. Same frame geometry as the stock radar, but no compass
    // dials and no FPS pickups/teammates: markers are color-coded by category.
    //   NPCs (quest givers, vendors) ...... gold/yellow
    //   active quest mobs ................. bright orange, larger
    //   mobs in combat with the player .... red (aggro override)
    //   gathering materials/nodes ......... green       (wired, none exist yet)
    // Oct 21 (Ed's call): hostile mobs are NOT all drawn. A mob marker
    // appears only when the mob's type is an objective of a quest in the
    // player's log, or the mob is in combat with the player - quieter map,
    // and never hide something that is attacking you. The FPS radar path is
    // untouched.
    static void rpg_drawmarker(fpsent *d, float x, float y, float s, const vec &pos, float size, float r, float g, float b)
    {
        // Stock blip pattern: textured quad tinted per category. (The neutral
        // grey blip tints cleanly; this matches the engine's HUD blip rendering.)
        // Full-map space (Oct 19): markers share rpg_radarscale() with the
        // terrain fan, so blips plot truthfully over the whole-map minimap.
        float scale = rpg_radarscale();
        vec dir = d->o;
        dir.sub(pos).div(scale);
        dir.mul(rpg_radarzoom()); // Nov 1 zoom: markers magnify with the terrain
        // Marker clamp: edge markers are pulled slightly inward to stay
        // inside the window. 0.78 in dir units is 0.39*s on screen, inside
        // the Nov 1 window's short axis (0.4048*s) at any zoom.
        float dist = dir.magnitude2(), maxdist = 0.78f;
        if(dist >= maxdist) dir.mul(maxdist/dist);
        dir.rotate_around_z(-camera1->yaw*RAD);
        glColor4f(r, g, b, 1.0f);
        drawradar(x + s*0.5f*(1.0f + dir.x) - size/2, y + s*0.5f*(1.0f + dir.y) - size/2, size);
        glColor4f(1, 1, 1, 1.0f);
    }

    // v0.1.25 (item 4): WoW-style radar icons. Hit-rects in virtual coords
    // (hudV-tall space), written by drawrpgradar each frame it draws and
    // cleared (-1) when it does not, so stale rects never eat clicks.
    // rpg_radariconclick is called from rpg_doclick (client.cpp) before the
    // world pick, mirroring the chat-tab click routing.
    static float rpg_radar_char_rect[4] = {-1, -1, -1, -1};
    static float rpg_radar_bag_rect[4] = {-1, -1, -1, -1};
    static float rpg_radar_craft_rect[4] = {-1, -1, -1, -1};
    static float rpg_radar_social_rect[4] = {-1, -1, -1, -1};
    static float rpg_radar_zoomin_rect[4] = {-1, -1, -1, -1};
    static float rpg_radar_zoomout_rect[4] = {-1, -1, -1, -1};
    static float rpg_support_rect[4] = {-1, -1, -1, -1}; // GM support icon (Dec 12)
    bool rpg_radariconclick(float vx, float vy)
    {
        if(!rpg::mapactive(getclientmap())) return false;
        if(rpg_radar_char_rect[0] >= 0 && vx >= rpg_radar_char_rect[0] && vx < rpg_radar_char_rect[2] &&
           vy >= rpg_radar_char_rect[1] && vy < rpg_radar_char_rect[3])
        {
            execute("lua_ui_frame_character"); // same as C key: Lua character sheet (sync rides its open)
            return true;
        }
        if(rpg_radar_bag_rect[0] >= 0 && vx >= rpg_radar_bag_rect[0] && vx < rpg_radar_bag_rect[2] &&
           vy >= rpg_radar_bag_rect[1] && vy < rpg_radar_bag_rect[3])
        {
            execute("rpginventory"); // same as I key: sync + show inventory
            return true;
        }
        if(rpg_radar_craft_rect[0] >= 0 && vx >= rpg_radar_craft_rect[0] && vx < rpg_radar_craft_rect[2] &&
           vy >= rpg_radar_craft_rect[1] && vy < rpg_radar_craft_rect[3])
        {
            execute("rpgcraft"); // v0.1.35: minimap crafting icon, syncs + shows craft window
            return true;
        }
        if(rpg_radar_social_rect[0] >= 0 && vx >= rpg_radar_social_rect[0] && vx < rpg_radar_social_rect[2] &&
           vy >= rpg_radar_social_rect[1] && vy < rpg_radar_social_rect[3])
        {
            execute("lua_ui_frame_social"); // same as O key: Lua social panel (Dec 11), requests its own data
            return true;
        }
        // Nov 1 frame: zoom buttons (glyphs baked into the art's two small
        // upper-right sockets). Same funnel as the cluster icons (left
        // clicks only, menu owns the mouse when open). Clicking at either
        // end of the range still eats the click; the index clamps.
        if(rpg_support_rect[0] >= 0 && vx >= rpg_support_rect[0] && vx < rpg_support_rect[2] &&
           vy >= rpg_support_rect[1] && vy < rpg_support_rect[3])
        {
            execute("rpgsupport"); // support icon: GM ticket window
            return true;
        }
        if(rpg_radar_zoomin_rect[0] >= 0 && vx >= rpg_radar_zoomin_rect[0] && vx < rpg_radar_zoomin_rect[2] &&
           vy >= rpg_radar_zoomin_rect[1] && vy < rpg_radar_zoomin_rect[3])
        {
            if(rpg_radarzoomidx < 3) rpg_radarzoomidx++;
            return true;
        }
        if(rpg_radar_zoomout_rect[0] >= 0 && vx >= rpg_radar_zoomout_rect[0] && vx < rpg_radar_zoomout_rect[2] &&
           vy >= rpg_radar_zoomout_rect[1] && vy < rpg_radar_zoomout_rect[3])
        {
            if(rpg_radarzoomidx > 0) rpg_radarzoomidx--;
            return true;
        }
        return false;
    }

    // TEST-ONLY (harness): recorded radar-button rect for rpgtestradarclick.
    // 0=char, 1=bag, 2=craft, 3=social, 4=zoomin, 5=zoomout. False when the
    // index is bad or the rect was never recorded (drawrpgradar clears it
    // to -1 when the radar is not drawn).
    bool rpg_radarrect(int i, float *r)
    {
        const float *src = NULL;
        switch(i)
        {
            case 0: src = rpg_radar_char_rect; break;
            case 1: src = rpg_radar_bag_rect; break;
            case 2: src = rpg_radar_craft_rect; break;
            case 3: src = rpg_radar_social_rect; break;
            case 4: src = rpg_radar_zoomin_rect; break;
            case 5: src = rpg_radar_zoomout_rect; break;
            case 6: src = rpg_support_rect; break;
            default: return false;
        }
        if(!src || src[0] < 0) return false;
        r[0] = src[0]; r[1] = src[1]; r[2] = src[2]; r[3] = src[3];
        return true;
    }

    // Bundle (Ed, Oct 28, WoW-style buff row): one icon per ACTIVE buff
    // type at the top of the screen, extending LEFT from the minimap's
    // left edge (the cluster leaves the top strip left of the ring free).
    // Icon is the buff's own crafting/item icon (base cell_draught /
    // cell_tonic — buff rows store magnitude, not tier, so the base icon
    // is the correct per-type choice). Timer is whole minutes from the
    // server-clock expiry ("59m"), so it updates exactly once per minute
    // by construction. Icons vanish on expiry (pruned here + server sync)
    // and on logout (server clears buffs on disconnect; the next map
    // load re-syncs empty). Gate is mapactive + alive, NOT showradar:
    // buff status stays visible even if the player hides the minimap.
    void drawrpgbuffrow(fpsent *d, int w, int h)
    {
        if(!rpg::mapactive(getclientmap())) return;
        if(d->state == CS_DEAD || d->state == CS_SPECTATOR) return;
        int attrs[8], exps[8], mags[8];
        int n = rpg::clientbufflist(attrs, exps, mags, 8);
        if(n <= 0) return;
        // Ed's frame art (Oct 28): the row ends one gap left of the
        // COMPOSITE's left edge (rpg_mmgeom), not the old ring box —
        // the art extends past the ring on both sides, and the top
        // box would otherwise collide with the row. Top unchanged
        // (compy = s/20 = composite top).
        float s, compx, compy, comp, ringcx, ringcy, mapx, mapy;
        rpg_mmgeom(w, h, s, compx, compy, comp, ringcx, ringcy, mapx, mapy);
        float x = compx, y = compy;
        float B = 94.0f, igap = 12.0f, marg = 24.0f; // B ~= 40px at 768 (Ed's 32-48px spec)
        float total = n*B + (n-1)*igap;
        float startx = x - marg - total; // right-aligned: row ends one gap left of the ring
        int now = (int)time(NULL);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glColor4f(1, 1, 1, 1.0f);
        loopi(n)
        {
            const char *tex = NULL;
            // v0.1.37 (Ed): plain per-type bottles, NO background — no cell
            // frame, no rarity backdrop. Tier backgrounds stay inventory-only.
            if(attrs[i] == rpg::ATTR_STRENGTH) tex = "packages/ui/rpg/icons/icon_buff_strength.png";
            else if(attrs[i] == rpg::ATTR_VITALITY) tex = "packages/ui/rpg/icons/icon_buff_vitality.png";
            else continue; // no display icon defined for this buff type yet
            float ix = startx + i*(B + igap);
            // v0.1.41 prep (Ed, Oct 31): drop shadow so the clear-glass
            // bottles read against bright backgrounds. rpg_drawtexuv forces
            // white, so the shadow pass goes through drawquad directly:
            // same texture, black, offset down-right, then the real icon
            // on top. No blur (that would need a new asset); the offset
            // silhouette is the shadow. Values: offset (8, 10) virtual
            // units (~3-4px at 768p height), black at 0.65 alpha. The
            // shadow ends 8 units before the next icon (igap 12), so rows
            // never bleed into each other. Solid backing plate stays the
            // fallback if this does not read in game.
            glBindTexture(GL_TEXTURE_2D, rpg_loadtex(tex)->id);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            glColor4f(0, 0, 0, 0.65f);
            drawquad(ix + 8.0f, y + 10.0f, B, B, 0, 0, 1, 1, false, false);
            glColor4f(1, 1, 1, 1.0f);
            glBindTexture(GL_TEXTURE_2D, rpg_loadtex(tex)->id);
            rpg_drawtexuv(ix, y, B, B, 0, 0, 1, 1);
            int mins = (exps[i] - now + 59) / 60; // ceil: 3599s -> 60m, 60s -> 1m
            if(mins < 1) mins = 1;
            defformatstring(tbuf)("%dm", mins);
            rpg_hudtextc(tbuf, ix + B*0.5f, y + B + 16.0f, 22.0f);
        }
        // v0.1.37 (Ed): hover tooltip shows the actual bonus, magnitude first.
        // Hit-test uses the RPG free cursor (screen px -> virtual coords):
        // g3d_cursorpos is dead-center whenever no 2D menu is open, so it
        // cannot drive HUD hover in normal play. Skip while a menu owns the
        // mouse, while editing, or while RMB steering hides the cursor.
        {
            extern bool rpg_rmbsteering();
            if(editmode || g3d_gui2dopen() || rpg_rmbsteering()) return;
            float pcx = 0, pcy = 0; rpg::cursorget(pcx, pcy);
            float vscale = hudvirtualheight(h)/h;
            float vx = pcx*vscale, vy = pcy*vscale;
            int hover = -1;
            loopi(n)
            {
                float ix = startx + i*(B + igap);
                if(vx >= ix && vx < ix + B && vy >= y && vy < y + B) { hover = i; break; }
            }
            if(hover < 0) return;
            const char *aname = rpg::attrname(attrs[hover]);
            if(!aname || !aname[0]) return;
            defformatstring(tstr)("+%d %s", mags[hover], aname);
            float tpxh = 26.0f, tpad = 14.0f;
            float save = gtextscale;
            float baseh = (curfont && curfont->scale > 0) ? float(curfont->scale) : 59.0f;
            settextscale(tpxh/baseh);
            float wpx = text_widthf(tstr);
            settextscale(save);
            float tw = wpx + tpad*2, th = tpxh + tpad*2;
            float X = w*hudvirtualheight(h)/h;
            float tx = startx + hover*(B + igap) + B*0.5f - tw*0.5f;
            if(tx < 10) tx = 10;
            if(tx + tw > X - 10) tx = X - 10 - tw;
            float ty = y + B + 44.0f; // below the timer line, clear of the icon
            // v0.1.37 fix (headless proof): the first pass drew the box with
            // rpg_fillrect, whose immediate-mode quads do not rasterize in
            // this HUD path (same v0.1.8 chat-plate lesson), so no plate or
            // border appeared at all. Texture-backed rpg_solidquad (the chat
            // plate's method) renders, and it resets GL color to white, so
            // the text below draws at full brightness like the timers.
            rpg_solidquad(tx, ty, tw, th, 0.08f, 0.08f, 0.12f, 0.95f);
            rpg_solidquad(tx, ty, tw, 5.0f, 0.65f, 0.65f, 0.75f, 1.0f);
            rpg_solidquad(tx, ty + th - 5.0f, tw, 5.0f, 0.65f, 0.65f, 0.75f, 1.0f);
            rpg_solidquad(tx, ty, 5.0f, th, 0.65f, 0.65f, 0.75f, 1.0f);
            rpg_solidquad(tx + tw - 5.0f, ty, 5.0f, th, 0.65f, 0.65f, 0.75f, 1.0f);
            glColor4f(1, 1, 1, 1.0f); // rpg_hudtext inherits GL color
            rpg_hudtext(tstr, int(tx + tpad), int(ty + tpad), tpxh);
        }
    }

    void drawrpgradar(fpsent *d, int w, int h)
    {
        if(!rpg::mapactive(getclientmap())) { rpg_radar_char_rect[0] = rpg_radar_bag_rect[0] = rpg_radar_craft_rect[0] = rpg_radar_social_rect[0] = rpg_radar_zoomin_rect[0] = rpg_radar_zoomout_rect[0] = rpg_support_rect[0] = -1; return; }
        if(d->state == CS_DEAD || d->state == CS_SPECTATOR) { rpg_radar_char_rect[0] = rpg_radar_bag_rect[0] = rpg_radar_craft_rect[0] = rpg_radar_social_rect[0] = rpg_radar_zoomin_rect[0] = rpg_radar_zoomout_rect[0] = rpg_support_rect[0] = -1; return; }
        if(!showradar) { rpg_radar_char_rect[0] = rpg_radar_bag_rect[0] = rpg_radar_craft_rect[0] = rpg_radar_social_rect[0] = rpg_radar_zoomin_rect[0] = rpg_radar_zoomout_rect[0] = rpg_support_rect[0] = -1; return; }
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        // Ed's frame art (Nov 1 redesign): the map rect stays s x s (427, as
        // since v0.1.31) but is now CENTERED on the art's ring center,
        // and the frame texture is drawn over the whole composite
        // (rpg_mmgeom), not over the map rect. The fan is the window's
        // bounding circle (see rpg_drawminimap), markers clamp inside
        // the window, and the player arrow uses the map rect
        // center (= ring center) as before.
        float s, compx, compy, comp, ringcx, ringcy, mapx, mapy;
        rpg_mmgeom(w, h, s, compx, compy, comp, ringcx, ringcy, mapx, mapy);
        float x = mapx, y = mapy;
        glColor4f(1, 1, 1, minimapalpha);
        if(minimapalpha >= 1) glDisable(GL_BLEND);
        bindminimap();
        rpg_drawminimap(d, x, y, s); // full-map scale (Oct 19): whole map inside the ring
        if(minimapalpha >= 1) glEnable(GL_BLEND);
        // Ed's own frame art (Nov 1 redesign, converted to RGBA in
        // packages/ui/rpg/hud/radar_frame.png): ring + top clock box +
        // four large button circles + two small zoom sockets, drawn over
        // the full composite rect. The window is transparent, so the fan
        // shows through it; the art's own circles are the button
        // backings (no code-drawn backings below).
        glBindTexture(GL_TEXTURE_2D, rpg_loadtex("packages/ui/rpg/hud/radar_frame.png")->id);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glColor4f(1, 1, 1, radartexalpha);
        drawradar(compx, compy, comp);
        glColor4f(1, 1, 1, 1.0f);

        float msize = s*0.028f, qsize = s*0.042f; // Dec 27: markers were orange blobs at 6%/9% of the map
        float m[3*64];        // scratch: up to 64 markers per wired category
        settexture("data/hud/blip_grey.png", 3); // neutral blip, tinted per category
        // NPCs: gold
        int n = rpg::npcmarkers(m, 64);
        loopi(n) { vec p(m[3*i], m[3*i+1], m[3*i+2]); rpg_drawmarker(d, x, y, s, p, msize, 1.0f, 0.80f, 0.25f); }
        // Quest giver / turn-in glyphs on the minimap (Dec 29 audit,
        // WoW-style): gold ! available, gold ? turn-in ready, grey !
        // locked. Same marker query as the over-head marker.
        loopi(rpg::npccount())
        {
            const rpg::npcdef *nd = rpg::npcat(i);
            if(!nd) continue;
            const char *marker = rpg_npc_questmarker(i, nd);
            if(!marker) continue;
            float scale = rpg_radarscale();
            vec dir = d->o;
            dir.sub(vec(nd->x, nd->y, nd->z)).div(scale);
            dir.mul(rpg_radarzoom());
            float dist = dir.magnitude2(), maxdist = 0.78f;
            if(dist >= maxdist) dir.mul(maxdist/dist);
            dir.rotate_around_z(-camera1->yaw*RAD);
            float gx = x + s*0.5f*(1.0f + dir.x), gy = y + s*0.5f*(1.0f + dir.y);
            bool locked = marker[0] == '!' && rpg_npc_questlocked(i);
            if(locked) glColor4f(0.62f, 0.62f, 0.62f, 1.0f);
            else glColor4f(1.0f, 0.84f, 0.0f, 1.0f);
            rpg_hudtextc(marker, gx, gy, s*0.055f);
            glColor4f(1, 1, 1, 1.0f);
        }
        // active quest mobs: bright orange, larger than regular hostiles.
        // (When the quest system lands, quest mobs come out of the hostile pass.)
        n = rpg::questmobmarkers(m, 64);
        loopi(n) { vec p(m[3*i], m[3*i+1], m[3*i+2]); rpg_drawmarker(d, x, y, s, p, qsize, 1.0f, 0.50f, 0.10f); }
        // hostiles, enumerated live from AI state: a mob marker is drawn only
        // when the mob is an objective of an active quest (orange, larger,
        // via the client quest cache) or is in combat with the player (red,
        // the aggro override - never hide something attacking you). Oct 21:
        // quiet radar; everything else is hidden to cut map clutter.
        loopv(clients)
        {
            fpsent *e = clients[i];
            if(!e || e->ai.type != ai::AI_TYPE_MONSTER || e->state != CS_ALIVE) continue;
            if(rpg::isquestmobtarget(e->name)) rpg_drawmarker(d, x, y, s, e->o, qsize, 1.0f, 0.50f, 0.10f);
            else if(rpg::incombatwith(e->clientnum)) rpg_drawmarker(d, x, y, s, e->o, msize, 1.0f, 0.20f, 0.15f);
        }
        // gathering nodes: green
        n = rpg::gathermarkers(m, 64);
        loopi(n) { vec p(m[3*i], m[3*i+1], m[3*i+2]); rpg_drawmarker(d, x, y, s, p, msize, 0.35f, 1.0f, 0.40f); }

        // Player indicator (user, Oct 19): a bright cyan arrowhead at the
        // player's true position, pointing in the player's facing direction.
        // Direction convention (same as the marker transform above): a world
        // direction u appears on screen along -rotate(u,-camyaw), with
        // screen-up = camera-forward. Cyan is unused by the marker color
        // ladder (red/gold/orange/green); the icon is larger than the blips
        // so the player is unmistakable on the full-map view. Textured path
        // (untextured triangles do not rasterize in this HUD spot for reasons
        // still under investigation; the textured fan/blips do).
        {
            vec pf; vecfromyawpitch(d->yaw, 0, 1, 0, pf); pf.z = 0;
            if(pf.magnitude2() > 1e-8f) pf.normalize(); else pf = vec(0, -1, 0);
            vec td(pf); td.rotate_around_z(-camera1->yaw*RAD); td.z = 0;
            if(td.magnitude2() > 1e-8f) td.normalize(); else td = vec(0, -1, 0);
            td.x = -td.x; td.y = -td.y; // screen direction of the facing
            float px = x + s*0.5f, py = y + s*0.5f, ts = s*0.09f;
            vec perp(-td.y, td.x, 0);
            float tipx = px + td.x*ts, tipy = py + td.y*ts;
            float bxc = px - td.x*ts*0.6f, byc = py - td.y*ts*0.6f;
            float lx = bxc + perp.x*ts*0.55f, ly = byc + perp.y*ts*0.55f;
            float rx = bxc - perp.x*ts*0.55f, ry = byc - perp.y*ts*0.55f;
            glBindTexture(GL_TEXTURE_2D, rpg_loadtex("packages/ui/rpg/hud/arrow_player.png")->id);
            glColor4f(0.25f, 0.95f, 1.0f, 1.0f);
            glBegin(GL_TRIANGLES);
            glTexCoord2f(0.5f, 0.02f); glVertex2f(tipx, tipy);
            glTexCoord2f(0.02f, 0.98f); glVertex2f(lx, ly);
            glTexCoord2f(0.98f, 0.98f); glVertex2f(rx, ry);
            glEnd();
            glColor4f(1, 1, 1, 1.0f);
        }

        // Ed's frame art (Nov 1 redesign): icons sit ON his circles — the
        // circles ARE the backings, so no icon_backing_circle draws
        // at all. Each icon is 0.82x its circle's dark diameter, so
        // the dark interior and the metal rim stay visible around
        // it. Mapping (Ed): character -> lower-left, bag ->
        // lower-right, crafting -> bottom-center-right, social ->
        // bottom-center-left (the reserved slot, filled Nov 27).
        // Nov 27: these centers are MEASURED from the frame art
        // itself (dark-disc components in radar_frame.png), not
        // estimated — the art's circles sit ~2 screen px above the
        // old estimates, and social sits 1.8px left of the exact
        // crafting mirror (0.3523), so the constants are the true
        // disc centers and the icons sit centered in their circles.
        // The clock text goes in the art's top black
        // inset box, centered; the code-drawn bottom time box is
        // GONE entirely. The two small upper-right sockets are the
        // zoom buttons (glyphs baked into the art): their hit-rects
        // use the same 0.82x convention.
        {
            float chx = compx + 0.1529f*comp, chy = compy + 0.7600f*comp, chz = 0.82f*0.1435f*comp;
            float bgx = compx + 0.8375f*comp, bgy = compy + 0.7592f*comp, bgz = 0.82f*0.1435f*comp;
            float crx = compx + 0.6477f*comp, cry = compy + 0.8941f*comp, crz = 0.82f*0.1435f*comp;
            float sox = compx + 0.3439f*comp, soy = compy + 0.8943f*comp, soz = 0.82f*0.1435f*comp;
            float zpx = compx + 0.8138f*comp, zpy = compy + 0.2185f*comp, zpz = 0.82f*0.0877f*comp;
            float zmx = compx + 0.8589f*comp, zmy = compy + 0.3018f*comp, zmz = 0.82f*0.0877f*comp;
            rpg_radar_char_rect[0] = chx - chz*0.5f; rpg_radar_char_rect[1] = chy - chz*0.5f;
            rpg_radar_char_rect[2] = chx + chz*0.5f; rpg_radar_char_rect[3] = chy + chz*0.5f;
            rpg_radar_bag_rect[0] = bgx - bgz*0.5f; rpg_radar_bag_rect[1] = bgy - bgz*0.5f;
            rpg_radar_bag_rect[2] = bgx + bgz*0.5f; rpg_radar_bag_rect[3] = bgy + bgz*0.5f;
            rpg_radar_craft_rect[0] = crx - crz*0.5f; rpg_radar_craft_rect[1] = cry - crz*0.5f;
            rpg_radar_craft_rect[2] = crx + crz*0.5f; rpg_radar_craft_rect[3] = cry + crz*0.5f;
            rpg_radar_social_rect[0] = sox - soz*0.5f; rpg_radar_social_rect[1] = soy - soz*0.5f;
            rpg_radar_social_rect[2] = sox + soz*0.5f; rpg_radar_social_rect[3] = soy + soz*0.5f;
            rpg_radar_zoomin_rect[0] = zpx - zpz*0.5f; rpg_radar_zoomin_rect[1] = zpy - zpz*0.5f;
            rpg_radar_zoomin_rect[2] = zpx + zpz*0.5f; rpg_radar_zoomin_rect[3] = zpy + zpz*0.5f;
            rpg_radar_zoomout_rect[0] = zmx - zmz*0.5f; rpg_radar_zoomout_rect[1] = zmy - zmz*0.5f;
            rpg_radar_zoomout_rect[2] = zmx + zmz*0.5f; rpg_radar_zoomout_rect[3] = zmy + zmz*0.5f;
            glColor4f(1, 1, 1, 1.0f);
            glBindTexture(GL_TEXTURE_2D, rpg_loadtex("packages/ui/rpg/hud/icon_radar_char.png")->id);
            rpg_drawtexuv(chx - chz*0.5f, chy - chz*0.5f, chz, chz, 0, 0, 1, 1);
            glBindTexture(GL_TEXTURE_2D, rpg_loadtex("packages/ui/rpg/hud/icon_radar_bag.png")->id);
            rpg_drawtexuv(bgx - bgz*0.5f, bgy - bgz*0.5f, bgz, bgz, 0, 0, 1, 1);
            // Craft button (Ed, Oct 28): white-outlined hammer icon,
            // NOT the potion texture — the potion art is the buff icon
            // and was confusing on the button, and the anvil was hard
            // to see on the dark circle. Ed picked the hammer.
            // (packages/ui/rpg/hud/icon_radar_craft_hammer.png, 64x64
            // RGBA, glyph 42x50 with a white rim) draws at the same
            // 0.82x size as the char/bag icons so it fills its ring
            // the same way; the potion texture is untouched and stays
            // the buff icon only.
            glBindTexture(GL_TEXTURE_2D, rpg_loadtex("packages/ui/rpg/hud/icon_radar_craft_hammer.png")->id);
            rpg_drawtexuv(crx - crz*0.5f, cry - crz*0.5f, crz, crz, 0, 0, 1, 1);
            // Social button (Nov 27): two-person glyph in the reserved
            // bottom-center-left circle, same 0.82x size and style as
            // the other cluster icons. Click runs rpgsocial, the same
            // command the O key calls.
            glBindTexture(GL_TEXTURE_2D, rpg_loadtex("packages/ui/rpg/hud/icon_radar_social.png")->id);
            rpg_drawtexuv(sox - soz*0.5f, soy - soz*0.5f, soz, soz, 0, 0, 1, 1);
            // Clock in the top inset box (white on the art's black
            // panel; inset height 0.1116 of the composite). Ed, Oct 28:
            // 12-hour with AM/PM (not 24-hour), one size step bigger,
            // and bold. The engine has no discrete font-size steps, so
            // one step is defined here as 0.58 -> 0.68 of inset height.
            // The engine also has NO bold font (no bold face in
            // packages/fonts, no bold flag in the text renderer), so
            // bold is a faithful double-draw: the same string twice,
            // offset half a screen pixel each side of center, which
            // thickens the strokes without shifting the centered
            // position. %I/%p give 12-hour with AM/PM; midnight 00:xx
            // renders 12:xx AM, noon 12:xx PM. Ed, Oct 28: text nudged
            // down 0.01 of the composite (about 2-3 screen px at
            // 768p) from the inset center, 0.0762 -> 0.0862.
            time_t now = time(NULL);
            struct tm *lt = localtime(&now);
            char tbuf[16] = "12:00 AM";
            if(lt) strftime(tbuf, sizeof(tbuf), "%I:%M %p", lt);
            float cpxh = 0.68f*0.1116f*comp;
            float coff = 0.5f*hudvirtualheight(h)/h; // half a screen pixel each side
            rpg_hudtextc(tbuf, compx + 0.4992f*comp - coff, compy + 0.0862f*comp, cpxh);
            rpg_hudtextc(tbuf, compx + 0.4992f*comp + coff, compy + 0.0862f*comp, cpxh);
            // GM support icon (Dec 12, Ed): next to the clock, left of the
            // time inset. Below the minimap it hid behind the active
            // quest tracker plates.
            float supz = 0.09f*comp;
            float supx = compx + 0.16f*comp, supy = compy + 0.015f*comp;
            rpg_support_rect[0] = supx; rpg_support_rect[1] = supy;
            rpg_support_rect[2] = supx + supz; rpg_support_rect[3] = supy + supz;
            glBindTexture(GL_TEXTURE_2D, rpg_loadtex("packages/ui/rpg/hud/icon_support.png")->id);
            rpg_drawtexuv(supx, supy, supz, supz, 0, 0, 1, 1);
        }
    }


    void drawprogress(int x, int y, float start, float length, float size, bool left, bool sec, bool millis, const vec &colour, float fade, float skew, float textscale, const char *text, ...)
    {
        if(skew <= 0.f) return;
        float q = clamp(skew, 0.f, 1.f), s = size*skew, cs = int(s)/2, cx = left ? x+cs : x-cs, cy = y-cs;
        vec col(colour.x*q, colour.y*q, colour.z*q);
        settexture("data/hud/progressbg.png", 3);
        glColor4f(col.x, col.y, col.z, fade*0.25f);
        drawslice(0, 1, cx, cy, cs*2/3);
        glColor4f(col.x, col.y, col.z, fade);
        if(sec) drawspinner("data/hud/progresssec.png", (((millis ? SDL_GetTicks() : lastmillis)%10000)/10000.f)*360.f, cx, cy, cs, fade/2, col); // only lastmillis is affected by game pausing
        settexture("data/hud/progress.png", 3);
        drawslice(start, length, cx, cy, cs*2/3);
        if(text && *text)
        {
            glPushMatrix();
            glScalef(skew, skew, 1);
            if(textscale) settextscale(textscale);
            int tx = int(cx*(1.f/skew)), ty = int((cy-FONTH/2*skew)*(1.f/skew)), ti = int(255.f*fade);
            defvformatstring(str, text, text);
            draw_textx("%s", tx, ty+FONTH/8.f, 255, 255, 255, ti, TEXT_CENTERED, -1, -1, str);
            if(textscale) settextscale(1);
            glPopMatrix();
        }
    }

    VARP(showtimers, 0, 1, 1);
    void drawtimers(fpsent *d, int w, int h)
    {
        float cs = 0.06f*hudvirtualheight(h)*w/h, blend = 1;
        int rs = 1800/4, cx = int(hudvirtualheight(h)*w/h)-(needminimap(!d->isInfected()) ? rs+cs/2 : 0)-rs/10, cy = cs+rs/10;
        vec colour(colorteam[dteamnum(d)][0], colorteam[dteamnum(d)][1], colorteam[dteamnum(d)][2]);
        if(m_timed)
        {
            if(totalmillis-lastinterm > 10000)
            { // game vote
                if(!game::intermission) lastinterm = 0;
                else
                {
                    int votelimit = 30000, millis = votelimit-(totalmillis-(lastinterm+10000));
                    float amt = float(millis)/float(votelimit);
                    const char *col = "\fw";
                    if(amt > 0.75f) col = "\fg";
                    else if(amt > 0.5f) col = "\fy";
                    else if(amt > 0.25f) col = "\fo";
                    else col = "\fr";
                    drawprogress(cx, cy, 0, 1, cs, false, false, false, colour, blend*0.25f, 1);
                    drawprogress(cx, cy, 1-amt, amt, cs, false, true, false, colour, blend, 1, 0.7f, "%s%d", col, int(millis/1000.f));
                }
            }
            else if(game::intermission)
            {
                drawprogress(cx, cy, 0, 0, cs, false, true, true, vec(0.5f, 0.5f, 0.5f), blend*0.5f, 1.f, 1.f, "");
                drawprogress(cx, cy, 0, 1, cs, false, false, false, colour, blend, 1.f, 0.7f, "\frEND"); // intermission
            }
        }
        else if(ispaused()) drawprogress(cx, cy, 0, 1, cs, false, true, true, colour, blend*0.75f, 1.f, 0.5f, "PAUSED"); // paused
    }

    // Battlegrounds (v0.1.40): top banners for CTF on RPG maps. Ed's rule
    // (Oct 28): the battleground HUD is the RPG HUD plus mode banners on
    // top, nothing else changed. The band is the vacant FPS scorebar band
    // (suppressed on RPG maps), sized to end before the minimap cluster's
    // left edge and clear the top-left feed. Team names are deliberately
    // NOT drawn as text (stock names are zombie-shooter names); teams read
    // by color + score + flag status until the medieval art pass renames
    // them. All banner state is already on the client: no new protocol.
    // Battleground score band (v0.1.47 notes fix 8): the stock scorebar
    // art (data/hud/scorebar.png) is gunmetal + rivets + blood — the
    // "too metal" look Ed called out. The fantasy band is built from
    // the same solid-quad + gold-trim idiom as the target plate and the
    // queue CANCEL button: a dark wood plate, team-colour wings, gold
    // trim top and bottom. Same geometry as the old band, so the title,
    // timer and score text keep their coordinates.
    static void drawbgfantasyband(float barx, float bary, float barw, float barh, float wingw)
    {
        rpg_solidquad(barx, bary, barw, barh, 0.10f, 0.08f, 0.07f, 0.92f); // dark wood plate
        rpg_solidquad(barx, bary, wingw, barh, colorteam[0][0], colorteam[0][1], colorteam[0][2], 0.85f); // Wolf wing
        rpg_solidquad(barx+barw-wingw, bary, wingw, barh, colorteam[1][0], colorteam[1][1], colorteam[1][2], 0.85f); // Raven wing
        rpg_solidquad(barx, bary, barw, 3, 0.95f, 0.75f, 0.25f, 1.0f); // gold trim, top
        rpg_solidquad(barx, bary+barh-3, barw, 3, 0.95f, 0.75f, 0.25f, 1.0f); // gold trim, bottom
        rpg_solidquad(barx+wingw-2, bary, 2, barh, 0.95f, 0.75f, 0.25f, 0.8f); // gold divider, left wing
        rpg_solidquad(barx+barw-wingw, bary, 2, barh, 0.95f, 0.75f, 0.25f, 0.8f); // gold divider, right wing
    }

    void drawctfbanners(fpsent *d, int w, int h)
    {
        if(!m_ctf || !rpg::mapactive(getclientmap())) return;
        float X = w*hudvirtualheight(h)/h;
        float s, compx, compy, comp, ringcx, ringcy, mapx, mapy;
        rpg_mmgeom(w, h, s, compx, compy, comp, ringcx, ringcy, mapx, mapy);
        float barw = min(1536.0f, 2.0f*(compx - X/2.0f) - 40.0f);
        if(barw < 400) return; // too narrow to be useful; skip rather than overlap
        float barh = 168.0f, barx = X/2.0f - barw/2.0f, bary = 10.0f; // taller: font cell ink clipped top/bottom at 128 (Scout retest)
        float wingw = min(576.0f, barw*0.375f);
        drawbgfantasyband(barx, bary, barw, barh, wingw);
        int s1 = cmode ? cmode->getteamscoreflag(1) : 0;
        int s2 = cmode ? cmode->getteamscoreflag(2) : 0;
        int f1 = cmode ? cmode->getflagstatus(1) : -1;
        int f2 = cmode ? cmode->getflagstatus(2) : -1;
        static const char *flagstat[3] = { "AT BASE", "CARRIED", "DROPPED" };
        int secs = maplimit > 0 ? max(maplimit-lastmillis, 0)/1000 : -1;
        pushfont(); setfont("oswald_bold"); settextscale(0.7f);
        draw_textx("CAPTURE THE FLAG", X/2.0f, bary+62, 255, 255, 255, 255, TEXT_CENTER_UP);
        settextscale(1.f); popfont();
        // v0.1.47 notes fix 8: timer + scores in the default (fantasy)
        // font, not the LED digit font; scale 1.2 (down from 1.4/1.5)
        // because the default face runs wider than the digit face.
        pushfont(); setfont("oswald_bold"); settextscale(1.0f);
        if(secs >= 0) draw_textx("%d:%02d", X/2.0f, bary+152, 255, 255, 255, 255, TEXT_CENTER_UP, -1, -1, secs/60, secs%60);
        else draw_textx("--:--", X/2.0f, bary+152, 255, 255, 255, 255, TEXT_CENTER_UP);
        settextscale(1.f); popfont();
        pushfont(); setfont("oswald_bold"); settextscale(1.2f);
        draw_textx("%d", barx+wingw/2, bary+100, colorteam[0][0]*255.f, colorteam[0][1]*255.f, colorteam[0][2]*255.f, 255, TEXT_CENTER_UP, -1, -1, s1);
        draw_textx("%d", barx+barw-wingw/2, bary+100, colorteam[1][0]*255.f, colorteam[1][1]*255.f, colorteam[1][2]*255.f, 255, TEXT_CENTER_UP, -1, -1, s2);
        settextscale(1.f); popfont();
        if(f1 >= 0 && f1 < 3)
        {
            pushfont(); setfont("oswald_bold"); settextscale(0.6f);
            draw_textx(flagstat[f1], barx+wingw/2, bary+152, 255, 255, 255, 255, TEXT_CENTER_UP);
            settextscale(1.f); popfont();
        }
        if(f2 >= 0 && f2 < 3)
        {
            pushfont(); setfont("oswald_bold"); settextscale(0.6f);
            draw_textx(flagstat[f2], barx+barw-wingw/2, bary+152, 255, 255, 255, 255, TEXT_CENTER_UP);
            settextscale(1.f); popfont();
        }
    }

    // Battlegrounds KOTH/TFF banners (Nov 6): same top band as the CTF
    // banner (vacant FPS scorebar band on RPG maps), driven by the
    // N_BG_POINT state in client.cpp — no new protocol beyond that
    // message. Team numbers are the mode score: KOTH hold time as
    // m:ss, TFF points. The chip row under the band names every live
    // point in its owner's colour (blue Wolf / red Raven / grey
    // neutral) and appends the live capture % while a team is taking
    // a point it does not own. No state is kept here: a stale point
    // table cannot draw, because the call site gates on the live mode.
    void drawbgpointbanners(fpsent *d, int w, int h)
    {
        if(!(m_koth || m_tff) || !rpg::mapactive(getclientmap())) return;
        float X = w*hudvirtualheight(h)/h;
        float s, compx, compy, comp, ringcx, ringcy, mapx, mapy;
        rpg_mmgeom(w, h, s, compx, compy, comp, ringcx, ringcy, mapx, mapy);
        float barw = min(1536.0f, 2.0f*(compx - X/2.0f) - 40.0f);
        if(barw < 400) return; // too narrow to be useful; skip rather than overlap
        float barh = 128.0f, barx = X/2.0f - barw/2.0f, bary = 10.0f;
        float wingw = min(576.0f, barw*0.375f);
        drawbgfantasyband(barx, bary, barw, barh, wingw);
        int secs = maplimit > 0 ? max(maplimit-lastmillis, 0)/1000 : -1;
        // TEXT_CENTER_UP anchors the text BOTTOM at y (draw_textx does
        // top -= height), so these offsets are bottoms, not tops: the
        // old +40/+70/+110 put the title and team scores above the
        // band's top trim and the point chips on its bottom trim
        // (.221 Riverbend shots). Bottoms below stack the ink inside
        // the 128-tall band: title ink ~bary+14..48, timer ink
        // ~bary+52..113, score ink centred ~bary+34..95.
        pushfont(); setfont("oswald_bold"); settextscale(0.7f);
        draw_textx(m_koth ? "KING OF THE HILL" : "TEAM FREE-FOR-ALL", X/2.0f, bary+58, 255, 255, 255, 255, TEXT_CENTER_UP);
        settextscale(1.f); popfont();
        // v0.1.47 notes fix 8: timer + scores in the default (fantasy)
        // font, not the LED digit font; scale 1.2 (down from 1.4/1.5)
        // because the default face runs wider than the digit face.
        pushfont(); setfont("oswald_bold"); settextscale(1.2f);
        if(secs >= 0) draw_textx("%d:%02d", X/2.0f, bary+128, 255, 255, 255, 255, TEXT_CENTER_UP, -1, -1, secs/60, secs%60);
        else draw_textx("--:--", X/2.0f, bary+128, 255, 255, 255, 255, TEXT_CENTER_UP);
        settextscale(1.f); popfont();
        pushfont(); setfont("oswald_bold"); settextscale(1.2f);
        if(m_koth)
        {
            draw_textx("%d:%02d", barx+wingw/2, bary+110, colorteam[0][0]*255.f, colorteam[0][1]*255.f, colorteam[0][2]*255.f, 255, TEXT_CENTER_UP, -1, -1, bg_team_score[0]/60, bg_team_score[0]%60);
            draw_textx("%d:%02d", barx+barw-wingw/2, bary+110, colorteam[1][0]*255.f, colorteam[1][1]*255.f, colorteam[1][2]*255.f, 255, TEXT_CENTER_UP, -1, -1, bg_team_score[1]/60, bg_team_score[1]%60);
        }
        else
        {
            draw_textx("%d", barx+wingw/2, bary+110, colorteam[0][0]*255.f, colorteam[0][1]*255.f, colorteam[0][2]*255.f, 255, TEXT_CENTER_UP, -1, -1, bg_team_score[0]);
            draw_textx("%d", barx+barw-wingw/2, bary+110, colorteam[1][0]*255.f, colorteam[1][1]*255.f, colorteam[1][2]*255.f, 255, TEXT_CENTER_UP, -1, -1, bg_team_score[1]);
        }
        settextscale(1.f); popfont();
        // Point chips: one slot per live point, centred in its slot, each
        // on its own dark plate fully below the band (Dec 28: bare chip
        // text under the band read clipped against the banner's bottom
        // trim and washed out over sky/flag; the plate gives the glyphs
        // a ground and a measured gap). Geometry (virtual units, band
        // bottom = bary+barh): plate top bary+barh+12, plate height 56,
        // chip text cell (0.55 scale, FONTH 72*0.55=40) bottom-anchored
        // at plate bottom-8, so the cell sits 8 inside the plate top and
        // bottom. Capture bar moves below the plate.
        if(bg_npoints > 0)
        {
            float chipy = bary+barh+12, chiph = 56.0f;
            loopi(bg_npoints)
            {
                float cx = barx + barw*(i+0.5f)/bg_npoints;
                float chipw = min(barw/bg_npoints-32.0f, 400.0f);
                rpg_solidquad(cx-chipw/2, chipy, chipw, chiph, 0.10f, 0.08f, 0.07f, 0.92f);
                rpg_solidquad(cx-chipw/2, chipy, chipw, 3, 0.95f, 0.75f, 0.25f, 1.0f);
                rpg_solidquad(cx-chipw/2, chipy+chiph-3, chipw, 3, 0.95f, 0.75f, 0.25f, 1.0f);
            }
            pushfont(); setfont("oswald_bold"); settextscale(0.55f);
            loopi(bg_npoints)
            {
                const bgpointinfo &pt = bg_points[i];
                float cx = barx + barw*(i+0.5f)/bg_npoints;
                int r = 220, g = 220, b = 220;
                if(pt.owner == 1) { r = colorteam[0][0]*255.f; g = colorteam[0][1]*255.f; b = colorteam[0][2]*255.f; }
                else if(pt.owner == 2) { r = colorteam[1][0]*255.f; g = colorteam[1][1]*255.f; b = colorteam[1][2]*255.f; }
                string chiptxt;
                if(pt.capteam >= 1 && pt.capteam <= 2 && pt.capteam != pt.owner) formatstring(chiptxt)("%s %d%%", bg_point_name(i), pt.capprog/10);
                else copystring(chiptxt, bg_point_name(i));
                draw_textx(chiptxt, cx, chipy+chiph-8, r, g, b, 255, TEXT_CENTER_UP);
            }
            settextscale(1.f); popfont();
            // Capture progress bars (Dec 25): under each point chip plate while assaulted.
            if(m_koth) loopi(bg_npoints)
            {
                const bgpointinfo &pt = bg_points[i];
                if(pt.capteam < 1 || pt.capteam > 2 || pt.capteam == pt.owner) continue;
                float cx = barx + barw*(i+0.5f)/bg_npoints, bw2 = min(barw/bg_npoints-40.0f, 320.0f), by2 = chipy+chiph+8;
                rpg_solidquad(cx-bw2/2-2, by2-2, bw2+4, 16, 0.08f,0.08f,0.10f,0.80f);
                int tc = pt.capteam==1 ? 0 : 1;
                rpg_solidquad(cx-bw2/2, by2, bw2*clamp(pt.capprog/1000.0f,0.0f,1.0f), 12, colorteam[tc][0],colorteam[tc][1],colorteam[tc][2],0.95f);
            }
        }
    }

    // Battleground queue Cancel button (v0.1.41, Ed's pick Oct 31):
    // fixed geometry in the overlay's virtual space (y down from top,
    // X = w*hudV/h wide, same space as the title/mode/time lines).
    // 320 wide comfortably holds "CANCEL" at default 0.8 with padding
    // (worst-case cap advances bound it under 240); 80 tall gives the
    // 57-tall label room to breathe. Top at 240 = one overlay
    // line-step below the time line (180) with a 22-unit gap under
    // the time text (digit font 32 tall at 1.2 = 38, bottom 218).
    static const float bgcancel_w = 320.0f, bgcancel_h = 80.0f, bgcancel_y = 240.0f;
    static void bgcancelrect(float X, float &bx, float &by, float &bw, float &bh)
    {
        bw = bgcancel_w; bh = bgcancel_h;
        bx = X/2.0f - bw/2.0f; by = bgcancel_y;
    }

    // menukey hook (3dgui.cpp): left-click first refusal for the queue
    // Cancel button. Returns true only when the click actually lands
    // on the button while a queue is active and no cancel was already
    // sent: then the click is consumed (the MOUSE1 attack bind never
    // fires) and the cancel is sent. Anything else returns false and
    // input flows on untouched. The overlay clears locally at once;
    // the server ack re-clears it (idempotent). If the click raced the
    // changemap tick, the server ignores it (queue already gone) and
    // the client is in the match anyway — leaving a match is separate
    // work, out of scope.
    // Shared queue-cancel core (FIX, queue mouse, Nov 14): the state
    // reset + N_BG_CANCEL send, used by both the Cancel
    // button click (which first checks the mouse is over the button)
    // and the Escape key (which cancels unconditionally). Returns true
    // if a live queue was cancelled.
    bool bgqueuedocancel()
    {
        if(bgqueue_until <= lastmillis || bgqueue_cancel_sent) return false;
        bgqueue_cancel_sent = true;
        bgqueue_until = 0; bgqueue_mode = 0;
        addmsg(N_BG_CANCEL, "r");
        return true;
    }
    ICOMMAND(bgqueuecancel, "", (), { intret(bgqueuedocancel() ? 1 : 0); });
    ICOMMAND(bgqueueactive, "", (), { intret(bgqueue_until > lastmillis ? 1 : 0); });
    bool bgqueuecancelclick()
    {
        if(bgqueue_until <= lastmillis || bgqueue_cancel_sent) return false;
        // Dec 13: hit-test the in-game RPG cursor (screen px, same
        // space drawrpgcursor draws in), not SDL_GetMouseState: the
        // OS pointer stays hidden/grabbed during the queue, so the
        // in-game cursor is the only pointer and the one the player
        // aims with.
        float mx = 0, my = 0;
        rpg::cursorget(mx, my);
        int ww = 0, hh = 0;
        if(screen) SDL_GetWindowSize(screen, &ww, &hh);
        if(!ww || !hh) return false;
        float X = ww*hudvirtualheight(hh)/hh;
        float bx, by, bw, bh;
        bgcancelrect(X, bx, by, bw, bh);
        float vx = mx*hudvirtualheight(hh)/hh, vy = my*hudvirtualheight(hh)/hh;
        if(vx < bx || vx > bx+bw || vy < by || vy > by+bh) return false;
        return bgqueuedocancel();
    }

    ICOMMAND(bgleave, "", (), {
        // Leave-match trigger (BG cluster, Nov 3): bound to L. Only opens
        // the confirm dialog during a battleground match (any BG mode);
        // outside a match it is a no-op with a console note.
        if(m_ctf || m_koth || m_tff) executestr("showgui bgleaveconfirm");
        else conoutf("Not in a battleground.");
    });
    ICOMMAND(bgleaveconfirm, "", (), {
        // Confirm dialog LEAVE button: send the leave request, close the
        // dialog. The server discards our pending tally and acks with
        // N_BG_LEFT, which disconnects us (voluntary leave, not a kick).
        addmsg(N_BG_LEAVE, "r");
        cleargui(1);
    });

    // Battleground scoreboard overlay (Ed Dec 28, reference layout):
    // full-screen replacement for the default HUD while the BG
    // scoreboard is open (Tab mid-match or intermission auto-show).
    // Dimmed loadscreen art behind, large Victory/Defeat header top
    // left, map/mode/time top right, two stacked team tables with
    // capture-banner logo hanging at the left, own row amber, Leave
    // bottom right at intermission. Modern Oswald, no gold/ornate
    // copy. Stats shown are only what replicates today: kills and
    // CTF captures (+ class). Assists/damage/objective captures and
    // match-earned Ember are not synced client-side, so no healing,
    // rewards, or Ember line is invented (server-stats lane flag).
    static void bgscoreboardleaverect(float X, float V, float &bx, float &by, float &bw, float &bh)
    {
        // Content column is capped by height (see drawbgscoreboard2d):
        // Leave right-aligns with the tables at any aspect instead of
        // drifting to the far corner on ultrawide / off the table edge
        // on narrow screens.
        float cw = min(0.82f*X, 1.50f*V), left = (X-cw)/2;
        bw = min(0.14f*X, 0.25f*V); bh = 0.055f*V; bx = left+cw-bw; by = V - bh - 0.045f*V;
    }
    bool bgscoreboardleaveclick()
    {
        if(!bgscoreboardopen() || !intermission) return false;
        float mx = 0, my = 0; rpg::cursorget(mx, my);
        int ww = 0, hh = 0;
        if(screen) SDL_GetWindowSize(screen, &ww, &hh);
        if(!ww || !hh) return false;
        float V = hudvirtualheight(hh), X = ww*V/hh;
        float bx, by, bw, bh; bgscoreboardleaverect(X, V, bx, by, bw, bh);
        float vx = mx*V/hh, vy = my*V/hh;
        if(vx < bx || vx > bx+bw || vy < by || vy > by+bh) return false;
        executestr("bgleave");
        return true;
    }
    static void bgdrawtex(const char *path, float x, float y, float w, float h, float r = 1, float g = 1, float b = 1, float a = 1, float ty2 = 1)
    {
        glBindTexture(GL_TEXTURE_2D, rpg_loadtex(path)->id);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glColor4f(r, g, b, a);
        drawquad(x, y, w, h, 0, 0, 1, ty2, false, false);
        glColor4f(1, 1, 1, 1);
    }
    static void bgformatnum(char *out, int n)
    {
        char tmp[32]; formatstring(tmp)("%d", n);
        int len = strlen(tmp), o = 0;
        loopi(len)
        {
            if(i && tmp[i-1] != '-' && (len-i)%3 == 0) out[o++] = ',';
            out[o++] = tmp[i];
        }
        out[o] = '\0';
    }
    static const char *bgclassicon(const char *cls)
    {
        if(!strcmp(cls, "Warrior")) return "packages/ui/rpg/hud/scoreboard_class_warrior.png";
        if(!strcmp(cls, "Ranger")) return "packages/ui/rpg/hud/scoreboard_class_ranger.png";
        if(!strcmp(cls, "Magi")) return "packages/ui/rpg/hud/scoreboard_class_magi.png";
        return "packages/ui/rpg/hud/scoreboard_crossed_swords.png";
    }

    static void drawbgscoreboard2d(int w, int h)
    {
        float V = hudvirtualheight(h), X = w*V/h;
        // Fit scaling (Ed Dec 29 photo, 1920-ish: tables bunched, class
        // text tiny, board did not fit): the geometry below is in
        // fractions of V/X, but font glyphs are absolute virtual units
        // (Oswald 64 tall at textscale 1, designed against V=1800).
        // hudvirtualheight is 1800/hudscalefactor -- 2531 at untouched
        // 1080p, 3600 at hudscale 50 -- so unscaled text shrank to
        // 1800/V of its intended size relative to the rows while the
        // tables kept their screen fractions. S restores the design
        // proportion at every resolution and hudscale: this is a
        // full-screen board, so it must not follow the HUD scale.
        // Content width is likewise capped by height (cw) so X-based
        // sizes (emblem, banners, table width) cannot grow into the
        // tables on wide aspects or squeeze them on narrow ones.
        float S = V/1800.0f;
        float cw = min(0.82f*X, 1.50f*V), left = (X-cw)/2, rx = left+cw;
        // Dimmed loadscreen art backdrop + veil (Ed Dec 28/29 reference).
        bgdrawtex("packages/ui/rpg/menu/loadscreen.png", 0, 0, X, V, 0.42f, 0.42f, 0.46f, 1.0f);
        rpg_solidquad(0, 0, X, V, 0.02f, 0.03f, 0.05f, 0.50f);

        int numgroups = groupplayers();
        int wolfscore = cmode ? cmode->getteamscore(TEAM_0) : 0;
        int ravenscore = cmode ? cmode->getteamscore(TEAM_1) : 0;
        bool wolf = isteam(player1->team, TEAM_0);
        const char *mode = m_ctf ? "CAPTURE THE FLAG" : m_koth ? "KING OF THE HILL" : "TEAM FREE-FOR-ALL";
        int secs = intermission ? 0 : max(maplimit - lastmillis, 0) / 1000;
        int bestdamage = 0, bestobjectives = 0;
        loopv(players) { bestdamage = max(bestdamage, players[i]->totaldamage); bestobjectives = max(bestobjectives, players[i]->objectives); }

        // Header: crossed-swords emblem left of huge result, clock beside it.
        const char *result = !intermission ? "SCOREBOARD" :
            wolfscore == ravenscore ? "DRAW" : ((wolfscore > ravenscore) == wolf ? "VICTORY" : "DEFEAT");
        int hr = 243, hg = 246, hb = 250;
        if(intermission && wolfscore != ravenscore)
        {
            if((wolfscore > ravenscore) == wolf) { hr = 122; hg = 178; hb = 255; }
            else { hr = 255; hg = 138; hb = 147; }
        }
        float hx = left, hy = 0.020f*V;
        float emblem = min(0.105f*X, 0.160f*V); // bottom stays above the tables (ty=0.19V)
        bgdrawtex("packages/ui/rpg/hud/scoreboard_crossed_swords.png", hx, hy, emblem, emblem);
        pushfont(); setfont("oswald_bold"); settextscale((intermission ? 3.1f : 1.65f)*S);
        draw_textx(result, hx+emblem+0.020f*V, hy+0.135f*V, hr, hg, hb, 255, TEXT_UPWARD|TEXT_SHADOW);
        settextscale(1.0f*S);
        // Clock sits between the result word and the map block, both
        // anchored to the capped content column: no overlap at 4:3
        // (result ends ~0.61V, clock text right edge rx-0.475V) or wide.
        float clockicon = 0.060f*V, clockx = rx-0.460f*V;
        draw_textx("%d:%02d", clockx-0.015f*V, 0.132f*V, 243, 246, 250, 255, TEXT_RIGHT_UP|TEXT_SHADOW, -1, -1, secs/60, secs%60);
        popfont();
        bgdrawtex("packages/ui/rpg/hud/scoreboard_icon_clock.png", clockx, 0.075f*V, clockicon, clockicon);
        rpg_solidquad(hx+emblem+0.020f*V, 0.152f*V, 0.42f*cw, 3*S, 0.85f, 0.45f, 0.12f, 0.85f);

        // Map / mode stacked top-right with divider lines.
        float mapw = min(0.19f*X, 0.34f*V);
        rpg_solidquad(rx-mapw, 0.035f*V, mapw, 2*S, 0.85f, 0.65f, 0.35f, 0.8f);
        pushfont(); setfont("oswald_bold"); settextscale(1.05f*S);
        draw_textx(bgmapdisplayname(), rx, 0.095f*V, 243, 246, 250, 255, TEXT_RIGHT_UP|TEXT_SHADOW);
        settextscale(0.78f*S);
        draw_textx(mode, rx, 0.140f*V, 205, 214, 228, 255, TEXT_RIGHT_UP|TEXT_SHADOW);
        settextscale(1.f); popfont();
        rpg_solidquad(rx-mapw, 0.152f*V, mapw, 2*S, 0.85f, 0.65f, 0.35f, 0.8f);

        // Stacked Wolf/Raven tables. Columns (Ed, minus healing):
        // kills, deaths, assists, damage, objectives.
        static const float colx[5] = { 0.585f, 0.665f, 0.745f, 0.885f, 0.970f }; // right edges, fraction of table width
        static const char *colicon[5] = {
            "packages/ui/rpg/hud/scoreboard_icon_kills.png",
            "packages/ui/rpg/hud/scoreboard_icon_deaths.png",
            "packages/ui/rpg/hud/scoreboard_icon_assists.png",
            "packages/ui/rpg/hud/scoreboard_icon_damage.png",
            "packages/ui/rpg/hud/scoreboard_icon_objectives.png"
        };
        float banw = 0.105f*cw;
        float tx = left+banw+0.010f*V, tw = cw-banw-0.010f*V, ty = 0.190f*V;
        int totalrows = 0;
        loopk(numgroups) if(groups[k]->team) totalrows += groups[k]->players.length();
        // Tables end by 0.83V whatever the roster: Ember line below
        // them, Leave bottom at 0.955V, nothing off-screen. Rows
        // stretch (cap 0.052V) to fill the band on small rosters
        // instead of bunching at the top, and shrink without a floor
        // on huge ones -- the old 0.019V floor overflowed the Ember
        // line and Leave button past ~28 rows.
        float avail = 0.640f*V;
        float headh = 0.055f*V;
        float rowh = totalrows > 0 ? min(0.052f*V, (avail - 2*headh - 0.025f*V)/totalrows) : 0.052f*V;
        float textscale = min(rowh/(0.042f*V)*0.66f, 0.82f)*S;
        // Wolf above Raven regardless of score order.
        for(int order = 0; order < 2; order++)
        {
            scoregroup *sgp = NULL;
            loopk(numgroups) if(groups[k]->team && isteam(groups[k]->team, order ? TEAM_1 : TEAM_0)) { sgp = groups[k]; break; }
            if(!sgp) continue;
            scoregroup &sg = *sgp;
            bool iswolf = !order;
            float fr = iswolf ? 0.055f : 0.34f, fg = iswolf ? 0.16f : 0.055f, fb = iswolf ? 0.36f : 0.09f;
            float ar = iswolf ? 0.17f : 0.88f, ag = iswolf ? 0.50f : 0.24f, ab = iswolf ? 1.0f : 0.29f;
            float tabletop = ty;
            // Header bar: team, score, icon columns.
            rpg_solidquad(tx, ty, tw, headh, fr*0.72f, fg*0.72f, fb*0.72f, 0.96f);
            rpg_solidquad(tx, ty, tw, 3*S, ar, ag, ab, 1.0f);
            pushfont(); setfont("oswald_bold"); settextscale(0.92f*S);
            draw_textx(iswolf ? "Wolf" : "Raven", tx+0.026f*tw, ty+headh-0.011f*V, 243, 246, 250, 255, TEXT_UPWARD);
            if(m_koth) draw_textx("%d:%02d", tx+0.290f*tw, ty+headh-0.011f*V, 243, 246, 250, 255, TEXT_UPWARD, -1, -1, (iswolf?wolfscore:ravenscore)/60, (iswolf?wolfscore:ravenscore)%60);
            else draw_textx("%d", tx+0.290f*tw, ty+headh-0.011f*V, 243, 246, 250, 255, TEXT_UPWARD, -1, -1, iswolf ? wolfscore : ravenscore);
            settextscale(1.f); popfont();
            loopi(5)
            {
                float icons = headh*0.72f;
                bgdrawtex(colicon[i], tx+tw*colx[i]-icons*0.72f, ty+(headh-icons)/2, icons, icons);
            }
            ty += headh;
            loopv(sg.players)
            {
                fpsent *o = sg.players[i];
                bool own = o == player1;
                float shade = (i%2) ? 1.28f : 0.82f;
                if(own) rpg_solidquad(tx, ty, tw, rowh, 0.78f, 0.52f, 0.17f, 0.94f);
                else rpg_solidquad(tx, ty, tw, rowh, min(fr*shade,1.0f), min(fg*shade,1.0f), min(fb*shade,1.0f), (i%2) ? 0.88f : 0.94f);
                loopj(5) rpg_solidquad(tx+tw*(colx[j]-0.055f), ty, max(1.0f, S), rowh, 0, 0, 0, 0.18f);
                const char *cls = scoreboardclassname(o);
                float icons = rowh*0.74f;
                {
                    // Cache the texture object: textureload() per row
                    // stretched every icon after the first (Dec 29 proof).
                    static Texture *classicons[4] = {0};
                    const char *iconpath = bgclassicon(cls);
                    int iconidx = !strcmp(cls, "Warrior") ? 0 : !strcmp(cls, "Ranger") ? 1 : !strcmp(cls, "Magi") ? 2 : 3;
                    if(!classicons[iconidx]) classicons[iconidx] = rpg_loadtex(iconpath);
                    glBindTexture(GL_TEXTURE_2D, classicons[iconidx]->id);
                    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
                    glColor4f(1, 1, 1, 1);
                    drawquad(tx+0.020f*tw, ty+(rowh-icons)/2, icons, icons, 0, 0, 1, 1, false, false);
                }
                // Class text at 0.90 of name size (was 0.78 of an
                // already-shrunk scale: ~14px at 1080p, Ed's tiny
                // class column). Warrior at this size ends before
                // the name column at 4:3 and 16:9 alike.
                pushfont(); setfont("oswald"); settextscale(textscale*0.90f);
                draw_textx(cls, tx+0.068f*tw, ty+rowh-0.007f*V, own?255:198, own?240:208, own?220:222, 255, TEXT_UPWARD);
                settextscale(textscale);
                int nr = own ? 255 : (o->state==CS_DEAD ? 145 : 243);
                draw_textx(o->name, tx+0.187f*tw, ty+rowh-0.007f*V, nr, nr, nr, 255, TEXT_UPWARD);
                setfont("oswald_bold");
                int vals[5] = { o->frags, o->deaths, o->assists, o->totaldamage, o->objectives };
                loopj(5)
                {
                    char num[32]; bgformatnum(num, vals[j]);
                    bool lead = (j == 3 && vals[j] > 0 && vals[j] == bestdamage) || (j == 4 && vals[j] > 0 && vals[j] == bestobjectives);
                    draw_textx(num, tx+tw*colx[j], ty+rowh-0.007f*V, lead?255:243, lead?196:246, lead?64:250, 255, TEXT_RIGHT_UP);
                }
                settextscale(1.f); popfont();
                ty += rowh;
            }
            // Team logo: the exact capture-banner asset (Ed Dec 29:
            // use the banner logos, not generated marks), hanging at
            // the left of the table. Drawn cropped to the logo
            // portion (top 62% of the 512x1024 banner; the rest is
            // empty cloth) at native aspect, undistorted.
            float banh = banw*1.24f;
            float banx = left, bany = tabletop-headh*0.22f;
            rpg_solidquad(banx+3*S, bany+3*S, banw, banh, 0, 0, 0, 0.45f);
            bgdrawtex(iswolf ? "packages/models/gamemodels/capturebanner/wolf/banner.png"
                             : "packages/models/gamemodels/capturebanner/raven/banner.png",
                      banx, bany, banw, banh, 1, 1, 1, 1, 0.62f);
            ty += 0.025f*V;
        }

        // One earned-Ember line, real synced match total only.
        bgdrawtex("packages/ui/rpg/hud/scoreboard_icon_ember.png", tx, ty+0.002f*V, 0.052f*V, 0.052f*V);
        pushfont(); setfont("oswald_bold"); settextscale(0.82f*S);
        draw_textx("+%d Embers earned", tx+0.062f*V, ty+0.045f*V, 255, 196, 96, 255, TEXT_UPWARD|TEXT_SHADOW, -1, -1, player1->bgembers);
        settextscale(1.f); popfont();

        if(intermission)
        {
            float bx, by, bw, bh; bgscoreboardleaverect(X, V, bx, by, bw, bh);
            float mx = 0, my = 0; rpg::cursorget(mx, my);
            float vx = mx*V/h, vy = my*V/h;
            bool hover = vx >= bx && vx <= bx+bw && vy >= by && vy <= by+bh;
            rpg_solidquad(bx, by, bw, bh, hover?0.66f:0.50f, 0.09f, 0.11f, 0.97f);
            rpg_solidquad(bx, by, bw, 3*S, 0.95f, 0.30f, 0.34f, 1.0f);
            pushfont(); setfont("oswald_bold"); settextscale(0.95f*S);
            draw_textx("Leave", bx+bw/2, by+bh-0.013f*V, 255, 255, 255, 255, TEXT_CENTER_UP);
            settextscale(1.f); popfont();
        }
    }

    void gameplayhud(int w, int h)
    {
        fpsent *d = hudplayer();

        if (d->state == CS_DEAD)
        {
            fpsent *t = (fpsent *)followcam();
            if (t) d = t;
        }

        glPushMatrix();
        glScalef(h/hudvirtualheight(h), h/hudvirtualheight(h), 1);

        // BG scoreboard open: it replaces the default HUD entirely
        // (banners, radar, hotbar, chat, target, party, mode HUD all
        // hidden behind it, Ed Dec 28). Cursor still draws so the
        // intermission Leave button is aimable.
        // Leave confirm (Ed Dec 29): menus render in g3d_render()
        // BEFORE the HUD pass, so the opaque scoreboard painted over
        // the bgleaveconfirm dialog (and the GUI cursor) -- clicking
        // Leave appeared to do nothing until the vote screen closed
        // the scoreboard 10s later. While any 2D GUI is open the
        // scoreboard yields; it returns when the dialog closes
        // (STAY), exactly like menus over the normal HUD.
        if(bgscoreboardopen() && !g3d_gui2dopen())
        {
            drawbgscoreboard2d(w, h);
            drawrpgcursor(w, h);
            glPopMatrix();
            return;
        }

        if(player1->state==CS_SPECTATOR)
        {
            int pw, ph, tw, th, fw, fh;
            text_bounds("  ", pw, ph);
            text_bounds("SPECTATOR", tw, th);
            th = max(th, ph);
            fpsent *f = followingplayer();
            text_bounds(f ? colorname(f) : " ", fw, fh);
            fh = max(fh, ph);
            draw_text("SPECTATOR", w*hudvirtualheight(h)/h - tw - pw, 1200 - th - fh);
            if(f) draw_text(colorname(f), w*hudvirtualheight(h)/h - fw - pw, 1200 - fh);
        }

        // RPG: the mode score bar is FPS furniture; hidden on RPG maps only.
        // FPS/battleground modes are untouched (gate only suppresses on RPG maps).
        if(!rpg::mapactive(getclientmap()) && needscorebar(player1)) drawscorebar(d, w, h); // draw scorebar

        // Battlegrounds (v0.1.40): mode banners live in the vacant scorebar
        // band on RPG maps when the mode is CTF (the FPS scorebar above is
        // suppressed there, so the two never double-draw).
        // Dec 28: no mode banner during intermission — the scoreboard is
        // the end screen, and the banner band sat over the intermission
        // stats console lines (top-left) in the Riverbend shots.
        if(m_ctf && !intermission && rpg::mapactive(getclientmap())) drawctfbanners(d, w, h);

        // Battlegrounds (Nov 6): KOTH/TFF banners in the same band. Same
        // geometry as the CTF banner; the team numbers are the mode score
        // (KOTH hold time as m:ss, TFF points), and a chip row under the
        // band shows every point's owner colour plus live capture %.
        if((m_koth || m_tff) && !intermission && rpg::mapactive(getclientmap())) drawbgpointbanners(d, w, h);

        // Battlegrounds (v0.1.40): queue + start countdowns. The queue
        // shows on the RPG map (top-center is free there: no banners
        // in RPG mode); the start countdown is big center-screen over
        // the paused match map. Both are client-local countdowns from
        // the server's N_BG_QUEUE / N_BG_START receipt time.
        if(bgqueue_until > lastmillis)
        {
            // Dec 13: the mouse stays grabbed while queued; the
            // in-game RPG cursor is the only pointer and clicks the
            // Cancel button (bgqueuecancelclick hit-tests it).
            float X = w*hudvirtualheight(h)/h;
            int secs = (bgqueue_until - lastmillis + 999)/1000;
            // v0.1.41 prep (Ed, Oct 31): the overlay reads as off-center in
            // game photos. The centering math itself is sound (TEXT_CENTER_UP
            // at X/2, proven centered in the headless queue screenshot), but
            // two real defects made it LOOK off-center: (1) the mode label
            // never rendered — digit_white has glyphs only for - . / 0-9 :
            // (data/hud/digit_font.cfg), so "CAPTURE THE FLAG" was silently
            // dropped and the timer line showed a bare "0:17"; (2) white
            // text washes out against bright sky. Fix: the mode label gets
            // its own centered line in the default font (visible), the time
            // stays in digit_white, and every line gets TEXT_SHADOW. Each
            // line is independently TEXT_CENTER_UP at X/2, so the block is
            // centered by construction. (The start-countdown line below
            // had the same digit_white letter-drop defect — fixed in
            // the BG cluster by drawing it in the default font.)
            pushfont(); setfont("oswald_bold"); settextscale(0.8f);
            draw_textx("BATTLEGROUND QUEUE", X/2.0f, 60, 255, 255, 255, 255, TEXT_CENTER_UP|TEXT_SHADOW);
            settextscale(1.f); popfont();
            pushfont(); setfont("oswald_bold"); settextscale(0.8f);
            draw_textx(bgqueue_mode == 7 ? "CAPTURE THE FLAG" : bgqueue_mode == 17 ? "KING OF THE HILL" : bgqueue_mode == 18 ? "TEAM FREE-FOR-ALL" : "BATTLEGROUND", X/2.0f, 120, 255, 255, 255, 255, TEXT_CENTER_UP|TEXT_SHADOW);
            settextscale(1.f); popfont();
            pushfont(); setfont("oswald_bold"); settextscale(1.2f);
            draw_textx("%d:%02d", X/2.0f, 180, 255, 255, 255, 255, TEXT_CENTER_UP|TEXT_SHADOW, -1, -1, secs/60, secs%60);
            settextscale(1.f); popfont();
            // Cancel button (v0.1.41): fixed rect, centered, same
            // TEXT_SHADOW style as the overlay lines. Click routing is
            // game::bgqueuecancelclick via menukey (3dgui.cpp); this
            // block only draws. The button lives only while the queue
            // block runs: at changemap the overlay (and the button)
            // is gone, so there is no cancel affordance once the
            // match starts.
            // Hover highlight (BG cluster, Nov 3): brighten the button
            // while the free cursor sits over it, so the click target
            // is unmistakable. Same mouse->virtual conversion as
            // bgqueuecancelclick, using the draw block's own w/h.
            float bx, by, bw, bh;
            bgcancelrect(X, bx, by, bw, bh);
            bool bgcancel_hover = false;
            {
                float hmx = 0, hmy = 0; rpg::cursorget(hmx, hmy);
                float hvx = hmx*hudvirtualheight(h)/h, hvy = hmy*hudvirtualheight(h)/h;
                bgcancel_hover = hvx >= bx && hvx <= bx+bw && hvy >= by && hvy <= by+bh;
            }
            // Solid quads via rpg_solidquad (BG cluster, Nov 3): the old
            // glDisable + bare drawquad pair sampled the last-bound
            // texture (digit_white, from the time line just above) and
            // drew its atlas as the "glyph grid" under CANCEL instead
            // of a solid box. Binding the 1x1 white texture makes the
            // button a true solid box, and the hover brightening clean.
            rpg_solidquad(bx, by, bw, bh, 1, 1, 1, bgcancel_hover ? 0.50f : 0.25f);
            rpg_solidquad(bx+3, by+3, bw-6, bh-6, 0, 0, 0, bgcancel_hover ? 0.45f : 0.60f);
            glColor4f(1, 1, 1, 1);
            pushfont(); setfont("oswald_bold"); settextscale(0.8f);
            int btw = 0, bth = 0;
            text_bounds("CANCEL", btw, bth);
            draw_textx("CANCEL", X/2.0f, by + (bh + bth)/2.0f, 255, 255, 255, 255, TEXT_CENTER_UP|TEXT_SHADOW); // TEXT_CENTER_UP subtracts height, so the passed y is the text BOTTOM: (bh + bth)/2 centers it in the box (Ed, .46 note 1)
            settextscale(1.f); popfont();
        }
        if(bgstart_until > lastmillis)
        {
            float X = w*hudvirtualheight(h)/h;
            int secs = (bgstart_until - lastmillis + 999)/1000;
            pushfont(); setfont("oswald_bold"); settextscale(2.5f);
            draw_textx("MATCH STARTS IN %d", X/2.0f, hudvirtualheight(h)*0.5f, 255, 255, 255, 255, TEXT_CENTER_UP, -1, -1, secs);
            settextscale(1.f); popfont();
        }

        // RPG: the compass/radar is FPS furniture; hidden on RPG maps only.
        // FPS/battleground modes are untouched (gate only suppresses on RPG maps).
        if(!rpg::mapactive(getclientmap()) && needminimap(!d->isInfected())) drawradarfull(d, w, h); // draw minimap (FPS path untouched)
        // RPG: the radar is back on RPG maps as the PvE tracker (user design, Oct 19).
        { extern int rpg_testforce; if(rpg_testforce || rpg::mapactive(getclientmap())) { drawrpgradar(d, w, h); drawrpgbuffrow(d, w, h); } }
        if(showtimers) drawtimers(d, w, h);

        if(d->state!=CS_EDITING)
        {
            if(d->state!=CS_SPECTATOR) drawhudicons(d, w, h);
            if(d->state!=CS_SPECTATOR) drawrpghud(d, w, h);
            if(d->state!=CS_SPECTATOR) drawrpgnotice(w, h);
            if(d->state!=CS_SPECTATOR) drawrpgchat(d, w, h);
            { extern int rpg_testforce; if(d->state!=CS_SPECTATOR || rpg_testforce) drawrpgparty(d, w, h); }
            if(d->state!=CS_SPECTATOR) { drawrpgtarget(w, h); drawrpgquest(w, h); drawrpgcursor(w, h); }
            if(cmode) cmode->drawhud(d, w, h);
        }

        glPopMatrix();
    }

    int clipconsole(int w, int h)
    {
        return (h*(1 + 1 + 10))/(4*10);
    }

    VARP(weapcrosshair, 0, 1, 1);
    VARP(teamcrosshair, 0, 1, 1);
    VARP(hitcrosshair, 0, 425, 1000);

    SVARP(crosshair_default, "dot");
    SVARP(crosshair_team, "teammate");
    SVARP(crosshair_chainsaw, "brace");
    SVARP(crosshair_slugshot, "bounds");
    SVARP(crosshair_mg, "quadc");
    SVARP(crosshair_launcher_rocket, "laun");
    SVARP(crosshair_sniper, "radar");
    SVARP(crosshair_flamejet, "eclipse");
    SVARP(crosshair_crossbow, "circ");
    SVARP(crosshair_launcher_grenade, "underc");
    SVARP(crosshair_healer, "sonic");
    SVARP(crosshair_mortar, "boundo");
    SVARP(crosshair_pistol, "dot");

    const char *getCrosshairName(int index)
    {
        switch(index)
        {
            default: 
            case 0:     return crosshair_default;               break; // default
            case 1:     return crosshair_team;                  break; // teammate
            case 2:     return crosshair_chainsaw;              break; // chainsaw
            case 3:     return crosshair_slugshot;              break; // Slugshot
            case 4:     return crosshair_mg;                    break; // MG
            case 5:     return crosshair_launcher_rocket;       break; // RocketL
            case 6:     return crosshair_sniper;                break; // Sniper
            case 7:     return crosshair_flamejet;              break; // FlameJet
            case 8:     return crosshair_crossbow;              break; // CrossBow
            case 9:     return crosshair_launcher_grenade;      break; // Grenadier
            case 10:    return crosshair_healer;                break; // Healer
            case 11:    return crosshair_mortar;                break; // Mortar
            case 12:    return crosshair_pistol;                break; // Pistol
        }
    }

    VARP(hidescopech, 0, 1, 1);

    int selectcrosshair(float &r, float &g, float &b, float &f)
    {
        fpsent *d = hudplayer();
        if(d->state==CS_SPECTATOR || d->state==CS_DEAD) return -1;
        if(d->state!=CS_ALIVE) return 0;
        int index = 0;
        if(!editmode && !m_insta)
        {
            float p = float(float(d->health)/float(d->maxhealth));
            r = 1.0f; g = p; b = p - ((d->maxhealth - d->health)*0.01);
        }
        if(d->gunwait) { /*r *= 0.5f; g *= 0.5f; b *= 0.5f;*/ f *= (game::mwaiti() && !zoom ? 0.5f : 1.f)*(game::mwaiti() && zoom ? game::mwaiti() : 1.f); }
        if(hidescopech && zoom && isscopedweap()) index = -1;
        else
        {
            if(weapcrosshair) index = d->hudgun+2;
            if(lasthit && lastmillis - lasthit < hitcrosshair) index *= -1;
        }
        if((m_teammode || m_oneteam) && teamcrosshair)
        {
            dynent *o = intersectclosest(d->o, worldpos, d);
            if(o && o->type==ENT_PLAYER && !((fpsent *)o)->isInfected() && weapons[d->hudgun].damage > 0 && 0 == strcmp(((fpsent *)o)->team, d->team))
            {
                index = 1;
                r = !strcmp(d->team, TEAM_0) ? 0 : 1;
                g = 0;
                b = !strcmp(d->team, TEAM_0) ? 1 : 0;
            }
        }
        return index;
    }

    void lighteffects(dynent *e, vec &color, vec &dir)
    {
        int irsm = hudplayer()->irsm;
        if ((e->type==ENT_PLAYER || e->type==ENT_AI) && irsm)
        {
            if(e->type==ENT_PLAYER && isteam(TEAM_0, ((fpsent*)e)->team))
            {
                color.z = max(float(irsm)/(float)WEAP(WEAP_SNIPER,attackdelay), 1.0f);
                color.y *= 1.0f-color.z;
                color.x = color.y;
            }
            else
            {
                color.x = max(float(irsm)/(float)WEAP(WEAP_SNIPER,attackdelay), 1.0f);
                color.y *= 1.0f-color.x;
                color.z = color.y;                
            }
        }
#if 0
        fpsent *d = (fpsent *)e;
        if(d->state!=CS_DEAD && d->quadmillis)
        {
            float t = 0.5f + 0.5f*sinf(2*M_PI*lastmillis/1000.0f);
            color.y = color.y*(1-t) + t;
        }
#endif
    }

    // any data written into this vector will get saved with the map data. Must take care to do own versioning, and endianess if applicable. Will not get called when loading maps from other games, so provide defaults.
    void writegamedata(vector<char> &extras) {}
    void readgamedata(vector<char> &extras) {}

    const char *savedconfig() { return "config/config.cfg"; }
    const char *restoreconfig() { return "config/restore.cfg"; }
    const char *defaultconfig() { return "data/defaults.cfg"; }
    const char *autoexec() { return "config/autoexec.cfg"; }

    void loadconfigs()
    {
        // Playtest round 2 (Oct 21, Ed's call): character select uses static
        // portrait images now, not live 3D model previews. The old boot-time
        // preload of the 4 player models (~22s on the VM) existed only for
        // those previews, so it is gone - the selected character's model
        // preloads at world entry via game::preload()/preloadplayermodel(),
        // and quest-giver NPC models warm in the same map-load preload
        // (src/fpsgame/render.cpp), behind the loading progress bar.
    }

    const char *getentname(dynent *d) // debugging helper function
    {
        return (d->type==ENT_PLAYER)? ((fpsent*)d)->name: "n/a";
    }

    //SVAR(curmaps, "");

    //void genmaplist()
    //{
    //    char *maplist = curmaps;
    //    string curmap;
    //    while (*maplist)
    //    {
    //        int len = 0;
    //        while (maplist[len] != ' ' && maplist[len] != '\0') len++;
    //        strncpy(curmap, maplist, len);
    //        curmap[len] = '\0';
    //        maplist += len;
    //        if (*maplist) maplist += 1;

    //        cgui->text("\fgmaps: ", 0xFFFFFF);
    //        conoutf("%s", curmap);
    //    }
    //}
    //COMMAND(genmaplist, "");
}

