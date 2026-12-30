// quests.cpp - quest + dialogue content for the quest engine v2.
//
// data/rpg/quests.cfg holds the quest definitions, staged objectives and NPC
// dialogue node graphs in the flat ss_* setter syntax (same parser as the
// item content files: quoted strings, // comments, strict, never executed).
// Parsed after NPCs load at map change on BOTH client and server, retried
// on each map change until success, then read-only afterwards. Dialogue
// itself is server-authoritative (see the talk engine in the game module);
// this file only loads, validates and answers queries. (Quest load fix,
// Oct 26, 2026: parsing at init always failed because the NPC table is
// empty until map load, and the old done guard then blocked every retry.)
#include "rpg.h"
#include "items.h"
#include "crafting.h"
#include "cube.h"
#include "diaglog.h"
#include <vector>
#include <string>
#include <unordered_map>

namespace rpg
{
    // Dec 29 (Ed: "We shouldn't have a quest limit we just need to make
    // sure they are set up in a good system"): quest/dialogue content is
    // fully dynamic. The old fixed qdefs[16]/qgraphs[8] (later 32/16)
    // silently disabled ALL quest content on overflow when the elf
    // blacksmith chain took the game to 18 quests. There is now no cap on
    // quests, dialogue graphs, nodes, stages, responses, conditions,
    // actions, say lines or fetch-pool items anywhere in the chain;
    // counts are derived from vector size() only. State stays DB-row
    // based per quest id and N_RPG_QUEST syncs per quest, so quest
    // count needs no protocol/DB change. (Dialogue responses on the
    // wire went variable-length in protocol 291, same release.)
    // Pointers into these vectors (questdefbyid etc.) are only handed
    // out after loadquests() succeeds, when the tables are read-only
    // and never grow again, so they stay stable for the session.
    static std::vector<questdef> qdefs;
    static std::vector<dlggraph> qgraphs;
    // Scalable lookups (Dec 29 audit): qid/graph-name hash indexes and
    // a per-quest accept-response index, built once after validation.
    // questavailable used to scan every graph/node/response for every
    // quest on every sync (quadratic as content grows); now it only
    // evaluates that quest's own offer responses. queststate and
    // friends resolve qid in O(1). Indexes are empty during parsing,
    // when the linear fallback below runs.
    static std::unordered_map<int, int> qindex;
    static std::unordered_map<std::string, int> gindex;
    struct acceptref { int graph, node, resp; };
    static std::unordered_map<int, std::vector<acceptref> > acceptindex;
    static void buildquestindexes()
    {
        qindex.clear(); gindex.clear(); acceptindex.clear();
        loopi((int)qdefs.size()) qindex[qdefs[i].qid] = i;
        loopi((int)qgraphs.size()) gindex[qgraphs[i].name] = i;
        loopi((int)qgraphs.size())
        {
            const dlggraph &g = qgraphs[i];
            loopj((int)g.nodes.size())
            {
                const dlgnode &nd = g.nodes[j];
                loopk((int)nd.resp.size())
                {
                    const dlgresponse &r = nd.resp[k];
                    loopl((int)r.act.size())
                        if(r.act[l].verb == ACT_SETSTAGE && r.act[l].n > 0)
                        {
                            acceptref ref; ref.graph = i; ref.node = j; ref.resp = k;
                            acceptindex[r.act[l].qid].push_back(ref);
                        }
                }
            }
        }
    }
    static int nqdefs() { return (int)qdefs.size(); }
    static int nqgraphs() { return (int)qgraphs.size(); }

    // ---- parse state (one load per process) ----
    struct qparse
    {
        int curq, curgraph, curnode;
        queststage *curstage;
        int errors;
        qparse() : curq(-1), curgraph(-1), curnode(-1), curstage(NULL), errors(0) {}
    };
    static qparse QP;

    static int qindexbyid(int qid)
    {
        if(!qindex.empty())
        {
            std::unordered_map<int, int>::const_iterator it = qindex.find(qid);
            return it == qindex.end() ? -1 : it->second;
        }
        loopi(nqdefs()) if(qdefs[i].qid == qid) return i;
        return -1;
    }
    static int gindexbyname(const char *name)
    {
        if(!gindex.empty())
        {
            std::unordered_map<std::string, int>::const_iterator it = gindex.find(name ? name : "");
            return it == gindex.end() ? -1 : it->second;
        }
        loopi(nqgraphs()) if(!strcmp(qgraphs[i].name, name)) return i;
        return -1;
    }
    static int nindexbyid(const dlggraph &g, const char *id)
    {
        loopi((int)g.nodes.size()) if(!strcmp(g.nodes[i].id, id)) return i;
        return -1;
    }

    static int opfromname(const char *s)
    {
        if(!strcmp(s, "=") || !strcmp(s, "==")) return CMP_EQ;
        if(!strcmp(s, ">=")) return CMP_GE;
        if(!strcmp(s, "<=")) return CMP_LE;
        if(!strcmp(s, "<"))  return CMP_LT;
        if(!strcmp(s, ">"))  return CMP_GT;
        return -1;
    }

    // Parse one condition from tokens[t..e). Returns tokens consumed, or -1.
    static int parsecond(const char **a, int t, int e, dlgcond &c, std::string &err)
    {
        memset(&c, 0, sizeof(c));
        c.verb = -1;
        if(t >= e) { err = "empty condition"; return -1; }
        const char *v = a[t];
        if(!strcmp(v, "quest") && e - t == 5 && !strcmp(a[t+2], "stage"))
        {
            c.verb = CND_STAGE; c.qid = atoi(a[t+1]);
            c.op = opfromname(a[t+3]); c.n = atoi(a[t+4]);
            if(c.op < 0) { err = "bad stage operator"; return -1; }
            return 5;
        }
        if(!strcmp(v, "hasitem") && e - t == 4)
        {
            c.verb = CND_HASITEM; copystring(c.item, a[t+1], sizeof(c.item));
            c.op = opfromname(a[t+2]); c.n = atoi(a[t+3]);
            if(c.op != CMP_GE && c.op != CMP_LT) { err = "hasitem takes >= or <"; return -1; }
            return 4;
        }
        if(!strcmp(v, "level") && e - t == 3)
        {
            c.verb = CND_LEVEL; c.op = opfromname(a[t+1]); c.n = atoi(a[t+2]);
            if(c.op != CMP_GE) { err = "level takes >="; return -1; }
            return 3;
        }
        if(!strcmp(v, "questdone") && e - t == 2)   { c.verb = CND_QUESTDONE; c.qid = atoi(a[t+1]); return 2; }
        if(!strcmp(v, "objready") && e - t == 2)    { c.verb = CND_OBJREADY;  c.qid = atoi(a[t+1]); return 2; }
        if(!strcmp(v, "recipes") && e - t == 3)
        {
            c.verb = CND_RECIPES; c.op = opfromname(a[t+1]); c.n = atoi(a[t+2]);
            if(c.op != CMP_GE && c.op != CMP_LT) { err = "recipes takes >= or <"; return -1; }
            return 3;
        }
        if(!strcmp(v, "cooldownready") && e - t == 2){ c.verb = CND_COOLDOWNREADY; c.qid = atoi(a[t+1]); return 2; }
        err = "unknown condition";
        return -1;
    }

    // Parse one action from tokens[t..e). Returns tokens consumed, or -1.
    // Flow keywords (goto/close) are handled by the response parser, not here.
    static int parseaction(const char **a, int t, int e, dlgaction &ac, std::string &err)
    {
        memset(&ac, 0, sizeof(ac));
        ac.verb = -1;
        if(t >= e) { err = "empty action"; return -1; }
        const char *v = a[t];
        if(!strcmp(v, "setstage") && e - t == 3)      { ac.verb = ACT_SETSTAGE; ac.qid = atoi(a[t+1]); ac.n = atoi(a[t+2]); return 3; }
        if(!strcmp(v, "completequest") && e - t == 2) { ac.verb = ACT_COMPLETEQUEST; ac.qid = atoi(a[t+1]); return 2; }
        if(!strcmp(v, "giveitem") && e - t == 3)      { ac.verb = ACT_GIVEITEM; copystring(ac.item, a[t+1], sizeof(ac.item)); ac.count = atoi(a[t+2]); return 3; }
        if(!strcmp(v, "takeitem") && e - t == 3)      { ac.verb = ACT_TAKEITEM; copystring(ac.item, a[t+1], sizeof(ac.item)); ac.count = atoi(a[t+2]); return 3; }
        if(!strcmp(v, "givexp") && e - t == 2)       { ac.verb = ACT_GIVEXP; ac.n = atoi(a[t+1]); return 2; }
        if(!strcmp(v, "givemoney") && e - t == 2)    { ac.verb = ACT_GIVEMONEY; ac.n = atoi(a[t+1]); return 2; }
        if(!strcmp(v, "bgqueue") && e - t == 2)     { ac.verb = ACT_BGQUEUE; copystring(ac.item, a[t+1], sizeof(ac.item)); return 2; }
        if(!strcmp(v, "givefetchxp") && e - t == 2)   { ac.verb = ACT_GIVEFETCHXP; ac.qid = atoi(a[t+1]); return 2; }
        if(!strcmp(v, "spawnchampion") && e - t == 1) { ac.verb = ACT_SPAWNCHAMPION; return 1; }
        if(!strcmp(v, "rollfetch") && e - t == 2)     { ac.verb = ACT_ROLLFETCH; ac.qid = atoi(a[t+1]); return 2; }
        err = "unknown action";
        return -1;
    }

    static bool qline(const char *cmd, int argc, const char *argv[], std::string &err)
    {
        #define QERR(...) do { \
            char _b[256]; formatstring(_b)(__VA_ARGS__); \
            err = _b; QP.errors++; return false; } while(0)
        #define NEEDQ() do { if(QP.curq < 0) QERR("'%s' outside any ss_quest", cmd); } while(0)
        #define NEEDSTAGE() do { NEEDQ(); if(!QP.curstage) QERR("'%s' outside any ss_stage", cmd); } while(0)
        #define NEEDNODE() do { if(QP.curnode < 0) QERR("'%s' outside any ss_node", cmd); } while(0)

        if(!strcmp(cmd, "ss_quest"))
        {
            if(argc != 1) QERR("ss_quest takes 1 arg");
            int qid = atoi(argv[0]);
            if(qid <= 0) QERR("bad quest id '%s'", argv[0]);
            if(qindexbyid(qid) >= 0) QERR("duplicate quest id %d", qid);
            qdefs.push_back(questdef());
            QP.curq = nqdefs() - 1; QP.curstage = NULL; QP.curnode = -1;
            qdefs[QP.curq].qid = qid;
            return true;
        }
        if(!strcmp(cmd, "ss_quest_key"))   { NEEDQ(); if(argc != 1) QERR("ss_quest_key takes 1 arg");
            loopi(nqdefs()) if(i != QP.curq && !strcmp(qdefs[i].key, argv[0])) QERR("duplicate quest key '%s'", argv[0]);
            copystring(qdefs[QP.curq].key, argv[0], sizeof(qdefs[QP.curq].key)); return true; }
        if(!strcmp(cmd, "ss_quest_name"))  { NEEDQ(); if(argc != 1) QERR("ss_quest_name takes 1 arg");
            copystring(qdefs[QP.curq].name, argv[0], sizeof(qdefs[QP.curq].name)); return true; }
        if(!strcmp(cmd, "ss_quest_giver")){ NEEDQ(); if(argc != 1) QERR("ss_quest_giver takes 1 arg");
            int ni = npcindexbyid(argv[0]);
            if(ni < 0) QERR("unknown npc id '%s'", argv[0]);
            qdefs[QP.curq].giver = ni; return true; }
        if(!strcmp(cmd, "ss_quest_final")){ NEEDQ(); if(argc != 1) QERR("ss_quest_final takes 1 arg");
            qdefs[QP.curq].finalstage = atoi(argv[0]); return true; }
        if(!strcmp(cmd, "ss_quest_repeat")){ NEEDQ(); if(argc != 1) QERR("ss_quest_repeat takes 1 arg");
            qdefs[QP.curq].repeatsec = atoi(argv[0]); return true; }
        if(!strcmp(cmd, "ss_quest_done")) { NEEDQ(); if(argc != 1) QERR("ss_quest_done takes 1 arg");
            copystring(qdefs[QP.curq].donetext, argv[0], sizeof(qdefs[QP.curq].donetext)); return true; }
        // Structured metadata (Dec 29 audit): ss_quest_level <n>,
        // ss_quest_requires <qid> [qid...], ss_quest_reward <xp> <copper>,
        // ss_quest_reward_item <item> <count>. Optional for legacy
        // content (level defaults 1, no prerequisites, no declared
        // reward); new quests declare all of it.
        if(!strcmp(cmd, "ss_quest_level")){ NEEDQ(); if(argc != 1) QERR("ss_quest_level takes 1 arg");
            qdefs[QP.curq].level = atoi(argv[0]);
            if(qdefs[QP.curq].level < 1) QERR("quest level must be >= 1"); return true; }
        if(!strcmp(cmd, "ss_quest_requires")){ NEEDQ(); if(argc < 1) QERR("ss_quest_requires takes 1+ qids");
            loopi(argc) { int rq = atoi(argv[i]); if(rq <= 0) QERR("bad prerequisite qid '%s'", argv[i]);
                qdefs[QP.curq].requires.push_back(rq); } return true; }
        if(!strcmp(cmd, "ss_quest_reward")){ NEEDQ(); if(argc != 2) QERR("ss_quest_reward takes <xp> <copper>");
            qdefs[QP.curq].rewardxp = atoi(argv[0]); qdefs[QP.curq].rewardcopper = atoi(argv[1]);
            if(qdefs[QP.curq].rewardxp < 0 || qdefs[QP.curq].rewardcopper < 0) QERR("reward must be >= 0"); return true; }
        if(!strcmp(cmd, "ss_quest_reward_item")){ NEEDQ(); if(argc != 2) QERR("ss_quest_reward_item takes <item> <count>");
            if(finditem(argv[0]) < 0) QERR("unknown reward item '%s'", argv[0]);
            copystring(qdefs[QP.curq].rewarditem, argv[0], sizeof(qdefs[QP.curq].rewarditem));
            qdefs[QP.curq].rewarditemcount = atoi(argv[1]);
            if(qdefs[QP.curq].rewarditemcount < 1) QERR("reward item count must be >= 1"); return true; }
        if(!strcmp(cmd, "ss_stage"))
        {
            NEEDQ(); if(argc != 1) QERR("ss_stage takes 1 arg");
            questdef &qd = qdefs[QP.curq];
            int s = atoi(argv[0]);
            if(s < 1) QERR("bad stage %d", s);
            loopi((int)qd.stages.size()) if(qd.stages[i].stage == s) QERR("duplicate stage %d", s);
            qd.stages.push_back(queststage());
            QP.curstage = &qd.stages.back();
            QP.curstage->stage = s;
            QP.curstage->journal[0] = '\0';
            return true;
        }
        if(!strcmp(cmd, "ss_objective"))
        {
            // Each ss_objective line APPENDS one objective to the stage
            // (Dec 29 audit: multi-objective stages, WoW-style). Legacy
            // single-objective content is unchanged.
            NEEDSTAGE(); if(argc < 1) QERR("ss_objective takes args");
            queststage &st = *QP.curstage;
            questobjective ob; ob.objtype = QOBJ_NONE; ob.objarg[0] = '\0'; ob.objcount = 0;
            if(!strcmp(argv[0], "kill") && argc == 3)
            {
                ob.objtype = QOBJ_KILL; copystring(ob.objarg, argv[1], sizeof(ob.objarg));
                ob.objcount = atoi(argv[2]);
                if(ob.objcount < 1) QERR("kill count must be >= 1");
            }
            else if(!strcmp(argv[0], "collect") && argc == 3)
            {
                // collect <item> <count>: progress is the bag count, so
                // mining/crafting/gathering quests track live with no
                // extra persisted counter.
                if(finditem(argv[1]) < 0) QERR("unknown collect item '%s'", argv[1]);
                ob.objtype = QOBJ_COLLECT; copystring(ob.objarg, argv[1], sizeof(ob.objarg));
                ob.objcount = atoi(argv[2]);
                if(ob.objcount < 1) QERR("collect count must be >= 1");
            }
            else if(!strcmp(argv[0], "fetch") && argc == 2 && !strcmp(argv[1], "rolled"))
            {
                ob.objtype = QOBJ_FETCH;
            }
            else if(!strcmp(argv[0], "talk") && argc == 2)
            {
                if(npcindexbyid(argv[1]) < 0) QERR("unknown npc id '%s'", argv[1]);
                ob.objtype = QOBJ_TALK; copystring(ob.objarg, argv[1], sizeof(ob.objarg));
                ob.objcount = 1;
            }
            // Call to Arms battleground objectives (Nov 1):
            //   bgkill <count>    - fell <count> enemy combatants in battlegrounds
            //   bgwin <mode>      - win a battleground ("any" = any mode, else "ctf"/"koth"/"tff")
            //   bgwinmodes <count>- win <count> DISTINCT modes (tracked in rpg_bgmodewins)
            else if(!strcmp(argv[0], "bgkill") && argc == 2)
            {
                ob.objtype = QOBJ_BGKILL;
                ob.objcount = atoi(argv[1]);
                if(ob.objcount < 1) QERR("bgkill count must be >= 1");
            }
            else if(!strcmp(argv[0], "bgwin") && argc == 2)
            {
                ob.objtype = QOBJ_BGWIN; copystring(ob.objarg, argv[1], sizeof(ob.objarg));
                ob.objcount = 1;
            }
            else if(!strcmp(argv[0], "bgwinmodes") && argc == 2)
            {
                ob.objtype = QOBJ_BGWINALL;
                ob.objcount = atoi(argv[1]);
                if(ob.objcount < 1) QERR("bgwinmodes count must be >= 1");
            }
            // Gathering (Dec 29, mining): gather <itemid> <count>, e.g.
            // gather copper_ore 5 for the smith's first quest. Progress
            // is questongather yields only, never bag contents.
            else if(!strcmp(argv[0], "gather") && argc == 3)
            {
                if(finditem(argv[1]) < 0) QERR("gather objective names unknown item '%s'", argv[1]);
                ob.objtype = QOBJ_GATHER; copystring(ob.objarg, argv[1], sizeof(ob.objarg));
                ob.objcount = atoi(argv[2]);
                if(ob.objcount < 1) QERR("gather count must be >= 1");
            }
            else if(!strcmp(argv[0], "none") && argc == 1) { ob.objtype = QOBJ_NONE; }
            else QERR("bad ss_objective");
            st.objectives.push_back(ob);
            return true;
        }
        if(!strcmp(cmd, "ss_journal"))
        {
            NEEDSTAGE(); if(argc != 1) QERR("ss_journal takes 1 arg");
            copystring(QP.curstage->journal, argv[0], sizeof(QP.curstage->journal));
            return true;
        }
        if(!strcmp(cmd, "ss_fetch_pool"))
        {
            NEEDQ(); if(argc < 1) QERR("ss_fetch_pool takes 1+ items");
            questdef &qd = qdefs[QP.curq];
            qd.pool.clear();
            loopi(argc)
            {
                // Oct 21: one unknown pool item used to fail the WHOLE quest
                // content load (nqdefs/nqgraphs zeroed), leaving every NPC
                // with "nothing to say" at talk time. Skip it loudly instead;
                // quest 6 rolls from whatever is left. An emptied pool still
                // fails validation ("repeatable with empty fetch pool").
                if(finditem(argv[i]) < 0)
                {
                    conoutf("rpg: quests: warning: quest %d: unknown pool item '%s' skipped", qd.qid, argv[i]);
                    continue;
                }
                std::array<char, 64> item; item.fill('\0');
                copystring(item.data(), argv[i], (int)item.size());
                qd.pool.push_back(item);
            }
            return true;
        }
        if(!strcmp(cmd, "ss_fetch_amount"))
        {
            NEEDQ(); if(argc != 2) QERR("ss_fetch_amount takes 2 args");
            qdefs[QP.curq].poolmin = atoi(argv[0]);
            qdefs[QP.curq].poolmax = atoi(argv[1]);
            if(qdefs[QP.curq].poolmin < 1 || qdefs[QP.curq].poolmax < qdefs[QP.curq].poolmin)
                QERR("bad fetch amount range");
            return true;
        }
        if(!strcmp(cmd, "ss_dialogue"))
        {
            if(argc != 1) QERR("ss_dialogue takes 1 arg");
            if(gindexbyname(argv[0]) >= 0) QERR("duplicate dialogue '%s'", argv[0]);
            qgraphs.push_back(dlggraph());
            QP.curgraph = nqgraphs() - 1; QP.curnode = -1; QP.curq = -1; QP.curstage = NULL;
            copystring(qgraphs[QP.curgraph].name, argv[0], sizeof(qgraphs[QP.curgraph].name));
            return true;
        }
        if(!strcmp(cmd, "ss_node"))
        {
            if(QP.curgraph < 0) QERR("ss_node outside any ss_dialogue");
            if(argc != 1) QERR("ss_node takes 1 arg");
            dlggraph &g = qgraphs[QP.curgraph];
            if(nindexbyid(g, argv[0]) >= 0) QERR("duplicate node '%s'", argv[0]);
            g.nodes.push_back(dlgnode());
            QP.curnode = (int)g.nodes.size() - 1;
            copystring(g.nodes[QP.curnode].id, argv[0], sizeof(g.nodes[QP.curnode].id));
            return true;
        }
        if(!strcmp(cmd, "ss_nodewhen"))
        {
            NEEDNODE();
            dlgnode &nd = qgraphs[QP.curgraph].nodes[QP.curnode];
            std::vector<const char*> a;
            loopi(argc) a.push_back(argv[i]);
            dlgcond c;
            if(parsecond(&a[0], 0, argc, c, err) < 0) { QP.errors++; return false; }
            nd.when.push_back(c);
            return true;
        }
        if(!strcmp(cmd, "ss_nodequest"))
        {
            NEEDNODE(); if(argc != 1) QERR("ss_nodequest takes 1 arg");
            int qid = atoi(argv[0]);
            if(!validquest(qid)) QERR("ss_nodequest: unknown quest %d", qid);
            qgraphs[QP.curgraph].nodes[QP.curnode].quest = qid;
            return true;
        }
        if(!strcmp(cmd, "ss_say"))
        {
            NEEDNODE(); if(argc != 1) QERR("ss_say takes 1 arg");
            dlgnode &nd = qgraphs[QP.curgraph].nodes[QP.curnode];
            nd.say.push_back(std::string(argv[0]));
            return true;
        }
        if(!strcmp(cmd, "ss_response"))
        {
            NEEDNODE(); if(argc < 3) QERR("ss_response needs text, ->, and an action/flow");
            dlgnode &nd = qgraphs[QP.curgraph].nodes[QP.curnode];
            nd.resp.push_back(dlgresponse());
            dlgresponse &r = nd.resp.back();
            copystring(r.text, argv[0], sizeof(r.text));
            if(!r.text[0]) QERR("empty response text");
            // [? cond [; cond]*] -> action [; action]* [; goto "node" | ; close]
            std::vector<const char*> a;
            loopi(argc) a.push_back(argv[i]);
            int t = 1;
            if(t < argc && !strcmp(a[t], "?"))
            {
                t++;
                int seg = t;
                while(t < argc && strcmp(a[t], "->"))
                {
                    if(!strcmp(a[t], ";"))
                    {
                        dlgcond c;
                        if(parsecond(&a[0], seg, t, c, err) < 0) { QP.errors++; return false; }
                        r.cond.push_back(c); seg = t + 1;
                    }
                    t++;
                }
                if(seg < t)
                {
                    dlgcond c;
                    if(parsecond(&a[0], seg, t, c, err) < 0) { QP.errors++; return false; }
                    r.cond.push_back(c);
                }
            }
            if(t >= argc || strcmp(a[t], "->")) QERR("ss_response missing '->'");
            t++;
            int seg = t;
            bool closed = false;
            while(true)
            {
                while(t < argc && strcmp(a[t], ";")) t++;
                // segment [seg, t)
                if(seg < t)
                {
                    if(!strcmp(a[seg], "goto"))
                    {
                        if(t - seg != 2) QERR("goto takes a node id");
                        if(r.gotonode[0] || r.close) QERR("response has two flows");
                        copystring(r.gotonode, a[seg+1], sizeof(r.gotonode));
                    }
                    else if(!strcmp(a[seg], "close") && t - seg == 1)
                    {
                        if(r.gotonode[0] || r.close) QERR("response has two flows");
                        r.close = true;
                    }
                    else
                    {
                        dlgaction ac;
                        if(parseaction(&a[0], seg, t, ac, err) < 0) { QP.errors++; return false; }
                        r.act.push_back(ac);
                    }
                }
                if(t >= argc) break;
                seg = t + 1; t++;
                closed = true;
            }
            if(!r.gotonode[0] && !r.close) QERR("response needs a flow (goto or close)");
            (void)closed;
            return true;
        }
        QERR("unknown command '%s'", cmd);
        #undef QERR
        #undef NEEDQ
        #undef NEEDSTAGE
        #undef NEEDNODE
    }

    // Cross-reference validation after the parse. Returns true when clean.
    static bool validatequests()
    {
        int errs = 0;
        #define VERR(...) do { conoutf("rpg: quests: " __VA_ARGS__); errs++; } while(0)
        loopi(nqdefs())
        {
            questdef &qd = qdefs[i];
            if(!qd.name[0]) { VERR("quest %d: missing ss_quest_name", qd.qid); }
            if(!qd.key[0]) { VERR("quest %d: missing ss_quest_key", qd.qid); }
            if(qd.giver < 0) { VERR("quest %d: missing ss_quest_giver", qd.qid); }
            if(qd.finalstage < 1) { VERR("quest %d: bad ss_quest_final", qd.qid); }
            if(qd.stages.empty()) { VERR("quest %d: no stages", qd.qid); }
            if(!qd.donetext[0]) { VERR("quest %d: missing ss_quest_done", qd.qid); }
            // the giver's dialogue graph must exist
            if(qd.giver >= 0)
            {
                const npcdef *npc = npcat(qd.giver);
                if(!npc || gindexbyname(npc->dialogue) < 0)
                    VERR("quest %d: giver npc has no dialogue graph '%s'", qd.qid, npc ? npc->dialogue : "?");
            }
            loopj((int)qd.stages.size())
            {
                queststage &st = qd.stages[j];
                if(st.stage >= qd.finalstage) VERR("quest %d stage %d: objective stage must be below ss_quest_final %d", qd.qid, st.stage, qd.finalstage);
                if(!st.journal[0]) VERR("quest %d stage %d: missing ss_journal", qd.qid, st.stage);
                if(st.objectives.empty()) VERR("quest %d stage %d: no ss_objective", qd.qid, st.stage);
                int counters = 0;
                loopk((int)st.objectives.size())
                {
                    const questobjective &ob = st.objectives[k];
                    if(ob.objtype == QOBJ_FETCH && qd.repeatsec <= 0)
                        VERR("quest %d stage %d: fetch objective needs ss_quest_repeat", qd.qid, st.stage);
                    if(ob.objtype == QOBJ_KILL || ob.objtype == QOBJ_BGKILL ||
                       ob.objtype == QOBJ_BGWIN || ob.objtype == QOBJ_BGWINALL ||
                       ob.objtype == QOBJ_GATHER) counters++;
                }
                if(counters > 1)
                    VERR("quest %d stage %d: %d counter objectives share one progress counter (max 1)", qd.qid, st.stage, counters);
            }
            loopj((int)qd.requires.size())
            {
                if(qd.requires[j] == qd.qid) VERR("quest %d: requires itself", qd.qid);
                else if(qindexbyid(qd.requires[j]) < 0) VERR("quest %d: unknown prerequisite quest %d", qd.qid, qd.requires[j]);
            }
            if(qd.repeatsec > 0)
            {
                if(qd.pool.empty()) VERR("quest %d: repeatable with empty fetch pool", qd.qid);
                if(qd.poolmin < 1 || qd.poolmax < qd.poolmin) VERR("quest %d: bad fetch amount", qd.qid);
            }
        }
        loopi(nqgraphs())
        {
            dlggraph &g = qgraphs[i];
            if(g.nodes.empty()) { VERR("dialogue '%s': no nodes", g.name); continue; }
            // goto targets (referenced by responses); no-when nodes that are
            // NOT goto targets are entry fallbacks and must come last.
            std::vector<char> isgototarget(g.nodes.size(), 0);
            loopj((int)g.nodes.size()) loopk((int)g.nodes[j].resp.size())
                if(g.nodes[j].resp[k].gotonode[0])
                {
                    int t = nindexbyid(g, g.nodes[j].resp[k].gotonode);
                    if(t >= 0) isgototarget[t] = true;
                }
            bool seenfallback = false;
            loopj((int)g.nodes.size())
            {
                dlgnode &nd = g.nodes[j];
                if(nd.say.empty()) VERR("dialogue '%s' node '%s': no ss_say", g.name, nd.id);
                if(nd.resp.empty()) VERR("dialogue '%s' node '%s': no ss_response", g.name, nd.id);
                if(nd.when.empty() && !isgototarget[j])
                {
                    if(seenfallback) VERR("dialogue '%s': only one fallback node allowed ('%s')", g.name, nd.id);
                    if(j != (int)g.nodes.size() - 1) VERR("dialogue '%s': fallback node '%s' must be last", g.name, nd.id);
                    seenfallback = true;
                }
                // condition/action cross-refs
                loopk((int)nd.when.size())
                {
                    const dlgcond &c = nd.when[k];
                    if((c.verb == CND_STAGE || c.verb == CND_QUESTDONE || c.verb == CND_OBJREADY || c.verb == CND_COOLDOWNREADY) && !validquest(c.qid))
                        VERR("dialogue '%s' node '%s': unknown quest %d", g.name, nd.id, c.qid);
                    if(c.verb == CND_HASITEM && finditem(c.item) < 0)
                        VERR("dialogue '%s' node '%s': unknown item '%s'", g.name, nd.id, c.item);
                }
                loopk((int)nd.resp.size())
                {
                    const dlgresponse &r = nd.resp[k];
                    if(r.gotonode[0] && nindexbyid(g, r.gotonode) < 0)
                        VERR("dialogue '%s' node '%s': goto unknown node '%s'", g.name, nd.id, r.gotonode);
                    loopl((int)r.cond.size())
                    {
                        const dlgcond &c = r.cond[l];
                        if((c.verb == CND_STAGE || c.verb == CND_QUESTDONE || c.verb == CND_OBJREADY || c.verb == CND_COOLDOWNREADY) && !validquest(c.qid))
                            VERR("dialogue '%s' node '%s' resp %d: unknown quest %d", g.name, nd.id, k, c.qid);
                        if(c.verb == CND_HASITEM && finditem(c.item) < 0)
                            VERR("dialogue '%s' node '%s' resp %d: unknown item '%s'", g.name, nd.id, k, c.item);
                    }
                    loopl((int)r.act.size())
                    {
                        const dlgaction &a = r.act[l];
                        if((a.verb == ACT_SETSTAGE || a.verb == ACT_COMPLETEQUEST || a.verb == ACT_GIVEFETCHXP || a.verb == ACT_ROLLFETCH) && !validquest(a.qid))
                            VERR("dialogue '%s' node '%s' resp %d: unknown quest %d", g.name, nd.id, k, a.qid);
                        if(a.verb == ACT_SETSTAGE)
                        {
                            const questdef *qd = questdefbyid(a.qid);
                            if(qd && (a.n < 0 || a.n > qd->finalstage))
                                VERR("dialogue '%s' node '%s' resp %d: stage %d out of range for quest %d", g.name, nd.id, k, a.n, a.qid);
                        }
                        if((a.verb == ACT_GIVEITEM || a.verb == ACT_TAKEITEM) && strcmp(a.item, "rolled") && finditem(a.item) < 0)
                            VERR("dialogue '%s' node '%s' resp %d: unknown item '%s'", g.name, nd.id, k, a.item);
                        if((a.verb == ACT_GIVEITEM || a.verb == ACT_TAKEITEM) && a.count < 1)
                            VERR("dialogue '%s' node '%s' resp %d: bad count", g.name, nd.id, k);
                        if(a.verb == ACT_GIVEXP && a.n < 1)
                            VERR("dialogue '%s' node '%s' resp %d: bad xp", g.name, nd.id, k);
                    }
                }
            }
        }
        loopi(nqdefs())
        {
            questdef &qd = qdefs[i];
            if(!questrewarddeclared(&qd))
                VERR("quest %d: declared reward (xp %d, copper %d, item '%s' x%d) is not granted by any completing response",
                     qd.qid, qd.rewardxp, qd.rewardcopper, qd.rewarditem, qd.rewarditemcount);
            // prerequisite cycle check (DFS over requires)
            std::vector<int> stack(qd.requires.begin(), qd.requires.end());
            std::vector<int> seen;
            while(!stack.empty())
            {
                int cur = stack.back(); stack.pop_back();
                if(cur == qd.qid) { VERR("quest %d: prerequisite cycle", qd.qid); break; }
                bool dup = false;
                loopj((int)seen.size()) if(seen[j] == cur) dup = true;
                if(dup) continue;
                seen.push_back(cur);
                const questdef *cd = questdefbyid(cur);
                if(cd) loopj((int)cd->requires.size()) stack.push_back(cd->requires[j]);
            }
        }
        #undef VERR
        return errs == 0;
    }

    bool loadquests()
    {
        // Already loaded: do not re-parse (giver indices must keep matching
        // the NPC table quests were resolved against; later non-quest maps
        // must not zero the tables). Not yet loaded: start clean and parse,
        // so a failed attempt retries on the next map change instead of
        // disabling quests for the whole session.
        if(nqdefs() > 0 && nqgraphs() > 0) return true;
        if(!contentfileexists("data/rpg/quests.cfg"))
        {
            conoutf(CON_ERROR, "rpg: LOAD CHECK FAILED: data/rpg/quests.cfg missing/unreadable - quest content disabled (check file permissions for the server user)");
            return false;
        }
        std::string err;
        qdefs.clear(); qgraphs.clear(); qindex.clear(); gindex.clear(); acceptindex.clear();
        QP = qparse();
        if(!parsecontentfile("data/rpg/quests.cfg", qline, err))
        {
            conoutf(CON_ERROR, "rpg: LOAD CHECK FAILED: quests.cfg parse failed: %s - quest content disabled", err.c_str());
            qdefs.clear(); qgraphs.clear(); qindex.clear(); gindex.clear(); acceptindex.clear();
            return false;
        }
        if(!validatequests())
        {
            conoutf(CON_ERROR, "rpg: LOAD CHECK FAILED: quests validation failed - quest content disabled (often items.cfg unreadable, see content log above)");
            qdefs.clear(); qgraphs.clear(); qindex.clear(); gindex.clear(); acceptindex.clear();
            return false;
        }
        buildquestindexes();
        int nnodes = 0;
        loopi(nqgraphs()) nnodes += (int)qgraphs[i].nodes.size();
        conoutf("rpg: quests: %d quests, %d dialogue graphs (%d nodes) loaded from data/rpg", nqdefs(), nqgraphs(), nnodes);
        return true;
    }

    int questdefcount() { return nqdefs(); }
    int dlgnode_selectentry(const dlggraph *g, const char *name)
    {
        if(!g || !name || !name[0] || g->nodes.empty()) return -1;
        loopi((int)g->nodes.size())
        {
            const dlgnode &nd = g->nodes[i];
            if(nd.when.empty())
            {
                // Goto-only nodes never match at entry; the fallback (last
                // node) always does. (Validation guarantees the shape.)
                if(i == (int)g->nodes.size() - 1) return i;
                continue;
            }
            bool ok = true;
            loopj((int)nd.when.size()) if(!dlgcondmet(name, nd.when[j])) { ok = false; break; }
            if(ok) return i;
        }
        return -1;
    }
    const questdef *questdefbyid(int qid) { int i = qindexbyid(qid); return i < 0 ? NULL : &qdefs[i]; }
    const questdef *questdefbyindex(int i) { return (i >= 0 && i < nqdefs()) ? &qdefs[i] : NULL; }
    const dlggraph *questgraph(const char *name) { int i = name ? gindexbyname(name) : -1; return i < 0 ? NULL : &qgraphs[i]; }
    const queststage *queststageof(const questdef *qd, int stage)
    {
        if(!qd) return NULL;
        loopi((int)qd->stages.size()) if(qd->stages[i].stage == stage) return &qd->stages[i];
        return NULL;
    }

    // Server-side condition evaluation (the client never evaluates these).
    static bool cmpapply(int op, int a, int b)
    {
        switch(op)
        {
            case CMP_EQ: return a == b;
            case CMP_GE: return a >= b;
            case CMP_LE: return a <= b;
            case CMP_LT: return a < b;
            case CMP_GT: return a > b;
        }
        return false;
    }
    bool dlgcondmet(const char *name, const dlgcond &c)
    {
        if(!name || !name[0]) return false;
        switch(c.verb)
        {
            case CND_STAGE:      return cmpapply(c.op, queststate(name, c.qid), c.n);
            case CND_HASITEM:    return cmpapply(c.op, itemcount(name, c.item), c.n);
            case CND_LEVEL:
            {
                int level = 1, xp = 0;
                getstats(name, level, xp);
                return cmpapply(c.op, level, c.n);
            }
            case CND_QUESTDONE:  return questiscomplete(name, c.qid);
            case CND_RECIPES:    return cmpapply(c.op, craftrecipecount(), c.n);
            case CND_OBJREADY: return questobjready(name, c.qid);
            case CND_COOLDOWNREADY: return repeatableready(name, c.qid);
        }
        return false;
    }

    // $var substitution for node text. $progress/$target (kill stages),
    // $amount/$item (fetch roll), $name (character).
    void questtextsubst(const char *name, int qid, const char *in, char *out, int outlen)
    {
        if(!in || !out || outlen <= 0) return;
        string amount = "", item = "", progress = "", target = ""; // formatstring writes at MAXSTRLEN-1
        int have = 0, need = 0;
        const questdef *qd = questdefbyid(qid);
        if(qd)
        {
            const queststage *qs = queststageof(qd, queststate(name, qid));
            bool hasfetch = false, hascounter = false;
            if(qs) loopi((int)qs->objectives.size())
            {
                int t = qs->objectives[i].objtype;
                if(t == QOBJ_FETCH) hasfetch = true;
                if(t == QOBJ_KILL || t == QOBJ_BGKILL || t == QOBJ_BGWIN || t == QOBJ_BGWINALL || t == QOBJ_GATHER) hascounter = true;
            }
            if(qs && hasfetch)
            {
                char ri[64]; int ra = 0;
                if(repeatableget(name, qid, ri, sizeof(ri), &ra))
                {
                    formatstring(amount)("%d", ra);
                    int iid = finditem(ri);
                    // DIAGNOSTIC ONLY (v0.1.128, Maren crash): log the fetch substitution.
                    diaglog("rpg: dlgdiag: questtextsubst qid %d rolled '%s' x%d itemid %d", qid, ri, ra, iid);
                    copystring(item, iid >= 0 ? itemname(iid) : ri, sizeof(item));
                    have = itemcount(name, ri);
                    if(have > ra) have = ra;
                    formatstring(progress)("%d", have);
                    formatstring(target)("%d", ra);
                }
                else diaglog("rpg: dlgdiag: questtextsubst qid %d NO ROLL (repeatableget false)", qid);
            }
            else if(qs && hascounter)
            {
                questprogress(name, qid, have, need);
                formatstring(progress)("%d", have);
                formatstring(target)("%d", need);
            }
        }
        const char *p = in;
        char *o = out;
        int left = outlen - 1;
        while(*p && left > 0)
        {
            const char *rep = NULL;
            int replen = 0;
            if(*p == '$')
            {
                if(!strncmp(p, "$progress", 9))      { rep = progress; replen = 9; }
                else if(!strncmp(p, "$target", 7))   { rep = target;   replen = 7; }
                else if(!strncmp(p, "$amount", 7))   { rep = amount;   replen = 7; }
                else if(!strncmp(p, "$item", 5))     { rep = item;     replen = 5; }
                else if(!strncmp(p, "$name", 5))     { rep = name ? name : ""; replen = 5; }
            }
            if(rep)
            {
                int rl = (int)strlen(rep);
                if(rl > left) rl = left;
                memcpy(o, rep, rl); o += rl; left -= rl;
                p += replen;
            }
            else { *o++ = *p++; left--; }
        }
        *o = '\0';
    }

    // --- quest pools (Dec 11; Dec 29 audit): see rpg.h. Availability
    // evaluates only this quest's indexed offer responses, plus the
    // structured level/prerequisite gates.
    bool questobjready(const char *name, int qid)
    {
        const questdef *qd = questdefbyid(qid);
        if(!qd || !name || !name[0]) return false;
        int st = queststate(name, qid);
        const queststage *qs = queststageof(qd, st);
        if(!qs || st <= 0 || st == qd->finalstage) return false;
        loopi((int)qs->objectives.size())
        {
            const questobjective &ob = qs->objectives[i];
            switch(ob.objtype)
            {
                case QOBJ_NONE: case QOBJ_TALK: break; // talking IS the turn-in
                case QOBJ_COLLECT:
                    if(itemcount(name, ob.objarg) < ob.objcount) return false;
                    break;
                case QOBJ_FETCH:
                {
                    char item[64]; int amount = 0;
                    if(!repeatableget(name, qid, item, sizeof(item), &amount)) return false;
                    if(itemcount(name, item) < amount || amount <= 0) return false;
                    break;
                }
                default: // counter objectives share the progress counter
                {
                    int have = 0, need = 0;
                    questprogress(name, qid, have, need);
                    if(need <= 0 || have < need) return false;
                    break;
                }
            }
        }
        return true;
    }
    bool questeligible(const char *name, int qid)
    {
        const questdef *qd = questdefbyid(qid);
        if(!qd || !name || !name[0]) return false;
        if(queststate(name, qid) != 0) return false; // active or completed
        int level = 1, xp = 0;
        getstats(name, level, xp);
        if(level < qd->level) return false;
        loopi((int)qd->requires.size())
            if(!questiscomplete(name, qd->requires[i])) return false;
        if(qd->repeatsec > 0 && !repeatableready(name, qid)) return false;
        return true;
    }
    static bool questofferopen(const char *name, int qid)
    {
        std::unordered_map<int, std::vector<acceptref> >::const_iterator it = acceptindex.find(qid);
        if(it == acceptindex.end()) return false;
        loopi((int)it->second.size())
        {
            const acceptref &ref = it->second[i];
            const dlgnode &nd = qgraphs[ref.graph].nodes[ref.node];
            bool ok = true;
            loopj((int)nd.when.size()) if(!dlgcondmet(name, nd.when[j])) { ok = false; break; }
            if(!ok) continue;
            const dlgresponse &r = nd.resp[ref.resp];
            loopj((int)r.cond.size()) if(!dlgcondmet(name, r.cond[j])) { ok = false; break; }
            if(ok) return true;
        }
        return false;
    }
    bool questavailable(const char *name, int qid)
    {
        if(!questeligible(name, qid)) return false;
        return questofferopen(name, qid);
    }
    // Declared-reward audit: some completing response (completequest
    // or setstage to final) must grant at least the declared xp and
    // copper, and the declared item when one is named. Choice-reward
    // quests declare xp/copper only; the item choice stays dialogue.
    bool questrewarddeclared(const questdef *qd)
    {
        if(!qd) return false;
        if(qd->rewardxp <= 0 && qd->rewardcopper <= 0 && !qd->rewarditem[0]) return true;
        bool anycompletes = false;
        loopi(nqgraphs())
        {
            const dlggraph &g = qgraphs[i];
            loopj((int)g.nodes.size()) loopk((int)g.nodes[j].resp.size())
            {
                const dlgresponse &r = g.nodes[j].resp[k];
                bool completes = false; int xp = 0, copper = 0, itemn = 0;
                loopl((int)r.act.size())
                {
                    const dlgaction &a = r.act[l];
                    if(a.verb == ACT_COMPLETEQUEST && a.qid == qd->qid) completes = true;
                    if(a.verb == ACT_SETSTAGE && a.qid == qd->qid && a.n == qd->finalstage) completes = true;
                    if(a.verb == ACT_GIVEXP) xp += a.n;
                    if(a.verb == ACT_GIVEMONEY) copper += a.n;
                    if(a.verb == ACT_GIVEITEM && qd->rewarditem[0] && !strcmp(a.item, qd->rewarditem)) itemn += a.count;
                    if(a.verb == ACT_GIVEFETCHXP) xp = qd->rewardxp; // rolled fetch xp: amount is data-driven
                }
                if(completes) anycompletes = true;
                if(completes && xp >= qd->rewardxp && copper >= qd->rewardcopper &&
                   (!qd->rewarditem[0] || itemn >= qd->rewarditemcount)) return true;
            }
        }
        // No completing dialogue response: completion is external
        // (crafting hook, fetch reset), so there is nothing to
        // cross-check against; the declaration is the preview only.
        return !anycompletes;
    }
    int questpoolof(const char *name, int qid)
    {
        const questdef *qd = questdefbyid(qid);
        if(!qd || !name || !name[0]) return QUESTPOOL_NONE;
        int st = queststate(name, qid);
        if(st == qd->finalstage) return QUESTPOOL_COMPLETED;
        if(st > 0) return QUESTPOOL_ACTIVE;
        if(questavailable(name, qid)) return QUESTPOOL_AVAILABLE;
        // Structured gates (level/prerequisites) unmet on a quest that
        // has an accept response somewhere: grey ! / journal "locked"
        // row, WoW-style. Dialogue conditions are NOT consulted here:
        // chain offers hide behind questdone node-whens, so requiring
        // the offer to be open would make Locked unreachable exactly
        // for the chained quests it exists to explain. A repeatable
        // on cooldown (gates met) stays NONE, not locked.
        {
            int level = 1, xp = 0;
            getstats(name, level, xp);
            bool gatesmet = level >= qd->level;
            loopi((int)qd->requires.size()) if(!questiscomplete(name, qd->requires[i])) gatesmet = false;
            if(!gatesmet && acceptindex.find(qid) != acceptindex.end()) return QUESTPOOL_LOCKED;
        }
        return QUESTPOOL_NONE;
    }
    int questpool(const char *name, int pool, questpoolentry *out, int max)
    {
        if(!name || !name[0] || !out || max <= 0) return 0;
        int n = 0;
        loopi(nqdefs())
        {
            if(n >= max) break;
            const questdef *qd = &qdefs[i];
            if(questpoolof(name, qd->qid) != pool) continue;
            questpoolentry &e = out[n++];
            e.qid = qd->qid;
            e.pool = pool;
            e.stage = queststate(name, qd->qid);
            questprogress(name, qd->qid, e.have, e.need);
            e.giver = qd->giver;
        }
        return n;
    }
}
