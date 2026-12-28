local ffi = require "ffi"

ffi.cdef [[
    void sendServerMessage(const char *msg);
    void sendServerMessageTo(int cn, const char *msg);
    void startServer();
    void shutdownFinished();
    int getPrivilege(int cn);
    unsigned long getIp(int cn);
    const char *getDisplayName(int cn);
    void sendMapTo(int cn);

    struct GameMode
    {
        int id;
        int flags;
        const char *name;
        const char *shortName;
        const char *description;
    };

    int getGameModeId();
    struct GameMode *getGameModeInfo(int id);

    const char *getMapName();
    int getPlayerCount();
    int getTimeLeft();
    const char *getVersionString();
    const char *getVersionDate();
    int getProtocolVersion();

    bool checkpassword(int cn, const char *wanted, const char *given);

    void        set_dbgfs(int dbgfs);
    int         get_dbgfs();
    
    void        set_maxclients(int maxclients);
    int         get_maxclients();
    
    void        set_serveruprate(int serveruprate);
    int         get_serveruprate();
    
    void        set_serverip(const char *serverip);
    const char *get_serverip();
    
    void        set_serverport(int serverport);
    int         get_serverport();

    // Battleground instances (Dec 7, 2026): startup map/mode from server.lua.
    // Auto-generated FFI accessors for the startmap/startmode VARs
    // (shared/command_server.h). Set before the server starts; read by
    // serverinit() to load the instance onto its battleground.
    void        set_startmap(const char *map);
    const char *get_startmap();
    void        set_startmode(int mode);
    int         get_startmode();

    // Battleground instances (Step D, Dec 8, 2026): queue -> redirect.
    // Auto-generated FFI accessors for the redirect VARs (server.cpp).
    // The Lua bginstances module polls/sets these: the world answers a
    // queue end with an instance address (go/ip/port/id) or a failure,
    // and an instance arms its match start when the master says it is
    // queueing. get_bg_match_active / get_bg_match_starting are custom
    // EXPORTs (server.cpp) so the instance module can flip the master
    // status idle -> in_progress -> idle without a gap.
    int         get_bg_redirect_state();
    int         get_bg_redirect_count();
    void        set_bg_redirect_go(int go);
    int         get_bg_redirect_go();
    void        set_bg_redirect_ip(const char *ip);
    const char *get_bg_redirect_ip();
    void        set_bg_redirect_port(int port);
    int         get_bg_redirect_port();
    void        set_bg_redirect_id(int id);
    int         get_bg_redirect_id();
    void        set_bg_redirect_failed(int failed);
    int         get_bg_redirect_failed();
    void        set_bg_redirect_armed(int armed);
    int         get_bg_redirect_armed();
    void        set_bg_world_ip(const char *ip);
    const char *get_bg_world_ip();
    void        set_bg_world_port(int port);
    int         get_bg_world_port();
    int         get_bg_match_active();
    int         get_bg_match_starting();

    // Battleground load balancing (Dec 13, 2026): reservation channel
    // (world reserves a pool instance when a queue forms), release
    // channel (dissolved queue hands its instance back), and the
    // assigned mode/map the instance preloads. Auto-generated FFI
    // accessors for the VARs in server.cpp.
    int         get_bg_reserve_state();
    void        set_bg_reserve_go(int go);
    int         get_bg_reserve_go();
    void        set_bg_reserve_ip(const char *ip);
    const char *get_bg_reserve_ip();
    void        set_bg_reserve_port(int port);
    int         get_bg_reserve_port();
    void        set_bg_reserve_id(int id);
    int         get_bg_reserve_id();
    void        set_bg_reserve_failed(int failed);
    int         get_bg_reserve_failed();
    void        set_bg_release_id(int id);
    int         get_bg_release_id();
    void        set_bg_assign_mode(int mode);
    int         get_bg_assign_mode();
    void        set_bg_assign_map(const char *map);
    const char *get_bg_assign_map();

    // Battleground instances (Step D test-only, Dec 8, 2026): join a
    // named client to the BG queue from Lua (the bgtest module). The live
    // test cannot drive Lady Abbott's dialogue from a scripted client.
    int         bg_test_queue_join(const char *name, const char *modestr);

    // Battleground instances (Step D test-only, Dec 8, 2026): leave the
    // BG match for a named client from Lua (the bgtest module, instance
    // side). Proves the instance -> world return redirect without
    // waiting out a full 10-minute match.
    int         bg_test_leave(const char *name);

    // Battleground match results (Step E, Dec 8, 2026): the instance
    // reports its match result to the master; the world banks Embers.
    // bg_results_json returns "" when no result is ready, else a JSON
    // object {winner, score1, score2, ended_at, map, bg_type,
    // players:[{name, team, embers, won}]}. bg_results_clear drops it
    // after a successful master POST. bg_bank_embers banks `amount`
    // Embers for `name` into the world's rpg.db and returns the new
    // total (or -1); it refuses on an instance.
    const char *bg_results_json();
    void        bg_results_clear();
    int         bg_bank_embers(const char *name, int amount);
    
    void        set_quakemillis(int quakemillis);
    int         get_quakemillis();
    
    void        set_demodir(const char *demodir);
    const char *get_demodir();
    
    void        set_localrecorddemo(int localrecorddemo);
    int         get_localrecorddemo();
    
    void        set_serverpass(const char *serverpass);
    const char *get_serverpass();
    
    void        set_adminpass(const char *adminpass);
    const char *get_adminpass();
    
    void        set_publicserver(int publicserver);
    int         get_publicserver();
    
    void        set_maxzombies(int maxzombies);
    int         get_maxzombies();

    void        set_flaglimit(int flaglimit);
    int         get_flaglimit();

    void        set_timelimit(int timelimit);
    int         get_timelimit();

    void        set_allowweaps(int allowweaps);
    int         get_allowweaps();

    void        set_botlimit(int serverbotlimit);
    int         get_botlimit();

    void        set_botbalance(int serverbotbalance);
    int         get_botbalance();
    
    void        set_serverdesc(const char *serverdesc);
    const char *get_serverdesc();
]]

return ffi.C