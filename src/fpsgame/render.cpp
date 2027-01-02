#include "game.h"
#include "diaglog.h"
#include "engine.h"
#include "rpg/rpg.h"

extern int hiddenplayermeshes; // armor swap: defined in engine/rendermodel.cpp
extern int layerspawners; // MMO editor layer VAR (engine, world.cpp): show NPCs/mobs in edit mode

#if defined(WITH_BULLET) && WITH_BULLET
//extern vec ballPosition;
vec ballPosition (0,0,0);
#endif

namespace game
{
    vector<fpsent *> bestplayers;
    vector<const char *> bestteams;

    VARP(ragdoll, 0, 1, 1);
    VARP(ragdollmillis, 0, 10000, 300000);
    VARP(ragdollfade, 0, 1000, 300000);
    extern int playermodel;
    // Mining client state (Dec 29, protocol 291; client.cpp).
    // Declared here rather than game.h (server lane owns that file
    // this round); definitions in client.cpp.
    int rpg_gather_nodecount();
    bool rpg_gather_nodeinfo(int idx, int &id, float &x, float &y, float &z, float &yaw);
    int rpg_gather_nodecharges(int idx);
    bool rpg_gather_nodeactive(int idx);
    const char *rpg_gather_nodemodel(int idx);
    const char *rpg_gather_nodename(int idx);
    bool rpg_gather_mining(int cn, int &startms, int &durationms, int &nodeidx);
#ifdef _DEBUG
    VARP(forceplayermodels, 0, 0, 1);
    VARP(allplayermodels, 0, 0, 1);
#else
    static const int forceplayermodels = 0;
    static const int allplayermodels = 0;
#endif
    VARP(hidedead, 0, 0, 1);
    // Nameplates (Dec 13, Ed): character name on one line, clan name
    // under it, over every player's head (own included). V key and
    // Options > Graphics toggle it; off = no one's plate shows.
    // Persisted via VARP (config.cfg), default on.
    VARP(rpgnameplates, 0, 1, 1);

    // One nameplate (Dec 14, Ed): WoW-style, lines tight together --
    // name above, <clan> under it. Blue for everyone in the RPG
    // world and for your own battleground team; red only for the
    // battleground opposition. clan "" = name only.
    // Dec 29 (Ed: name + clan hard to read, washed out against
    // grass/buildings): the old plate was pale blue (0x6496FF) with
    // no outline at size 1.4/1.2, so it vanished over sky, grass
    // and pale walls. Now: saturated colors, a gold clan line that
    // separates from the name and from green/blue backdrops, larger
    // text, a black outline drawn by the particle text renderer
    // (renderparticles.cpp, Oswald Bold), and distance compensation
    // so the plate stays readable out to the particle-text range
    // instead of shrinking away past 45u.
    static void rpg_drawnameplate(fpsent *d, const char *name, const char *clan, int namecolor, int fade = 1)
    {
        if(!rpgnameplates) return;
        bool opposition = rpg::bgmap(getclientmap()) && d != player1 &&
            d->team[0] && player1->team[0] && strcmp(d->team, player1->team);
        int color = opposition ? 0xFF3B1F :
            (rpg::mapactive(getclientmap()) ? 0x2E9BFF : namecolor);
        int clancolor = opposition ? 0xFF8A70 : 0xFFCE54;
        vec pos = d->abovehead();
        // Dec 27: when camera collision pulls the lens inside/near the
        // player the fixed-size plate filled the screen (huge SCOUTLVL).
        // Skip plates closer than 14u to the camera and scale down
        // smoothly inside 45u so a near plate never dominates.
        float camd = camera1 ? camera1->o.dist(pos) : 999.0f;
        if(camd < 14.0f) return;
        // Own plate (Dec 29 proof): at follow-cam distance it floated
        // large and detached from the body (shoulder-cam framing puts
        // the model off the entity origin the plate anchors to),
        // overlapped other plates into garble, and showed through
        // glass panels. Smaller/lower did not attach it, so the own
        // plate is hidden; other players' plates are unchanged.
        // Ed verdict pending on gold clan + own plate (Dec 29).
        bool own = (d == player1);
        if(own) return;
        // Near: shrink as before. Far: grow with sqrt(distance) so
        // screen size falls off gently (full compensation would make
        // distant plates huge and overlapping); capped at 1.6x.
        float pscale = camd <= 45.0f ? clamp(camd/45.0f, 0.35f, 1.0f)
                                     : min(sqrtf(camd/45.0f), 1.6f);
        if(own) pscale *= 0.65f;
        float zoff = own ? -0.9f : 0.0f;
        if(clan && clan[0])
        {
            // Clan directly under the name (Dec 29 proof: the old
            // fixed 1.9u anchor gap left the clan line floating far
            // below the name). Anchor gap scales with the glyphs:
            // clan top sits just above the head, name one tight
            // line above it at every distance.
            defformatstring(clanline)("<%s>", clan);
            float clanz = -2.6f + zoff;
            particle_textcopy(vec(pos).add(vec(0, 0, clanz + 1.2f*pscale)), name, PART_TEXT, fade, color, 1.9f*pscale);
            particle_textcopy(vec(pos).add(vec(0, 0, clanz)), clanline, PART_TEXT, fade, clancolor, 1.55f*pscale);
        }
        else particle_textcopy(vec(pos).add(vec(0, 0, -1.6f + zoff)), name, PART_TEXT, fade, color, 1.9f*pscale); // Fortress Scout: plate read tiny/high on wall ahead; larger + closer to head
    }

    // TEST-ONLY (Dec 29): sample plates at 40/80/120u in front of
    // the camera so the readability proof can screenshot name+clan
    // against whatever backdrop the fixture map gives, through the
    // real draw path (colors, sizes, distance compensation).
    ICOMMAND(rpgtestnameplate, "", (),
    {
        if(!camera1) return;
        vec dir; vecfromyawpitch(camera1->yaw, 0, 1, 0, dir);
        vec right; vecfromyawpitch(camera1->yaw + 90, 0, 1, 0, right);
        float dists[3]; dists[0] = 40.0f; dists[1] = 80.0f; dists[2] = 120.0f;
        loopi(3)
        {
            fpsent fake;
            fake.o = vec(camera1->o).add(vec(dir).mul(dists[i])).add(vec(right).mul((i - 1)*22.0f));
            fake.o.z = camera1->o.z - 6.0f;
            fake.team[0] = '\0';
            rpg_drawnameplate(&fake, "WILDWIND77", "Broken Shield", 0x2E9BFF, 30000);
        }
        conoutf("rpgtestnameplate: plates at 40/80/120u");
    });

    vector<fpsent *> ragdolls;

    void saveragdoll(fpsent *d)
    {
        if(!d->ragdoll || !ragdollmillis || (!ragdollfade && lastmillis > d->lastpain + ragdollmillis)) return;
        fpsent *r = new fpsent(*d);
        r->lastupdate = ragdollfade && lastmillis > d->lastpain + max(ragdollmillis - ragdollfade, 0) ? lastmillis - max(ragdollmillis - ragdollfade, 0) : d->lastpain;
        r->edit = NULL;
        r->attackchan = r->idlechan = -1;
        ragdolls.add(r);
        d->ragdoll = NULL;
    }

    void clearragdolls()
    {
        ragdolls.deletecontents();
    }

    void moveragdolls()
    {
        loopv(ragdolls)
        {
            fpsent *d = ragdolls[i];
            if(lastmillis > d->lastupdate + ragdollmillis)
            {
                delete ragdolls.remove(i--);
                continue;
            }
            moveragdoll(d);
        }
    }

    void changedplayermodel()
    {
        if(player1->ragdoll) cleanragdoll(player1);
        loopv(ragdolls)
        {
            fpsent *d = ragdolls[i];
            if(!d->ragdoll) continue;
            if(!forceplayermodels)
            {
                const playermodelinfo *mdl = getplayermodelinfo(d->playermodel);
                if(mdl && (mdl->selectable || allplayermodels)) continue;
            }
            cleanragdoll(d);
        }
        loopv(players)
        {
            fpsent *d = players[i];
            if(d == player1 || !d->ragdoll) continue;
            if(!forceplayermodels)
            {
                const playermodelinfo *mdl = getplayermodelinfo(d->playermodel);
                if(mdl && (mdl->selectable || allplayermodels)) continue;
            }
            cleanragdoll(d);
        }
    }

    // --- Race/class wiring (Dec 17, Ed): any race, any class. ------
    // Class and race are derived from the MODEL DIR, not the
    // character DB: rpg::classforname reads the local DB
    // (archetype/model), which knows nothing about remote clients,
    // while d->playermodel is broadcast (N_RPG_APPEAR), so every
    // client derives the same class/race for every player from
    // mdl.ffa ("playermodels/<dir>"). Combo dirs keep the class as
    // the FIRST '_' token (ranger_male_elf, magi_male_dwarf,
    // warrior_male_ranger outfit) so outfit/race tokens later in
    // the name can never reclassify the character; legacy dirs map
    // wizard/sorceress -> Magi. Race is any later exact token
    // elf/forestelf or dwarf/mountaindwarf; no race token = Human
    // (legacy ranger_male/female, whose quiver is built into the
    // body mesh). Unknown class returns NULL and callers fail safe
    // (no quiver hide, no quiver attach).
    static bool rpg_tokenis(const char *tok, int len, const char *word)
    {
        int i = 0;
        for(; i < len && word[i]; i++)
        {
            char a = tok[i] >= 'A' && tok[i] <= 'Z' ? tok[i] + 32 : tok[i];
            if(a != word[i]) return false;
        }
        return i == len && !word[i];
    }
    static const char *rpg_modelbasename(const char *path)
    {
        if(!path) return "";
        const char *base = path;
        for(const char *p = path; *p; p++) if(*p == '/') base = p + 1;
        return base;
    }
    const char *rpg_classfrommodel(const char *path) // shared: game.h (client.cpp shop/spell fallback)
    {
        const char *base = rpg_modelbasename(path);
        int len = 0;
        while(base[len] && base[len] != '_') len++;
        if(rpg_tokenis(base, len, "ranger")) return "Ranger";
        if(rpg_tokenis(base, len, "warrior")) return "Warrior";
        if(rpg_tokenis(base, len, "magi") || rpg_tokenis(base, len, "wizard") ||
           rpg_tokenis(base, len, "sorceress")) return "Magi";
        return NULL;
    }
    static const char *rpg_racefrommodel(const char *path)
    {
        const char *base = rpg_modelbasename(path);
        for(const char *tok = base; *tok; )
        {
            int len = 0;
            while(tok[len] && tok[len] != '_') len++;
            if(rpg_tokenis(tok, len, "elf") || rpg_tokenis(tok, len, "forestelf")) return "elf";
            if(rpg_tokenis(tok, len, "dwarf") || rpg_tokenis(tok, len, "mountaindwarf")) return "dwarf";
            tok += len + (tok[len] == '_' ? 1 : 0);
        }
        return "human";
    }

    void preloadplayermodel()
    {
        diaglog("preloadplayermodel: entry");
        // RPG maps are third-person only, so the first-person hudgun set
        // (mdl->quad) is never drawn there - skip it (load-time fix, Oct 22).
        // The vwep (hand weapon) IS drawn in third person; keep it.
        bool rpgmap = rpg::mapactive(getincomingmapname());
        // Load-time fix (Nov 18, stdout.txt profiling): the armor preload
        // below used to queue EVERY item's attach (both sexes, all three
        // classes) - 37 models, ~30s of the ~60s load. Offline on the
        // RPG world map (rpg_01) the player can only wear their own
        // class's armor, so preload only that class + the player's sex.
        // Online the world is a shared MMO map now (Dec 13, Ed:
        // players visible), so multiplayer preloads every class/sex -
        // another player's armor must not load synchronously on first
        // sight. Battleground maps and unknown class do the same.
        bool bgmap = rpg::bgmap(getincomingmapname());
        const char *playerclass = NULL; // "Ranger"|"Warrior"|"Magi", NULL = unknown
        bool playermale = true;
        const playermodelinfo *pmi = getplayermodelinfo(playermodel);
        if(pmi && pmi->ffa && pmi->ffa[0])
        {
            // First-token derivation (Dec 17): strstr misclassified
            // combo/outfit dirs (warrior_male_ranger read as Ranger,
            // magi_* matched neither wizard nor sorceress).
            playerclass = rpg_classfrommodel(pmi->ffa);
            playermale = !strstr(pmi->ffa, "_female");
        }
        bool filterarmor = rpgmap && !bgmap && playerclass && !multiplayer(false);
        // Deferred preload (Dec 27, Ed 65s load): online/BG used to block
        // the loading screen on EVERY class/sex armor attach + weapon
        // (~150 models) so another player could never hitch on first
        // sight. Now only the player's own class/sex (what they spawn
        // wearing/holding) blocks the load; the rest warm in 4ms slices
        // after spawn (pumpdeferredpreloads). A piece rendered before
        // its slice still loads synchronously on demand, so the worst
        // case is the old one-piece hitch in the first seconds, not a
        // minute on the loading screen for everyone. Unknown class
        // keeps the old all-immediate behavior (cannot tell own from
        // other). Offline filterarmor already queues only own.
        const char *playerrace = (pmi && pmi->ffa && pmi->ffa[0]) ? rpg_racefrommodel(pmi->ffa) : NULL;
        bool deferothers = rpgmap && playerclass && !filterarmor;
        // Shoulder (Nov 16, Ed: shoulders replace the visible cape):
        // the pauldron pair is preloaded by the data-driven loop below
        // (it reads every item's attach path), so no explicit preload
        // is needed here. The cape is stats-only now and renders nothing,
        // so it is no longer preloaded either.
        // Armor attach preload (Nov 11, Ed's equip-freeze fix): the
        // armor attach models were NOT preloaded, so the first equip of
        // each piece loaded its IQM + textures synchronously in the
        // render thread (~3s freeze per piece). Queue every attach path
        // in the item table here, so the cost lands on the loading
        // screen (with progress) instead. Boots split into _l/_r, same
        // as the render code. Data-driven: when Warrior mail / Magi
        // cloth gain attach models, they preload automatically with no
        // code change. RPG maps only (attaches never render on FPS
        // maps). The shoulder pauldron preloads here the same way.
        if(rpgmap)
        {
            // Ranger quiver attaches (Dec 17): Elf/Dwarf Rangers wear
            // the static quiver at tag_quiver; preload both so the
            // first Ranger met does not hitch. Human Ranger keeps
            // the built-in body quiver mesh, no attach to preload.
            // Dec 28 load: only the player's own quiver blocks load;
            // the other race's streams in (priority 1).
            if(playerclass && !strcmp(playerclass, "Ranger") && playerrace && !strcmp(playerrace, "elf"))
                preloadmodel("playermodels/attachments/quiver/elf");
            else preloadmodeldeferred("playermodels/attachments/quiver/elf", 1);
            if(playerclass && !strcmp(playerclass, "Ranger") && playerrace && !strcmp(playerrace, "dwarf"))
                preloadmodel("playermodels/attachments/quiver/dwarf");
            else preloadmodeldeferred("playermodels/attachments/quiver/dwarf", 1);
            // Race/class armor attaches (Dec 17, Ed approved wiring):
            // cross-combo armor paths come from rpg::equippedattach,
            // not item ss_item_attach lines, so the data-driven loop
            // below never queues them. Preload all six combos (both
            // sexes) like the quivers: another player's armor must not
            // load synchronously on first sight in the shared world.
            {
                static const char *rccombos[6] = { "elf-ranger", "elf-warrior",
                    "human-warrior", "human-magi", "dwarf-ranger", "dwarf-magi" };
                static const char *rcraces[6] = { "elf", "elf", "human", "human", "dwarf", "dwarf" };
                static const char *rcclasses[6] = { "Ranger", "Warrior", "Warrior", "Magi", "Ranger", "Magi" };
                loopi(6) loopj(2)
                {
                    const char *sex = j ? "female" : "male";
                    bool dwarf = i >= 4, human = i == 2 || i == 3;
                    const char *variant = dwarf ? "02" : "01";
                    bool owncombo = playerclass && playerrace &&
                        !strcmp(rcraces[i], playerrace) && !strcmp(rcclasses[i], playerclass) &&
                        ((j != 0) != playermale);
                    // Dec 28: own combo blocks load, other combos stream.
                    bool deferrc = playerclass && !owncombo;
                    string rcpath;
                    // Human head armor is stat-only (equippedattach sends
                    // no head path for Humans): never preload its shell.
                    if(!human)
                    {
                        formatstring(rcpath)("playermodels/attachments/armor/raceclass/%s/%s/head/%s", rccombos[i], sex, variant);
                        if(deferrc) preloadmodeldeferred(rcpath, 1); else preloadmodel(rcpath);
                    }
                    formatstring(rcpath)("playermodels/attachments/armor/raceclass/%s/%s/torso/%s", rccombos[i], sex, variant);
                    if(deferrc) preloadmodeldeferred(rcpath, 1); else preloadmodel(rcpath);
                    if(!human)
                    {
                        formatstring(rcpath)("playermodels/attachments/armor/raceclass/%s/%s/legs/%s", rccombos[i], sex, variant);
                        if(deferrc) preloadmodeldeferred(rcpath, 1); else preloadmodel(rcpath);
                    }
                    formatstring(rcpath)("playermodels/attachments/armor/raceclass/%s/%s/feet/%s_l", rccombos[i], sex, variant);
                    if(deferrc) preloadmodeldeferred(rcpath, 1); else preloadmodel(rcpath);
                    formatstring(rcpath)("playermodels/attachments/armor/raceclass/%s/%s/feet/%s_r", rccombos[i], sex, variant);
                    if(deferrc) preloadmodeldeferred(rcpath, 1); else preloadmodel(rcpath);
                }
                // Shoulders are stat-only (Dec 18): no shoulder attach
                // ever renders, so do not preload the dwarf pauldrons.
            }
            loopi(rpg::itemcount())
            {
                const rpg::itemdef &def = rpg::item(i);
                // Armor attach (female default) and male variant (.132):
                // boots split into _l/_r, same as the render code.
                // When filterarmor is set (offline RPG world, known class),
                // skip other classes' armor (armorclass gate) and preload
                // only the player's sex variant; otherwise both variants.
                if(filterarmor && def.armorclass && def.armorclass[0] && strcmp(def.armorclass, playerclass)) continue;
                // Shoulder attaches are stat-only and never render.
                if(def.slot == rpg::SLOT_SHOULDER) continue;
                const char *attaches[2];
                bool attachmale[2] = { false, false };
                int nattach = 0;
                if(filterarmor)
                {
                    const char *a = (playermale && def.attach_male && def.attach_male[0]) ? def.attach_male : def.attach;
                    if(a && a[0]) { attaches[nattach] = a; attachmale[nattach++] = playermale; }
                }
                else
                {
                    if(def.attach && def.attach[0]) { attaches[nattach] = def.attach; attachmale[nattach++] = false; }
                    if(def.attach_male && def.attach_male[0]) { attaches[nattach] = def.attach_male; attachmale[nattach++] = true; }
                }
                bool ownclass = !def.armorclass || !def.armorclass[0] ||
                    (playerclass && !strcmp(def.armorclass, playerclass));
                loopj(nattach)
                {
                    const char *apath = attaches[j];
                    // Single-variant attaches serve both sexes; only defer
                    // when a sex-specific variant exists for the other sex.
                    bool sexspecific = def.attach && def.attach[0] && def.attach_male && def.attach_male[0];
                    bool own = ownclass && (!sexspecific || attachmale[j] == playermale);
                    // Dec 28 load: NO item armor tier blocks the loading
                    // screen any more. Scout flush was 89-101 models /
                    // 19-36s, most of it every own-class tier (8 tiers x
                    // slots) the player is not wearing. Own class/sex
                    // streams first (priority 3, equipped piece warms
                    // in the first seconds; first frame before that
                    // loads it synchronously as before), other
                    // class/sex last (priority 0). Unknown class keeps
                    // the old immediate behavior.
                    int deferprio = own ? 3 : 0;
                    bool deferitem = playerclass != NULL;
                    if(def.slot == rpg::SLOT_FEET)
                    {
                        defformatstring(bootl)("%s_l", apath);
                        defformatstring(bootr)("%s_r", apath);
                        diaglog("preloadplayermodel: loading armor attach '%s'", bootl);
                        if(deferitem) preloadmodeldeferred(bootl, deferprio); else preloadmodel(bootl);
                        diaglog("preloadplayermodel: loading armor attach '%s'", bootr);
                        if(deferitem) preloadmodeldeferred(bootr, deferprio); else preloadmodel(bootr);
                    }
                    else
                    {
                        diaglog("preloadplayermodel: loading armor attach '%s'", apath);
                        if(deferitem) preloadmodeldeferred(apath, deferprio); else preloadmodel(apath);
                    }
                }
                // Weapon model (vwep, .132): the RPG item's hand weapon
                // path. Same first-equip hitch as armor had; preload it
                // here so the cost lands on the loading screen. When
                // filterarmor is set, only the player's class weapons
                // (weaponcat gate); uncategorized weapons preload always.
                if(def.vwep && def.vwep[0])
                {
                    bool vwepok = true;
                    if((filterarmor || deferothers) && def.weaponcat && def.weaponcat[0])
                    {
                        if(!strcmp(playerclass, "Ranger"))
                            vwepok = !strcmp(def.weaponcat, "bow") || !strcmp(def.weaponcat, "crossbow");
                        else if(!strcmp(playerclass, "Warrior"))
                            vwepok = !strcmp(def.weaponcat, "mace") || !strcmp(def.weaponcat, "axe") || !strcmp(def.weaponcat, "sword");
                        else if(!strcmp(playerclass, "Magi"))
                            vwepok = !strcmp(def.weaponcat, "staff") || !strcmp(def.weaponcat, "wand") || !strcmp(def.weaponcat, "orb");
                    }
                    // Dec 28: weapons stream too (own class priority 3).
                    if(playerclass)
                        preloadmodeldeferred(def.vwep, vwepok ? 3 : 0);
                    else if(vwepok)
                    {
                        diaglog("preloadplayermodel: loading weapon '%s'", def.vwep);
                        preloadmodel(def.vwep);
                    }
                }
            }
        }
        loopi(NUMPLAYERMODELS)
        {
            const playermodelinfo *mdl = getplayermodelinfo(i);
            if(!mdl) break;
            // Battlegrounds queue-freeze fix (Oct 31): in a solo local game
            // multiplayer() is false, so the old guard skipped every model
            // but the player's own — but battleground bots spawn with random
            // selectable models, and their first rendered frame then loaded
            // those bodies + vweps synchronously and froze the RPG world
            // for ~10s at fill time. On RPG maps (rpg_01, krpg,
            // ctf_twinkeeps_b1), warm all selectable models at map entry
            // so the cost lands on the loading screen (with progress)
            // instead. This used to skip other models on the RPG world
            // map because it was solo; since Dec 13 (Ed) the world is a
            // shared MMO map with players visible, so their bodies must
            // be warm too or the first player met freezes the frame.
            // FPS solo maps keep the old behavior.
            if(i != playermodel && ((!multiplayer(false) && !rpgmap) || forceplayermodels || (!mdl->selectable && !allplayermodels))) continue;
            diaglog("preloadplayermodel: model i=%d ffa='%s' vwep='%s'", i, mdl->ffa ? mdl->ffa : "", mdl->vwep ? mdl->vwep : "");
            // Dec 28 load: only the player's own body blocks the
            // loading screen on RPG maps. Other selectable bodies
            // (battleground bots, other players) stream in at
            // priority 2 during the arrival grace/countdown; a body
            // rendered before its slice loads synchronously as before.
            bool deferbody = rpgmap && i != playermodel;
            if(m_teammode)
            {
                diaglog("preloadplayermodel: model i=%d loading blueteam '%s'", i, mdl->blueteam ? mdl->blueteam : "");
                if(deferbody) preloadmodeldeferred(mdl->blueteam, 2); else preloadmodel(mdl->blueteam);
                diaglog("preloadplayermodel: model i=%d loading redteam '%s'", i, mdl->redteam ? mdl->redteam : "");
                if(deferbody) preloadmodeldeferred(mdl->redteam, 2); else preloadmodel(mdl->redteam);
            }
            else
            {
                diaglog("preloadplayermodel: model i=%d loading ffa '%s'", i, mdl->ffa ? mdl->ffa : "");
                if(deferbody) preloadmodeldeferred(mdl->ffa, 2); else preloadmodel(mdl->ffa);
            }
            if(mdl->vwep)
            {
                diaglog("preloadplayermodel: model i=%d loading vwep '%s'", i, mdl->vwep);
                if(deferbody) preloadmodeldeferred(mdl->vwep, 1); else preloadmodel(mdl->vwep);
            }
            if(mdl->quad && !rpgmap)
            {
                diaglog("preloadplayermodel: model i=%d loading quad '%s'", i, mdl->quad);
                preloadmodel(mdl->quad);
            }
            loopj(3) if(mdl->armour[j])
            {
                diaglog("preloadplayermodel: model i=%d loading armour[%d] '%s'", i, j, mdl->armour[j]);
                if(deferbody) preloadmodeldeferred(mdl->armour[j], 1); else preloadmodel(mdl->armour[j]);
            }
            diaglog("preloadplayermodel: model i=%d done", i);
        }
        diaglog("preloadplayermodel: exit");
        ::monster::preloadMonsters();
    }

    VAR(testquad, 0, 0, 1);
    VAR(testarmour, 0, 0, 1);
    VAR(testteam, 0, 0, 3);

    // --- SHARED PvP weapon glow (Oct 31, Ed's call): ONE signature glow on
    // every PvP weapon so players recognize PvP gear from afar. Single
    // color constant: change it here and every PvP weapon changes with it.
    // Amber/gold, tuned to read at distance: a generous light radius plus a
    // large glow sprite at the tip (the light alone stops at its radius;
    // the sprite is visible from anywhere in view).
    static const int PVPGLOW_COLOR = 0xFFB832; // amber/gold
    static const float PVPGLOW_LIGHT_RADIUS = 32;
    static const float PVPGLOW_SPRITE_SIZE = 3.0f;

    static vec pvpglowcolorvec()
    {
        return vec(float((PVPGLOW_COLOR >> 16) & 0xFF), float((PVPGLOW_COLOR >> 8) & 0xFF), float(PVPGLOW_COLOR & 0xFF)).div(255.0f);
    }

    // Spawn one frame of glow at a weapon tip. Called every frame from the
    // stored tip position (same one-frame-stale pattern as d->muzzle: the
    // tag is read during batched rendering, so the position is consumed on
    // the next frame — invisible at 60fps). The dynlight is re-added each
    // frame with a 100ms fade, which is what makes it steady instead of
    // flashing; the glow sprite and flame particles overlap across frames
    // the same way.
    static void spawnpvpglow(const vec &tip)
    {
        vec color = pvpglowcolorvec();
        adddynlight(tip, PVPGLOW_LIGHT_RADIUS, color, 100, 0, 0, PVPGLOW_LIGHT_RADIUS, color);
        particle_splash(PART_GLOW, 1, 100, tip, PVPGLOW_COLOR, PVPGLOW_SPRITE_SIZE, 2, 0);
        regular_particle_flame(PART_FLAME, tip, 1.2f, 2.5f, PVPGLOW_COLOR, 2, 2.0f, 200.0f, 600.0f, -15);
    }

    void renderplayer(fpsent *d, const playermodelinfo &mdl, int team, float fade, bool mainpass)
    {
        static int diag_rp_calls = 0;
        bool diag_rp_log = diag_rp_calls < 20;
        if(diag_rp_log) diaglog("renderplayer: call #%d clientnum=%d state=%d", diag_rp_calls, d->clientnum, (int)d->state);
        diag_rp_calls++;
        ASSERT(d->gunselect >= 0 && d->gunselect < NUMWEAPS);
        // PvP glow: consume last frame's stored tip position before the
        // readout below re-arms it (same pattern as d->muzzle).
        if(mainpass && d->pvpglowpos.x >= 0) spawnpvpglow(d->pvpglowpos);
        int lastaction = d->lastaction,
            hold = mdl.vwep || d->gunselect==WEAP_PISTOL ? 0
                                                         : clamp<int, int>(ANIM_HOLD1+d->gunselect, ANIM_HOLD1, ANIM_HOLD7)|ANIM_LOOP,
            attack = clamp<int, int>(ANIM_ATTACK1+d->gunselect, ANIM_ATTACK1, ANIM_ATTACK7),
            delay = mdl.vwep ? 300 : weapons[d->gunselect].attackdelay+50;
        // RPG Warrior guard (Dec 3 playtest): mdl.vwep forces hold=0
        // above, so the dwarf never plays "hold 1" (CombatIdle1H01,
        // blade up) and stands in Idle01 (blade straight down).
        // Restore the guard for armed Warriors on RPG maps; the
        // attack/taunt overrides below still take precedence.
        if(rpg::mapactive(getclientmap()) && mdl.vwep && d->state==CS_ALIVE)
        {
            char arch[32];
            if(rpg::classforname(d->name, arch, sizeof(arch)) && !strcmp(arch, "Warrior"))
                hold = ANIM_HOLD1|ANIM_LOOP;
        }
        // Attack anim window (Dec 19, Ed .210 notes 3+7): slot 6 is BOTH
        // the Ranger bow draw and Warrior Shield Smash. The old blanket
        // 2000ms window for slot 6 held the shield clip's end pose frozen
        // for ~1.5s after its 0.46s motion (Ed: "holds shield up doesn't
        // move"), while the Human bow clip (103f @ 20 = 5.15s) never
        // reached its release inside 2s (damage landed before the draw).
        // Bow clip is now Load+Release 62f @ 75 = 0.83s and shield bash
        // 55f @ 75 = 0.73s; size the window to the clip, by class.
        if(rpg::mapactive(getclientmap()) && d == player1)
        {
            const char *rpgcls = mdl.ffa ? rpg_classfrommodel(mdl.ffa) : NULL;
            if(rpgcls && !strcmp(rpgcls, "Ranger") && d->lastattackgun == 6)
                delay = 900;
            else if(rpgcls && !strcmp(rpgcls, "Warrior"))
                delay = 800;
        }

        // --- RPG: Shattered Shield (additive, Oct 22; RPG maps only) ---
        // 1) Ability anim slots: the N_RPG_CD handler forces lastattackgun to
        //    the cast's anim slot (bow-draw = attack 7 for Arrow Shot / Venom
        //    Shot). Honor it for the BODY attack anim so the ranger actually
        //    draws the bow; other casts set lastattackgun = gunselect, so this
        //    is a no-op for them.
        // 2) Swing priority: the warrior fights in bite range, and the pain
        //    flinch (jump-start clip) was overriding every swing, reading as
        //    "attack plays the jump animation". While a fresh attack swing is
        //    active, defer the flinch (it still shows after the swing; damage
        //    sound + vignette are untouched).
        bool rpgattackwin = false;
        if(rpg::mapactive(getclientmap()) && d->state==CS_ALIVE && !intermission &&
           lastaction && lastmillis-lastaction < delay)
        {
            rpgattackwin = true;
            if(d == player1)
                attack = clamp<int, int>(ANIM_ATTACK1+d->lastattackgun, ANIM_ATTACK1, ANIM_ATTACK7);
        }
        int showpain = d->lastpain;
        // v0.1.12 fix 10 (Ed): on RPG maps, never play the pain/flinch anim --
        // the character just takes the hit and keeps fighting.
        if(rpg::mapactive(getclientmap())) showpain = 0;
        else if(rpgattackwin && attack >= ANIM_ATTACK1 && attack <= ANIM_ATTACK7 &&
           showpain >= lastaction && lastmillis-showpain < 300)
            showpain = 0;

        //Zombies use attack indexes based on the zombie class
        if(d->isInfected())
        {
            const playerclassinfo &info = ::game::getplayerclassinfo(d);
            loopi(WEAPONS_PER_CLASS)
            {
                if(info.weap[i] == d->gunselect)
                {
                    hold = clamp<int, int>(ANIM_HOLD1+d->gunselect, ANIM_HOLD1, ANIM_HOLD7)|ANIM_LOOP;
                    attack = clamp<int, int>(ANIM_ATTACK1+d->gunselect, ANIM_ATTACK1, ANIM_ATTACK7);
                    break;
                }
            }
        }

        if(intermission && d->state!=CS_DEAD)
        {
            lastaction = 0;
            hold = attack = ANIM_LOSE|ANIM_LOOP;
            delay = 0;
            if(m_teammode ? bestteams.htfind(d->team)>=0 : bestplayers.find(d)>=0) hold = attack = ANIM_WIN|ANIM_LOOP;
        }
        else if(d->state==CS_ALIVE && d->lasttaunt && lastmillis-d->lasttaunt<1000 && lastmillis-d->lastaction>delay)
        {
            lastaction = d->lasttaunt;
            hold = attack = ANIM_TAUNT;
            delay = 1000;
        }
        // Mining swing (Dec 29, protocol 291; fixed Dec 31, Ed
        // playtest): while N_RPG_GATHERACT says this client is
        // channeling a vein, loop the 1H swing at a steady cadence
        // for the whole channel, local and remote alike. This must
        // NOT use ANIM_ATTACK1: attack slots are class clips (Ranger
        // attack 1 = bow release, Magi attack 1 = spell cast, only
        // Warrior attack 1 is a sword swing), so a mining Ranger or
        // Magi held the pickaxe across the body with no swing.
        // ANIM_GATHER is mapped in every combo anims.cfg to that
        // race/sex sword-swing clip, speed-sized to fill the 850ms
        // cadence so it never clamps frozen between swings.
        // lastaction is re-based each frame to the current swing's
        // start so renderclient's attack window never lapses into
        // hold/idle between swings. The pickaxe vwep override below
        // keys off the same flag and restores itself the frame the
        // channel ends (server end act or local expiry) -- the
        // equipped-weapon cache (rpg::vwepfor) is never touched.
        int gatherstart = 0, gatherdur = 0, gathernode = -1;
        bool gathering = d->state==CS_ALIVE && !intermission && rpg::mapactive(getclientmap()) &&
            rpg_gather_mining(d->clientnum, gatherstart, gatherdur, gathernode);
        if(gathering)
        {
            static const int GATHER_SWINGMS = 850;
            attack = ANIM_GATHER;
            delay = GATHER_SWINGMS;
            lastaction = lastmillis - ((lastmillis - gatherstart) % GATHER_SWINGMS);
            showpain = 0;
        }
        // Body model name first (moved up from below the attaches,
        // Dec 17): the weapon tag choice and the quiver class/race
        // derivation need it before the attach list is built.
        const char *mdlname = mdl.ffa;
        switch(testteam ? testteam-1 : team)
        {
            case 1: mdlname = mdl.blueteam; break;
            case 2: mdlname = mdl.redteam; break;
        }
        // Quiver class/race from the model dir (see helpers above):
        // works for remote clients, unlike the DB-backed
        // rpg::classforname. NULL class = unknown, fail safe.
        const char *rpgclass = rpg::mapactive(getclientmap()) ? rpg_classfrommodel(mdlname) : NULL;
        const char *rpgrace = rpgclass ? rpg_racefrommodel(mdlname) : NULL;
        modelattach a[16]; // 13 entries max (weapon, tip, powerup, shield, shoulder, offhand, quiver, muzzle, helm, torso, legs, boot_l, boot_r) + terminator + headroom
        // v0.1.16: Revelade FPS vweps removed (Ed). Vweps organized by class:
        // ranger/bow, warrior/mace, magi/ (empty, for future staff). The array
        // is sized for the weapon slots; unused slots fall back to the first
        // entry. New class vweps go in their class folder.
        static const char * const vweps[] = {"playermodels/vwep/ranger/bow/01", "playermodels/vwep/warrior/mace/01", "playermodels/vwep/stick"};
        int ai = 0;
        // --- RPG: Shattered Shield inventory (milestone step 4, additive; see src/rpg) ---
        // An equipped RPG weapon is always shown (even with fists selected, the normal RPG state).
        const char *rpgvwep = rpg::mapactive(getclientmap()) ? rpg::vwepfor(d->clientnum) : NULL;
        if((gathering || (((rpgvwep && rpgvwep[0]) || !mdl.vwep || d->gunselect!=WEAP_FIST) && d->gunselect<=WEAP_PISTOL)) && !d->isInfected())
        {
            int vanim = ANIM_VWEP_IDLE|ANIM_LOOP, vtime = 0;
            if(gathering || (lastaction && d->lastattackgun==d->gunselect && lastmillis < lastaction + delay))
            {
                vanim = ANIM_VWEP_SHOOT;
                vtime = lastaction;
            }
            // Mining (Dec 29; tag fixed Dec 31, Ed playtest): the
            // pickaxe replaces the equipped weapon for the channel
            // only. The pickaxe model is built in the sword vwep
            // frame (grip at origin, head/tip +Y -- see its iqm.cfg),
            // so it must ride tag_swordhand like a sword; the tag
            // choice below forces that while gathering. Landing it
            // on tag_mainhand (the old path-substring result) held
            // it horizontally across the body. Restore is automatic:
            // gathering goes false at channel end and the equipped
            // rpgvwep path takes over again next frame.
            // RPG vwep (computed above) overrides the model default; falls back to model/gun vwep.
            const char *vweppath = gathering ? "playermodels/vwep/pickaxe" :
                rpgvwep && rpgvwep[0] ? rpgvwep : (mdl.vwep ? mdl.vwep : vweps[
                d->gunselect + (d->gunselect == WEAP_FIST && d->ammo[d->gunselect] < 1 ? sizeof(vweps)/sizeof(vweps[0]) - 1 : 0)
            ]);
            // Hand choice (Dec 17, Ed): bow in the LEFT hand, draw
            // right, every race; sword/staff in the right hand.
            // Combo models define tag_bowhand (left) and
            // tag_mainhand (right); a bow vwep ("/bow/" in its path)
            // attaches at tag_bowhand, anything else at
            // tag_mainhand. Old/NPC models define neither, so fall
            // back to tag_weapon when the chosen tag is missing --
            // link() silently skips a missing tag and the weapon
            // must never vanish. loadmodel is the same cached load
            // renderclient does below; NULL also falls back.
            const char *weapontag = "tag_weapon";
            // Applies to the model-default vwep too (Dec 17 2026):
            // an unequipped Human Warrior default sword hung in the
            // left (bow) hand and an Elf Ranger default bow would
            // sit in the draw hand without this.
            if(vweppath && vweppath[0])
            {
                // Staff rides its own animated tag (Dec 18, Ed: held
                // like the Elf on every race). Sword/mace ride
                // tag_swordhand (Dec 18, Ed: standardize like the
                // Dwarf Warrior -- Elf/Human animated tags hold the
                // Dwarf idle blade-down axes, attack clips preserve
                // the swing; Dwarf has no such tag and falls back
                // to tag_mainhand = its keyframed tag_weapon).
                const char *wanttag = gathering ? "tag_swordhand" :
                                      strstr(vweppath, "/bow/") ? "tag_bowhand" :
                                      strstr(vweppath, "/staff/") ? "tag_staffhand" :
                                      (strstr(vweppath, "/sword/") || strstr(vweppath, "/mace/")) ? "tag_swordhand" : "tag_mainhand";
                model *bodymdl = mdlname ? loadmodel(mdlname) : NULL;
                if(bodymdl && bodymdl->hastag(wanttag)) weapontag = wanttag;
                // Dwarf combos define no tag_swordhand: their
                // tag_mainhand aliases the keyframed tag_weapon the
                // sword clips animate, so the pickaxe swings there.
                else if(gathering && bodymdl && bodymdl->hastag("tag_mainhand")) weapontag = "tag_mainhand";
            }
            a[ai++] = modelattach(weapontag, vweppath, vanim, vtime);
            // PvP glow readout: MUST come after the tag_weapon attach above.
            // link() recurses into already-linked parts, so this entry finds
            // tag_tip inside the just-attached vwep and records its world
            // position (same mechanism as tag_muzzle, one level deeper).
            // A vwep without tag_tip leaves the sentinel untouched: no glow.
            if(mainpass && !gathering && rpgvwep && rpgvwep[0] && rpg::vwep_has_pvpglow(rpgvwep))
            {
                d->pvpglowpos = vec(-1, -1, -1);
                a[ai++] = modelattach("tag_tip", &d->pvpglowpos);
            }
        }
        // --- Shoulder (Nov 16, Ed: shoulders replace the visible cape)
        // --- The pauldron pair (base for shoulder designs) is a rigid
        // static model baked in spine_03-local space (see
        // packages/models/playermodels/attachments/shoulder/01/iqm.cfg).
        // The tag is defined with IDENTITY offset in each player model's
        // iqm.cfg (spine_03); any offset would shift the pauldrons off
        // the shoulders. Default anim (-1): the shoulders have no frames,
        // so they render in bind pose at the animated spine tag - the
        // same static-attach pattern as the bow vwep. Gated on an
        // equipped shoulder item (rpg::shoulderfor, filled by N_RPG_ARMOR
        // with slot SLOT_SHOULDER): a character with no shoulder item
        // equipped renders no pauldrons. Fail-safe: link() returns false
        // when tag_shoulder is missing and the entry is skipped with the
        // body still rendering; a missing shoulder file is skipped the
        // same way by rendermodel.
        // The cape is stats-only now (Nov 16, Ed): it still equips to
        // SLOT_CAPE and gives its stats, but no cape model is attached,
        // so nothing renders. The cape and the shoulders can be worn at
        // the same time (more stat options).
        if(rpg::mapactive(getclientmap()))
        {
            const char *shoulder = rpg::shoulderfor(d->clientnum);
            if(shoulder && shoulder[0]) a[ai++] = modelattach("tag_shoulder", shoulder);
            // --- Off hand (Nov 15, Ed: "an off hand") --- Magi orb /
            // Warrior shield, attached to tag_offhand on the left hand.
            // Same pattern as the shoulder: gated on an equipped off-hand
            // item (rpg::offhandfor, filled by N_RPG_ARMOR with slot
            // SLOT_OFFHAND); a character with nothing equipped renders
            // no off-hand item. Fail-safe: link() returns false when
            // tag_offhand is missing and the entry is skipped.
            const char *offhand = rpg::offhandfor(d->clientnum);
            // Spellbook rides its own animated tag (Dec 18, Ed: held
            // like the Elf on every race). Shields ride
            // tag_shieldhand (Dec 18, Ed: standardize like the
            // Dwarf -- disc outboard on the forearm, face outward;
            // Dwarf falls back to its keyframed tag_offhand).
            if(offhand && offhand[0])
            {
                const char *offtag = "tag_offhand";
                const char *wantoff = strstr(offhand, "/book") ? "tag_bookhand" :
                                      strstr(offhand, "/shield/") ? "tag_shieldhand" : NULL;
                if(wantoff)
                {
                    model *bodymdl = mdlname ? loadmodel(mdlname) : NULL;
                    if(bodymdl && bodymdl->hastag(wantoff)) offtag = wantoff;
                }
                a[ai++] = modelattach(offtag, offhand);
            }
            // --- Quiver (Dec 17, Ed): Ranger class only, every
            // race; opening faces the right (draw) shoulder. Elf
            // and Dwarf bodies have no quiver mesh, so the static
            // attach rides tag_quiver (chest bone, identity offset
            // in the combo iqm.cfg; geometry baked chest-local).
            // Human Ranger keeps the built-in Quiver body mesh (no
            // attach); Warrior/Magi get neither -- the built-in
            // mesh is hidden by bit 32 below. Fail-safe: link()
            // skips the entry when tag_quiver is missing.
            if(rpgclass && !strcmp(rpgclass, "Ranger") && rpgrace && strcmp(rpgrace, "human"))
                a[ai++] = modelattach("tag_quiver", !strcmp(rpgrace, "dwarf") ?
                    "playermodels/attachments/quiver/dwarf" :
                    "playermodels/attachments/quiver/elf");
        }
        // --- RPG armor (class-based, .132): attach equipped armor pieces
        // to body tags and hide the body meshes underneath. The server
        // sends each client's equipped armor attach path per slot via
        // N_RPG_ARMOR (rpg::equippedattach reads the item's
        // ss_item_attach, with the male variant for the Magi cloth set
        // and enhbase resolution for enhanced pieces); the client caches
        // it in armorfor(). The tag and hide bits come from the SLOT,
        // not the item name or the model dir, so new armor needs only an
        // ss_item_attach line and new character models need nothing.
        // Class enforcement is in the equip gate (armorclass); the render
        // code never checks class. Boots split into _l/_r, same as the
        // preload. Hidden bits: Body_Torso=2, Body_Legs=4, Body_Feet=8,
        // Hair=16 (see hiddenmeshbit in engine/skelmodel.h). HEAD hides
        // the Hair only (full-face helm; hiding Body_Head would leave
        // floating eyes since Eyes is a separate mesh). Works for every
        // client, not just player1: the server broadcasts armor for all
        // clients, so other players and bots render their armor too.
        // Boot paths must outlive the loop: modelattach keeps the pointer.
        hiddenplayermeshes = 0;
        // Quiver hide (Dec 17): the Human body's built-in Quiver
        // mesh shows only for Ranger; Warrior/Magi hide it (bit
        // 32, hiddenmeshbit in engine/skelmodel.h). Unknown class
        // leaves it visible (fail safe, legacy behavior). Set
        // after the reset above, same as the armor bits below.
        if(rpgclass && strcmp(rpgclass, "Ranger")) hiddenplayermeshes |= 32;
        // Boot path buffers live in THIS scope, not the if block below:
        // modelattach keeps the raw pointer and renderclient runs after
        // the block closes (Dec 13 crash suspect: dangling bootl/bootr
        // handed loadmodel() garbage stack bytes every frame).
        string bootl, bootr;
        if(rpg::mapactive(getclientmap()))
        {
            static const struct { int slot; const char *tag; int hidden; } armorslots[] =
            {
                { rpg::SLOT_HEAD,  "tag_helm",   16 },
                { rpg::SLOT_TORSO, "tag_torso",  2|64 }, // torso+arms swap (Dec 19)
                { rpg::SLOT_LEGS,  "tag_legs",   4 },
                { rpg::SLOT_FEET,  "tag_boot_l", 8 },
                { rpg::SLOT_FEET,  "tag_boot_r", 8 },
            };
            loopi(sizeof(armorslots)/sizeof(armorslots[0]))
            {
                const char *path = rpg::armorfor(d->clientnum, armorslots[i].slot);
                if(!path || !path[0]) continue;
                if(armorslots[i].slot == rpg::SLOT_FEET)
                {
                    if(!strcmp(armorslots[i].tag, "tag_boot_l"))
                    {
                        formatstring(bootl)("%s_l", path);
                        a[ai++] = modelattach(armorslots[i].tag, bootl);
                    }
                    else
                    {
                        formatstring(bootr)("%s_r", path);
                        a[ai++] = modelattach(armorslots[i].tag, bootr);
                    }
                }
                else a[ai++] = modelattach(armorslots[i].tag, path);
                hiddenplayermeshes |= armorslots[i].hidden;
            }
        }
        if(d->state==CS_ALIVE)
        {
            if((testquad || d->quadmillis) && mdl.quad)
                a[ai++] = modelattach("tag_powerup", mdl.quad, ANIM_POWERUP|ANIM_LOOP, 0);
            if(testarmour || d->armour)
            {
                int type = clamp(d->armourtype, (int)A_BLUE, (int)A_YELLOW);
                if(mdl.armour[type])
                    a[ai++] = modelattach("tag_shield", mdl.armour[type], ANIM_SHIELD|ANIM_LOOP, 0);
            }
        }
        if(mainpass)
        {
            d->muzzle = vec(-1, -1, -1);
            a[ai++] = modelattach("tag_muzzle", &d->muzzle);
        }
        if(diag_rp_log) diaglog("renderplayer: model clientnum=%d d->playermodel=%d global playermodel=%d mdl.ffa=%s mdl.vwep=%s hiddenbits=%d", d->clientnum, d->playermodel, playermodel, mdl.ffa ? mdl.ffa : "(null)", mdl.vwep ? mdl.vwep : "(null)", hiddenplayermeshes);
        renderclient(d, mdlname, a[0].tag ? a : NULL, hold, attack, delay, lastaction, intermission && d->state!=CS_DEAD ? 0 : showpain, fade, ragdoll && mdl.ragdoll, d==player1);
        if(diag_rp_log) diaglog("renderplayer: after renderclient clientnum=%d", d->clientnum);
        hiddenplayermeshes = 0;

        const playerclassinfo &pci = game::getplayerclassinfo(hudplayer());
        if(pci.abilities & ABILITY_SEE_HEALTH && d->state == CS_ALIVE && !d->isInfected() && !hudplayer()->isInfected())
        {
            vec above(d->o);
            above.z += 4;

            float distance = above.squaredist(hudplayer()->o);
            if(distance < 10000.f)
            {
                particle_meter(above, float(d->health)/float(d->maxhealth), PART_METER, 1, strcmp(d->team, TEAM_0) ? 0xFF4B19 : 0x3219FF, 0, 2.0f);
            }
        }
#if 0
        if(d->state!=CS_DEAD && d->quadmillis)
        {
            entitylight light;
            rendermodel(&light, "quadrings", ANIM_MAPMODEL|ANIM_LOOP, vec(d->o).sub(vec(0, 0, d->eyeheight/2)), 360*lastmillis/1000.0f, 0, MDL_DYNSHADOW | MDL_CULL_VFC | MDL_CULL_DIST);
        }
#endif
    }

    VARP(teamskins, 0, 0, 1);
    VARDBG(dbghitbox, 0);

    void renderhitbox(fpsent *d)
    {
        if(dbghitbox && d->state!=CS_DEAD)
        {
            vec bottom(d->o), top(d->o);
            bottom.z -= d->eyeheight;
            top.z += d->aboveeye;
            
            vec direction(d->yaw, d->pitch);
            direction.z = 0;
            direction.normalize().mul(d->radius);
            
            int colors[] = {
                0xFF0000,
                0xAA0000,
                0xAAAA00,
                0x00AA00,
                0x00AAAA,
                0x0000AA,
                0xAA00AA,
                0x0000FF,
            };
            
            loopi(8)
            {
                float angle = float(i)/8.f*float(2)*M_PI;
                vec spoke(direction);
                spoke.rotate_around_z(angle);
                
                vec bottomSpoke(spoke);
                bottomSpoke.add(bottom);
                
                vec topSpoke(spoke);
                topSpoke.add(top);
                
                spoke.add(d->o);
                
                #define PARTICLE_OPTS 5, PART_DEBUG_LINE, colors[i], 1.0f
                particle_flare(bottom, bottomSpoke, PARTICLE_OPTS);
                particle_flare(bottomSpoke, topSpoke, PARTICLE_OPTS);
                particle_flare(topSpoke, top, PARTICLE_OPTS);
                
                if(i == 0)
                {
                    vec eyeSpoke(direction);
                    eyeSpoke.normalize()
                    .mul(d->radius * 2)
                    .add(d->o);
                    particle_flare(d->o, eyeSpoke, PARTICLE_OPTS);
                    
                    vec headSpoke (direction);
                    headSpoke.normalize()
                    .mul(d->radius * 2)
                    .add(d->o);
                    
                    headSpoke.z = (d->eyeheight + d->aboveeye) * 0.8f + (d->o.z - d->eyeheight);
                    
                    vec head(d->o);
                    head.z = headSpoke.z;
                    
                    particle_flare(head, headSpoke, PARTICLE_OPTS);
                }
                #undef PARTICLE_OPTS
            }
        }
    }

    #if defined(WITH_BULLET) && WITH_BULLET
    VAR(renderBall, 0, 1, 1);
    #endif
    

    // Quest markers (Dec 12): "!" over a quest giver with an AVAILABLE
    // quest (the server-derived pool cached from N_RPG_QUEST), "?" when
    // this NPC's dialogue can advance or complete an in-progress quest
    // right now. Turn-in readiness is read from the dialogue data
    // itself (quests.cfg is loaded client-side): a response whose
    // actions completequest, reset the quest (setstage 0, the
    // repeatable turn-in), or advance its stage, with the node's
    // when-clauses and the response's conditions all holding in the
    // client caches (stage / hasitem / questdone / objready).
    // Conditions the client cannot evaluate (level, recipes, cooldown)
    // count as unmet, so "?" never promises a turn-in the server would
    // refuse; entry-node shadowing is not modelled (the same semantics
    // the pool API documents for "!"). Display only: the server
    // re-validates everything on talk. "?" wins over "!" when both
    // apply, so a ready turn-in is never hidden behind a new offer.
    static bool rpg_marker_cmp(int op, int a, int b)
    {
        switch(op)
        {
            case rpg::CMP_EQ: return a == b;
            case rpg::CMP_GE: return a >= b;
            case rpg::CMP_LE: return a <= b;
            case rpg::CMP_LT: return a < b;
            case rpg::CMP_GT: return a > b;
        }
        return false;
    }
    static int rpg_marker_itemcount(const char *id)
    {
        int iid = rpg::finditem(id);
        if(iid < 0) return 0;
        rpg::itemstack inv[64];
        int n = 0, eq[rpg::SLOT_COUNT];
        if(!rpg::getclientinv(inv, 64, n, eq)) return 0;
        int c = 0;
        loopi(n) if(inv[i].item == iid) c += inv[i].count;
        return c;
    }
    static bool rpg_marker_objready(int qid)
    {
        const rpg::questdef *qd = rpg::questdefbyid(qid);
        int st = rpg::clientqueststate(qid);
        if(!qd || st <= 0 || st == qd->finalstage) return false;
        const rpg::queststage *qs = rpg::queststageof(qd, st);
        if(!qs) return false;
        bool alltalk = !qs->objectives.empty();
        loopi((int)qs->objectives.size())
            if(qs->objectives[i].objtype != rpg::QOBJ_TALK && qs->objectives[i].objtype != rpg::QOBJ_NONE) alltalk = false;
        if(alltalk) return true; // talking IS the turn-in (server objready)
        // Kill/fetch/battleground progress rides the journal rows,
        // rebuilt on every N_RPG_QUEST sync (setclientquest).
        loopi(rpg::rpg_journal_rows())
        {
            const rpg::journalrow *r = rpg::rpg_journal_row(i);
            if(r && r->qid == qid) return r->need > 0 && r->have >= r->need;
        }
        return false;
    }
    static bool rpg_marker_cond(const rpg::dlgcond &c)
    {
        switch(c.verb)
        {
            case rpg::CND_STAGE:
            {
                int st = rpg::clientqueststate(c.qid);
                return rpg_marker_cmp(c.op, st < 0 ? 0 : st, c.n);
            }
            case rpg::CND_HASITEM: return rpg_marker_cmp(c.op, rpg_marker_itemcount(c.item), c.n);
            case rpg::CND_QUESTDONE:
            {
                const rpg::questdef *qd = rpg::questdefbyid(c.qid);
                return qd && (rpg::clientquestpool(c.qid) == rpg::QUESTPOOL_COMPLETED ||
                              rpg::clientqueststate(c.qid) == qd->finalstage);
            }
            case rpg::CND_OBJREADY: return rpg_marker_objready(c.qid);
            default: return false; // level / recipes / cooldown: not client-evaluable
        }
    }
    static bool rpg_npc_turninready(const rpg::npcdef *nd)
    {
        const rpg::dlggraph *g = rpg::questgraph(nd->dialogue);
        if(!g) return false; // vendors and ambient NPCs have no graph
        loopi((int)g->nodes.size())
        {
            const rpg::dlgnode &node = g->nodes[i];
            bool ok = true;
            loopj((int)node.when.size()) if(!rpg_marker_cond(node.when[j])) { ok = false; break; }
            if(!ok) continue;
            loopj((int)node.resp.size())
            {
                const rpg::dlgresponse &resp = node.resp[j];
                bool rok = true;
                loopk((int)resp.cond.size()) if(!rpg_marker_cond(resp.cond[k])) { rok = false; break; }
                if(!rok) continue;
                loopk((int)resp.act.size())
                {
                    const rpg::dlgaction &act = resp.act[k];
                    if(act.qid <= 0) continue;
                    const rpg::questdef *qd = rpg::questdefbyid(act.qid);
                    int st = rpg::clientqueststate(act.qid);
                    if(!qd || st <= 0 || st >= qd->finalstage) continue; // offers (stage 0) are "!", not "?"
                    if(act.verb == rpg::ACT_COMPLETEQUEST) return true;
                    if(act.verb == rpg::ACT_SETSTAGE && (act.n == 0 || act.n > st)) return true;
                }
            }
        }
        return false;
    }
    // Exposed for the minimap glyphs (fps.cpp). "?" turn-in ready,
    // "!" available, "!" locked (grey at the draw site via pool).
    const char *rpg_npc_questmarker(int ni, const rpg::npcdef *nd)
    {
        if(rpg_npc_turninready(nd)) return "?";
        bool locked = false;
        loopi(rpg::questdefcount())
        {
            const rpg::questdef *qd = rpg::questdefbyindex(i);
            if(!qd || qd->giver != ni) continue;
            if(rpg::clientquestpool(qd->qid) == rpg::QUESTPOOL_AVAILABLE) return "!";
            if(rpg::clientquestpool(qd->qid) == rpg::QUESTPOOL_LOCKED) locked = true;
        }
        return locked ? "!" : NULL;
    }
    bool rpg_npc_questlocked(int ni)
    {
        loopi(rpg::questdefcount())
        {
            const rpg::questdef *qd = rpg::questdefbyindex(i);
            if(qd && qd->giver == ni && rpg::clientquestpool(qd->qid) == rpg::QUESTPOOL_AVAILABLE) return false;
        }
        loopi(rpg::questdefcount())
        {
            const rpg::questdef *qd = rpg::questdefbyindex(i);
            if(qd && qd->giver == ni && rpg::clientquestpool(qd->qid) == rpg::QUESTPOOL_LOCKED) return true;
        }
        return false;
    }

    void rendergame(bool mainpass)
    {
        if(mainpass) ai::render();

        if(intermission)
        {
            bestteams.shrink(0);
            bestplayers.shrink(0);
            if(m_teammode) getbestteams(bestteams);
            else getbestplayers(bestplayers);
        }

        startmodelbatches();

        fpsent *exclude = isthirdperson() ? NULL : followingplayer();
        // Shared world (Dec 13, Ed, reversing the Dec 7 solo world):
        // testers want a traditional MMO, so other players render on
        // the RPG map too, nameplates included. The no-PvP rule
        // outside battlegrounds is enforced server-side in dodamage()
        // and by the targeting gates in client.cpp (players are never
        // selectable targets in the world), not by hiding anyone here.
        loopv(players)
        {
            fpsent *d = players[i];
            if(d == player1 || d->state==CS_SPECTATOR || d->state==CS_SPAWNING || d->lifesequence < 0 || d == exclude || (d->state==CS_DEAD && hidedead)) continue;
            // Step 4: Spawners layer off hides mobs in edit mode (MMO tab).
            if(editmode && !layerspawners && d->ai.type == ai::AI_TYPE_MONSTER) continue;
            int team = 0;
            if((teamskins || m_teammode) && !(m_infection && d->isInfected())) team = !strcmp(d->team, TEAM_0) ? 1 : 2; // player1->team experimental
            renderplayer(d, getplayermodelinfo(d), team, 1, mainpass);
            copystring(d->info, colorname(d));
            if (d->isInfected()) concatstring(d->info, "  infected");
            if(d->state!=CS_DEAD && d->ai.type != ai::AI_TYPE_MONSTER) rpg_drawnameplate(d, d->info, d->clanname, team ? (team==1 ? 0x6496FF : 0xFF4B19) : 0x1EC850);
            // Step 4 (Dec 3, 2026): edit-mode mob labels. Monsters get no
            // name label in play; in edit mode label them "<type> #<nearest
            // spawn>" so Ed can tell them apart and see which spawn point
            // the gizmo will move.
            else if(editmode && layerspawners && d->state!=CS_DEAD && d->ai.type == ai::AI_TYPE_MONSTER)
            {
                int bs = -1; float bd = 1e18f;
                loopj(rpg::spawnpointcount())
                {
                    const rpg::spawndef *sp = rpg::spawnpoint(j);
                    float dd = d->o.squaredist(vec(sp->x, sp->y, sp->z));
                    if(dd < bd) { bd = dd; bs = j; }
                }
                string moblabel;
                if(bs >= 0) formatstring(moblabel)("%s #%d", d->name, bs);
                else copystring(moblabel, d->name);
                particle_textcopy(d->abovehead(), moblabel, PART_TEXT, 1, 0xFF8000, 3.5f);
            }
            renderhitbox(d);
        }
        loopv(ragdolls)
        {
            fpsent *d = ragdolls[i];
            // Dead players' ragdolls render in the shared world too
            // (Dec 13); same visibility as the living player above.
            int team = 0;
            if(teamskins || m_teammode) team = d->isInfected() ? 0 : !strcmp(hudplayer()->team, TEAM_0) ? 1 : 2;
            float fade = 1.0f;
            if(ragdollmillis && ragdollfade)
                fade -= clamp(float(lastmillis - (d->lastupdate + max(ragdollmillis - ragdollfade, 0)))/min(ragdollmillis, ragdollfade), 0.0f, 1.0f);
            renderplayer(d, getplayermodelinfo(d), team, fade, mainpass);
        }
        // v0.1.11 model fix 5 (Item 5): RPG uses third-person follow cam everywhere;
        // the stock 0.3 fade made the player ghostly/transparent, reading as
        // "untextured" or "missing skin". Render fully opaque on RPG maps.
        float playerfade = (rpg::mapactive(getclientmap()) || player1->state==CS_DEAD) ? 1 : 0.3;
        // Camera-collision near fade (Dec 26, Riverbend rail proof):
        // collidecamera() pulls the follow cam in when geometry is
        // behind the player (e.g. backing into a bridge rail), and
        // with no minimum distance the lens ends up ~2 units behind
        // the eye, inside the head/hair, filling the screen. Fade
        // the own model out as the camera closes in - opaque at
        // >=10 units, gone at <=4 - and skip the draw entirely at
        // the bottom end (alpha 0 would still write depth via the
        // alphadepth pre-pass, leaving an invisible occluder).
        // Normal follow distance is 15..60, so this only ever
        // engages when collision has pulled the camera in. Main
        // pass only: the shadow pass keeps the full model.
        if(mainpass && camera1 && camera1 != player1)
        {
            float camdist = camera1->o.dist(player1->o);
            playerfade *= clamp((camdist - 4.0f) / 6.0f, 0.0f, 1.0f);
        }
        if(playerfade > 0.01f && isthirdperson() && !followingplayer() && (player1->state!=CS_DEAD || !hidedead)) renderplayer(player1, getplayermodelinfo(player1), (teamskins || m_teammode) && !player1->isInfected() ? 1 : 0, playerfade, mainpass);
        // Own nameplate (Dec 13, Ed): same two lines over your own
        // head on RPG maps. Clan comes from the authoritative own-
        // clan cache (N_RPG_CLAN), falling back to the nameplate
        // sync copy. V / Graphics toggle hides it with everyone
        // else's (rpg_drawnameplate checks rpgnameplates).
        if(mainpass && player1->state!=CS_DEAD && rpg::mapactive(getclientmap()) && !rpg::bgmap(getclientmap())) // own plate floats ahead in BG third-person (Scout); others still show
        {
            int cid, crank; string cname, ctag;
            const char *clan = rpg::getclientclan(cid, crank, cname, ctag) ? cname : player1->clanname;
            rpg_drawnameplate(player1, colorname(player1), clan, 0x1EC850);
        }
        // --- RPG: Shattered Shield quest chain v1 (additive) ---
        // NPC quest givers are static data (src/rpg), not entities: idle each
        // one's model at its map position on RPG maps only. NULL light gets
        // proper world lighting via lightreaching.
        // v0.1.47 notes fix 2: never on battleground maps (the NPC table
        // belongs to the world; the gate makes the code match its comment).
        if(rpg::mapactive(getclientmap()) && !rpg::bgmap(getclientmap()))
        {
            // PvP glow positions, one per NPC index (same one-frame-stale
            // pattern as the player path). Any NPC model carrying a tag_tip
            // joint glows — the gold imp vendor variant will carry one at
            // its baked staff's tip. Models without the tag keep the
            // sentinel: no glow, no behavior change.
            static vector<vec> npcglowpos;
            for(int ni = 0; ni < rpg::npccount(); ni++)
            {
                const rpg::npcdef *nd = rpg::npcat(ni);
                if(!nd) continue;
                // Step 4 (Dec 3, 2026): edit-mode NPC labels + fallback marker.
                // NPCs get no label in play; in edit mode show "<name> [<type>]"
                // above the model. A model-less NPC still gets its label plus
                // an orange PART_EDIT splash, so it is never invisible.
                // Patrol NPCs (Dec 16) render at their live position with
                // walk/idle anim; edit mode keeps the authored cfg spot.
                float nx = nd->x, ny = nd->y, nz = nd->z, nyaw = nd->yaw; bool nmoving = false;
                if(!editmode) rpg::npcpos(ni, nx, ny, nz, nyaw, nmoving);
                if(editmode && layerspawners)
                {
                    int npccolor = !strcmp(nd->type, "vendor") ? 0xFFD700 : (!strcmp(nd->type, "questgiver") ? 0x1EC850 : 0xFFFFFF);
                    defformatstring(npclabel)("%s [%s]", nd->name, nd->type[0] ? nd->type : "ambient");
                    particle_textcopy(vec(nd->x, nd->y, nd->z + 70), npclabel, PART_TEXT, 1, npccolor, 3.5f);

                    if(!nd->model[0]) regular_particle_splash(PART_EDIT, 2, 40, vec(nd->x, nd->y, nd->z + 10), 0xFF8000, 1.5f);
                }
                // Quest marker (Dec 12): "!" available / "?" turn-in
                // over the giver in play (edit mode keeps its label
                // above instead). Main pass only, so it never doubles
                // in a shadow pass; particle_text distance-gates it
                // like the nameplates. Humanoid feet are at nd->z,
                // rendered height ~16u, marker just over the head; the
                // Call to Arms board's
                // z is its model centre (npcs_rpg_01.cfg), so its
                // marker sits just over the board top.
                if(mainpass && !editmode)
                {
                    const char *marker = rpg_npc_questmarker(ni, nd);
                    if(marker) particle_text(vec(nx, ny, nz + (!strcmp(nd->id, "board") ? 16 : 18)), marker, PART_TEXT, 1,
                        (marker[0] == '!' && rpg_npc_questlocked(ni)) ? 0x9A9A9A : 0xFFD700, 3.5f); // 18: rendered NPC height ~16u (raw IQM 62u / 4 in loader); +70 floated markers in ceilings (Dec 29 blacksmith proof)
                }
                if(!nd->model[0]) continue;
                if(editmode && !layerspawners) continue; // Spawners layer off: hide the model in edit mode
                while(npcglowpos.length() <= ni) npcglowpos.add(vec(-1, -1, -1));
                // Weapon/shield swap (Dec 17, Ed): optional attach models
                // from the NPC cfg (ss_npc_weapon / ss_npc_shield), same
                // pattern as the player vwep/offhand attaches above -
                // attached in BOTH passes so they cast shadows; only the
                // tag_tip glow readout is mainpass-only. tag_tip comes
                // AFTER the weapon so link() can recurse into the
                // attached weapon; a base-model tag_tip (imp staff)
                // still wins, link() checks the base meshes first.
                // Empty path = no attach; a missing tag or model file
                // is skipped by link()/rendermodel, body still renders.
                modelattach nat[4]; // weapon, shield, tip + terminator
                int nai = 0;
                if(nd->weapon[0]) nat[nai++] = modelattach("tag_weapon", nd->weapon);
                if(nd->shield[0]) nat[nai++] = modelattach("tag_offhand", nd->shield);
                if(mainpass)
                {
                    if(npcglowpos[ni].x >= 0) spawnpvpglow(npcglowpos[ni]);
                    npcglowpos[ni] = vec(-1, -1, -1);
                    nat[nai++] = modelattach("tag_tip", &npcglowpos[ni]);
                }
                rendermodel(NULL, nd->model, (nmoving ? (ANIM_WALK|ANIM_LOOP) : (rpg_talkingnpc() == ni ? ((ANIM_TALK|ANIM_LOOP)|((ANIM_IDLE|ANIM_LOOP)<<ANIM_SECONDARY)) : (ANIM_IDLE|ANIM_LOOP))), vec(nx, ny, nz), nyaw, 0, MDL_CULL_VFC|MDL_CULL_DIST|MDL_CULL_OCCLUDED|MDL_LIGHT|MDL_DYNSHADOW, NULL, nai ? nat : NULL); // DYNSHADOW: NPCs cast in the deferred shadow atlas
            }
            // Mining veins (Dec 29, protocol 291): static data like
            // the NPCs above, model per kind at its map position.
            // Only the server's rotating ACTIVE subset renders in
            // play (gathering.h: inactive nodes are hidden, which is
            // also the depleted look -- a worked-out vein leaves the
            // world until it rotates back). An active node at zero
            // charges (the beat before the server rotates it out)
            // renders translucent so it never promises ore it does
            // not have. Edit mode shows every placed node, inactive
            // ones translucent + labelled, for placement work. Both
            // passes, like NPCs, so veins cast/receive shadows.
            for(int gi = 0; gi < rpg_gather_nodecount(); gi++)
            {
                int gid; float gx, gy, gz, gyaw;
                if(!rpg_gather_nodeinfo(gi, gid, gx, gy, gz, gyaw)) continue;
                if(editmode && !layerspawners) continue; // Spawners layer off: hide in edit mode, like NPCs
                bool gactive = rpg_gather_nodeactive(gi);
                if(!gactive && !editmode) continue;
                if(editmode && layerspawners && mainpass)
                {
                    defformatstring(glabel)("%s #%d [%s]", rpg_gather_nodename(gi), gid, gactive ? "active" : "inactive");
                    particle_textcopy(vec(gx, gy, gz + 44), glabel, PART_TEXT, 1, gactive ? 0x35FF66 : 0x888888, 3.5f);
                }
                float gtrans = !gactive ? 0.35f : (rpg_gather_nodecharges(gi) == 0 ? 0.35f : 1.0f);
                rendermodel(NULL, rpg_gather_nodemodel(gi), ANIM_IDLE, vec(gx, gy, gz), gyaw, 0,
                    MDL_CULL_VFC|MDL_CULL_DIST|MDL_CULL_OCCLUDED|MDL_LIGHT|MDL_DYNSHADOW, NULL, NULL, 0, 0, gtrans); // DYNSHADOW: veins cast (translucent depleted nodes are masked out by transparent<1)
            }
            // Step 4: spawn-point markers. A spawn point whose mob is dead or
            // not yet spawned has no visible model; mark it in edit mode so
            // the point itself is visible, selectable, and movable.
            if(editmode && layerspawners)
            {
                loopi(rpg::spawnpointcount())
                {
                    const rpg::spawndef *sp = rpg::spawnpoint(i);
                    if(!sp) continue;
                    bool hasmob = false;
                    loopvj(players)
                    {
                        fpsent *d = players[j];
                        if(d && d != player1 && d->state != CS_DEAD && d->ai.type == ai::AI_TYPE_MONSTER && d->o.squaredist(vec(sp->x, sp->y, sp->z)) < 60*60) { hasmob = true; break; }
                    }
                    if(!hasmob)
                    {
                        defformatstring(splabel)("%s #%d (empty)", sp->type, i);
                        particle_textcopy(vec(sp->x, sp->y, sp->z + 40), splabel, PART_TEXT, 1, 0xFF8000, 3.5f);
                        regular_particle_splash(PART_EDIT, 2, 40, vec(sp->x, sp->y, sp->z + 10), 0xFF8000, 1.5f);
                    }
                }
            }
            // Click-to-select ring (Nov 13, Ed): a small flat ring on the
            // ground under the selected target's feet - the small ring
            // under the character in the PoE reference, not a large AOE
            // ring. Red for a hostile monster, gold for an NPC (matching
            // the target-frame colours in drawrpgtarget). RPG world only
            // (this whole block is already gated on mapactive && !bgmap),
            // main pass only so it never doubles in a shadow pass.
            if(mainpass)
            {
                vec ringpos(0, 0, 0);
                float ringr = 0;
                bool ringnpc = false;
                int selt = rpg::selectedtarget();
                int seln = rpg::selectednpc();
                if(selt >= 0)
                {
                    fpsent *mon = getclient(selt);
                    if(mon && mon->state != CS_DEAD)
                    {
                        ringpos = mon->feetpos();
                        ringr = max(mon->radius, 7.0f);
                    }
                }
                else if(seln >= 0)
                {
                    const rpg::npcdef *nd = rpg::npcat(seln);
                    if(nd)
                    {
                        float nx = 0, ny = 0, nz = 0, nyaw = 0; bool nmoving = false;
                        rpg::npcpos(seln, nx, ny, nz, nyaw, nmoving);
                        ringpos = vec(nx, ny, nz);
                        ringr = 7.0f;
                        ringnpc = true;
                    }
                }
                if(ringr > 0)
                {
                    float outr = ringr + 2.0f, inr = outr - 1.5f;
                    float cz = ringpos.z + 0.5f;
                    lineshader->set();
                    glDisable(GL_TEXTURE_2D);
                    if(ringnpc) glColor3f(0.95f, 0.75f, 0.25f);
                    else glColor3f(0.85f, 0.12f, 0.10f);
                    glBegin(GL_TRIANGLE_STRIP);
                    loopi(25)
                    {
                        const vec2 &sc = sincos360[(i % 24) * (360 / 24)];
                        glVertex3f(ringpos.x + inr*sc.x, ringpos.y + inr*sc.y, cz);
                        glVertex3f(ringpos.x + outr*sc.x, ringpos.y + outr*sc.y, cz);
                    }
                    glEnd();
                    glEnable(GL_TEXTURE_2D);
                }
                // Magi AoE (Nov 29): live AoE discs + the placing ring,
                // terrain-conforming (client.cpp rpg_drawaoe).
                rpg_drawaoe();
            }
        }
        rendermovables();
        entities::renderentities();
        renderbouncers();
        renderprojectiles();
        if(cmode) cmode->rendergame();
        #if defined(WITH_BULLET) && WITH_BULLET
        if(renderBall) rendermodel(NULL, "mapmodels/cid/ball", ANIM_IDLE, ballPosition);
        #endif

        endmodelbatches();
    }

    VARP(hudgun, 0, 1, 1);
    VARP(hudgunsway, 0, 1, 1);
    VARP(teamhudguns, 0, 1, 1);
    VARP(chainsawhudgun, 0, 1, 1);
    VAR(testhudgun, 0, 0, 1);

    FVAR(swaystep, 1, 35.0f, 100);
    FVAR(swayside, 0, 0.04f, 1);
    FVAR(swayup, 0, 0.05f, 1);

    float swayfade = 0, swayspeed = 0, swaydist = 0;
    vec swaydir(0, 0, 0);

    void swayhudgun(int curtime)
    {
        fpsent *d = hudplayer();
        if(d->state != CS_SPECTATOR)
        {
            if(d->physstate >= PHYS_SLOPE)
            {
                swayspeed = min(sqrtf(d->vel.x*d->vel.x + d->vel.y*d->vel.y), d->maxspeed);
                swaydist += swayspeed*curtime/1000.0f;
                swaydist = fmod(swaydist, 2*swaystep);
                swayfade = 1;
            }
            else if(swayfade > 0)
            {
                swaydist += swayspeed*swayfade*curtime/1000.0f;
                swaydist = fmod(swaydist, 2*swaystep);
                swayfade -= 0.5f*(curtime*d->maxspeed)/(swaystep*1000.0f);
            }

            float k = pow(0.7f, curtime/10.0f);
            swaydir.mul(k);
            vec vel(d->vel);
            vel.add(d->falling);
            swaydir.add(vec(vel).mul((1-k)/(15*max(vel.magnitude(), d->maxspeed))));
        }
    }

    struct hudent : dynent
    {
        hudent() { type = ENT_CAMERA; }
    } guninterp;

    SVARP(hudgunsdir, "");

    int hudgunfm = 0;
    VARP(hudgunfade, 0, 250, 10000);

    //FVARP(firstpersondist, -10000, 0.01f, 10000);
    //FVARP(firstpersonshift, -10000, -0.1f, 10000);
    //FVARP(firstpersonadjust, -10000, -0.02f, 10000);
    FVARP(firstpersonyaw, -10000, 0.0625f, 10000);
    FVARP(firstpersonpitch, -10000, 0.0625f, 10000);
    VARP(firstpersonidle, 0, 7, 1000);
    FVARP(firstpersonidleamt, -10000, 0.0625f, 10000);
    FVARP(firstpersonidlemargin, -10000, 0.95f, 10000);
    //FVARP(addyaw, -10000, 0.0f, 10000);
    //FVARP(addpitch, -10000, 0.0f, 10000);

    float ironsight[NUMWEAPS+1][4][3] = { // ironsight[weap][0 = normal, 1 = sighted, +2 = vec(yaw, pitch, roll)]
        { {0.1f, 0.02f, 0},          {-0.1f, -0.025f, -0.2f},     {0, 0, 0},       {0, 15.f, 0} },      // 00: Fist
        { {0.1f, 0.02f, 0},          {-0.1425f, 0.05f, 0.025f},   {0, 0, 0},       {4.75f, -5.f, 0} },  // 01: Slugshot
        { {0.1f, 0.01f, 0},          {-0.105f, 0.005f, -0.4f},    {0, 0, 0},       {2.f, 0, 0} },       // 02: MG
        { {0.09f, 0.06f, -0.2f},     {-0.07f, 0.0291f, -0.52f},   {0, 0, 0},       {0, 0, 0} },         // 03: RocketL
        { {0.09f, -0.0125f, 0},      {-0.126f, 0.021f, -0.11f},   {0, 0, 0},       {0, 0, 0} },         // 04: Sniper
        { {0.05f, 0.01f, 0.05f},     {-0.105f, 0.025f, -0.1f},    {-10.f, 0, 0},   {-8.f, 0, 0} },      // 05: FlameJet
        { {0, 0, 0},                 {-0.157f, 0.0315f, -0.1f},   {0, 0, 0},       {10.f, -5.f, 0} },   // 06: CrossBow
        { {0.1f, 0.01f, 0},          {0.1f, 0, -0.3f},            {0, 0, 0},       {0, 0, 0} },         // 07: Grenadier
        { {0.04f, 0, -0.075f},       {-0.0825f, 0.025f, -0.2f},   {-7.5f, 5.f, 0}, {-7.5f, 5.f, 0} },   // 08: Healer
        { {0, 0, 0},                 {0, 0, 0},                   {0, 0, 0},       {0, 0, 0} },         // 09: Mortar
        { {0.07f, 0.02f, -0.1f},     {-0.2155f, 0.0775f, -0.35f}, {0, 0, 0},       {7.f, -4.5f, 0} },   // 10: Pistol
        { {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0} },     // 11: Bite (Bite & Barrel implemented as forced variables if ever called)
        { {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0} },     // 12: Barrel
        { {0.001f, -0.01f, -0.02},   {0.001f, -0.01f, -0.02},     {0, 0, 0},       {0, 0, 0} }          // 13: Fist (Infected)
    }; // {shift (x), adjust (y), dist (z)}

    float mwait(fpsent* d = player1, int weap = -1)
    {
        if(d->isInfected()) return 0;
        float mwait = clamp((((float)(lastmillis-d->lastaction)*(float)(lastmillis-d->lastaction))/((float)d->gunwait*(float)d->gunwait)), 0.f, 1.f),
            mweap[NUMWEAPS] = { 0, 0.2f, 0.0025f, 0.03f, 0.06f, 0, 0.03f, 0.02f, 0, 0, 0.01f, 0, 0 };
        return weap >= 0 ? mweap[weap] : (mwait < 0.5f ? mwait*2.f : 1.f-((mwait-0.5f)*2.f));
    }
    float mwaiti() { return mwait(player1, -1); }

    float idlepulse(float scale)
    {
        int timestep = firstpersonidle ? (lastmillis%(360*firstpersonidle))/firstpersonidle : 0;
        return sinf(RAD*timestep)*scale;
    }

    void drawhudmodel(fpsent *d, int anim, float speed = 0, int base = 0)
    {
        if(d->gunselect>WEAP_BITE) return;
        vec dir, orig = d->o;
        int fmillis = lastmillis-hudgunfm;
        extern int dbgisinfected;
        bool isInfected = dbgisinfected || d->isInfected();

        float yaw = d->yaw, pitch = d->pitch, hfade = min((((float)abs(fmillis-(hudgunfade/2.f)))/(hudgunfade/2.f)), 1.f), zfadespeed = isscopedweap(d->gunselect) ? 2.f : 1.f,
            zfadeamt = 1.f-min(scopev*zfadespeed, 1.f), zfade = !isInfected && zoom ? zfadeamt : 1.f, mfade = hfade*zfade, wfade = 0.06f*(1.f-hfade);

        if (d->gunselect != d->hudgun)
        {
            //todo: fix fps related bug where hudgun doesn't change
            if (fmillis>hudgunfade) { hudgunfm = lastmillis; fmillis = 0; }
            if (fmillis>=(hudgunfade/2.f)) d->hudgun = d->gunselect;
        }
        if (fmillis>hudgunfade) { hudgun = 1; hfade *= zoom && isscopedweap(d->gunselect) ? zfadeamt : 1.f; }
        int hudindex = isInfected ? WEAP_INFECTED : d->hudgun;
        float firstpersonshift = ironsight[hudindex][0][0]*mfade+ironsight[hudindex][1][0]*(1.f-mfade)+mwait(d, hudindex)*mwait(d)*0.75f,
            firstpersonadjust = ironsight[hudindex][0][1]*mfade+ironsight[hudindex][1][1]*(1.f-mfade)-mwait(d, hudindex)*mwait(d)-wfade,
            firstpersondist = ironsight[hudindex][0][2]*mfade+ironsight[hudindex][1][2]*(1.f-mfade),
            addyaw = ironsight[hudindex][2][0]*mfade+ironsight[hudindex][3][0]*(1.f-mfade),
            addpitch = ironsight[hudindex][2][1]*mfade+ironsight[hudindex][3][1]*(1.f-mfade);

        zfade = zfade*100.f > 1 ? zfade : 0.0f;
        if(hudgunsway && !intermission && zfade > 0.f)
        {
            vecfromyawpitch(d->yaw, 0, 0, 1, dir);
            float steps = swaydist/swaystep*M_PI;
            dir.mul(swayside*cosf(steps)*zfade);
            dir.z = swayup*(fabs(sinf(steps)) - 1)*zfade;
            orig.add(dir).add(swaydir);
        }
        else orig = d->o;
        float infval = isInfected?0.25f:1;
        if(firstpersonshift != 0.f)
        {
            vecfromyawpitch(yaw, pitch, 0, -1, dir);
            dir.mul(d->radius*firstpersonshift-(cosf(RAD*d->yaw)*d->radius*firstpersonyaw/2)*infval*zfade);
            orig.add(dir);
        }
        if(firstpersonadjust != 0.f)
        {
            vecfromyawpitch(yaw, pitch+90.f, 1, 0, dir);
            dir.mul(d->eyeheight*firstpersonadjust-(sinf(RAD*d->pitch)*d->eyeheight*firstpersonpitch/2)*zfade+
                idlepulse(((1.f-firstpersonidlemargin)+(1-sinf(RAD*fabs(d->pitch)))*d->eyeheight*firstpersonidleamt/32*firstpersonidlemargin))*0.5f*zfade);
            orig.add(dir);
        }
        if(firstpersondist != 0.f)
        {
            vecfromyawpitch(yaw, pitch, 1, 0, dir);
            dir.mul(d->radius*firstpersondist+(fabs(sinf(RAD*d->yaw))*d->radius*firstpersonyaw/4)*infval*zfade);
            orig.add(dir);
        }

#if 0
        if(player1->state!=CS_DEAD && player1->quadmillis)
        {
            float t = 0.5f + 0.5f*sinf(2*M_PI*lastmillis/1000.0f);
            color.y = color.y*(1-t) + t;
        }
#endif

        const playermodelinfo &mdl = getplayermodelinfo(d);

        string gunname;
        extern int dbgisinfected;
        if(!d->isInfected() && !dbgisinfected)
        {
            formatstring(gunname)(
                "%s/%s",
                hudgunsdir[0] ? hudgunsdir : mdl.hudguns,
                d->ammo[d->hudgun] < 1 && weapons[d->hudgun].emptyFile
                    ? weapons[d->hudgun].emptyFile
                    : weapons[d->hudgun].file
            );
            if((m_teammode || teamskins) && teamhudguns)
                concatstring(gunname, !strcmp(d->team, TEAM_0) ? "/blue" : "/red");
            else if(testteam > 1)
                concatstring(gunname, testteam==2 ? "/blue" : "/red");
        }
        else if(mdl.zombieHands)
        {
            copystring(gunname, mdl.zombieHands);
            vecfromyawpitch(yaw, pitch+90.f, 1, 0, dir);
            dir.mul(-0.2f-(1.f-sinf(RAD*((d->pitch+90.f)/2.f)))*0.8f);
            orig.add(dir);
            anim |= ANIM_LOOP;
        }
        else
        {
            return;
        }

        modelattach a[2];
        d->muzzle = vec(-1, -1, -1);
        a[0] = modelattach("tag_muzzle", &d->muzzle);
        dynent *interp = NULL;
        if(zoom && isscopedweap(d->hudgun) && hfade < 0.025f)
            d->muzzle = d->o;
        else
        {
            rendermodel(NULL, gunname, anim, orig, testhudgun ? 0 : yaw+addyaw+90, testhudgun ? 0 : pitch+addpitch, MDL_LIGHT, interp, a, base, (int)ceil(speed), hfade);
            if(d->muzzle.x >= 0) d->muzzle = calcavatarpos(d->muzzle, 12);
        }
    }

    void drawhudgun()
    {
        fpsent *d = hudplayer();
        if(d->state==CS_SPECTATOR || d->state==CS_EDITING || !hudgun || editmode)
        {
            d->muzzle = player1->muzzle = vec(-1, -1, -1);
            return;
        }

        int rtime = d->altfire? weapons[d->gunselect].attackdelay2: weapons[d->gunselect].attackdelay;
        bool noanim[NUMWEAPS] = { false, true, true, true, true, false, true, true, false, true, true, false, false },
            inzoom = zoom && scopev > 0.9f && noanim[d->gunselect]; // TODO: add ironscope animations to avoid this temp fix
        if(d->lastaction && (d->lastattackgun==d->gunselect || d->isInfected()) && lastmillis-d->lastaction<rtime && !inzoom)
        {
            drawhudmodel(d, ANIM_GUN_SHOOT|ANIM_SETSPEED, rtime/17.0f, d->lastaction);
        }
        else
        {
            drawhudmodel(d, ANIM_GUN_IDLE|ANIM_LOOP);
        }
    }

    void renderavatar()
    {
        drawhudgun();
    }

    void renderplayerpreview(int model, int team, int weap)
    {
        static fpsent *previewent = NULL;
        if(!previewent)
        {
            previewent = new fpsent;
            previewent->o = vec(0, 0.9f*(previewent->eyeheight + previewent->aboveeye), previewent->eyeheight - (previewent->eyeheight + previewent->aboveeye)/2);
            previewent->light.color = vec(1, 1, 1);
            previewent->light.dir = vec(0, -1, 2).normalize();
            loopi(NUMWEAPS) previewent->ammo[i] = 1;
        }
        previewent->playermodel = playermodel;
        previewent->playerclass = playerclass;
        previewent->gunselect = clamp(weap, int(WEAP_FIST), int(WEAP_USABLE_LAST));
        previewent->yaw = sinf(RAD*((totalmillis%(360*50))/50))*22.5f+157.5f;
        previewent->light.millis = -1;
        const playermodelinfo *mdlinfo = getplayermodelinfo(model);
        if(!mdlinfo) return;
        renderplayer(previewent, *mdlinfo, team >= 0 && team <= 2 ? team : 0, 1, false);
    }

    vec hudgunorigin(int gun, const vec &from, const vec &to, fpsent *d)
    {
        if(d->muzzle.x >= 0) return d->muzzle;
        vec offset(from);
        if(d!=hudplayer() || isthirdperson())
        {
            vec front, right;
            vecfromyawpitch(d->yaw, d->pitch, 1, 0, front);
            offset.add(front.mul(d->radius));
            if(d->type!=ENT_AI)
            {
                offset.z += (d->aboveeye + d->eyeheight)*0.75f - d->eyeheight;
                vecfromyawpitch(d->yaw, 0, 0, -1, right);
                offset.add(right.mul(0.5f*d->radius));
                offset.add(front);
            }
            return offset;
        }
        offset.add(vec(to).sub(from).normalize().mul(2));
        if(hudgun)
        {
            offset.sub(vec(camup).mul(1.0f));
            offset.add(vec(camright).mul(0.8f));
        }
        else offset.sub(vec(camup).mul(0.8f));
        return offset;
    }

    void preloadweapons()
    {
        const playermodelinfo &mdl = getplayermodelinfo(player1);
        loopi(NUMWEAPS)
        {
            const char *file = weapons[i].file;
            if(!file) continue;
            string fname;
            if((m_teammode || teamskins) && teamhudguns)
            {
                formatstring(fname)("%s/%s/blue", hudgunsdir[0] ? hudgunsdir : mdl.hudguns, file);
                preloadmodel(fname);
            }
            else
            {
                formatstring(fname)("%s/%s", hudgunsdir[0] ? hudgunsdir : mdl.hudguns, file);
                preloadmodel(fname);
            }
            formatstring(fname)("playermodels/vwep/%s", file);
            preloadmodel(fname);
        }
    }

    void preloadsounds()
    {
        for(int i = S_JUMP; i <= S_SPLASH2; i++) preloadsound(i);
        for(int i = S_JUMPPAD; i <= S_PISTOL; i++) preloadsound(i);
        // v0.1.26 (item 7): was S_V_BOOST..S_V_QUAD10. The two
        // health_boost voice files do not exist and nothing ever
        // plays S_V_BOOST/S_V_BOOST10, so preloading them only
        // produced FAILED TO LOAD SAMPLE errors. Preload only
        // the quad sounds (files exist, and S_V_QUAD/S_V_QUAD10
        // ARE played). Enum and sounds.cfg order untouched, so
        // no sound index shifts.
        for(int i = S_V_QUAD; i <= S_V_QUAD10; i++) preloadsound(i);
        for(int i = S_BURN; i <= S_HIT; i++) preloadsound(i);
    }

    void preload()
    {
        diaglog("game::preload: entry incomingmap='%s'", getincomingmapname());
        // --- RPG: Shattered Shield (load-time fix, Oct 22) ---
        // RPG maps are always played in the detached follow cam (third
        // person; drawhudgun() also bails in edit mode), so the first-person
        // hudgun models are never drawn there - skip their load-time decodes.
        // Quest-giver NPC models are warmed in changemapserv(), before
        // load_world() (preload() runs before startmap() publishes the new
        // clientmap, so keying that loop on getclientmap() never fired on
        // first entry). FPS maps unchanged.
        bool rpgmap = rpg::mapactive(getincomingmapname());
        if(hudgun && !rpgmap) { diaglog("game::preload: preloadweapons"); preloadweapons(); diaglog("game::preload: preloadweapons done"); }
        diaglog("game::preload: preloadprojmodels"); preloadprojmodels(); diaglog("game::preload: preloadprojmodels done");
        preloadplayermodel();
        diaglog("game::preload: preloadsounds"); preloadsounds(); diaglog("game::preload: preloadsounds done");
        diaglog("game::preload: preloadentities"); entities::preloadentities(); diaglog("game::preload: preloadentities done");
        // if(m_sp) preloadmonsters(); TODO
        diaglog("game::preload: exit");
    }

}

