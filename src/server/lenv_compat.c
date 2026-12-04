/* Native `env` and `luvi` modules for luvit 2.18.1's process.lua / utils.lua.
 *
 * Written fresh instead of building luvi's src/lenv.c because luvi's source is
 * not in the package (its includes/helpers could not be verified). API taken
 * from the spike harness stub: env.keys/get/set/unset (+ put as alias), and
 * luvi.version. Behaviour of `set` assumes (name, value [, overwrite]).
 * See NOTES.md. Drop-in replaceable by luvi's lenv.c if preferred.
 */
#include <stdlib.h>
#include <string.h>
#include <lua.h>
#include <lauxlib.h>

#ifdef _WIN32
#include <windows.h>
#else
extern char **environ;
#endif

static int env_get(lua_State *L) {
  const char *k = luaL_checkstring(L, 1);
#ifdef _WIN32
  char buf[32767];
  DWORD n = GetEnvironmentVariableA(k, buf, sizeof(buf));
  if (n == 0 || n >= sizeof(buf)) { lua_pushnil(L); return 1; }
  lua_pushlstring(L, buf, n);
#else
  const char *v = getenv(k);
  if (v) lua_pushstring(L, v); else lua_pushnil(L);
#endif
  return 1;
}

static int env_set(lua_State *L) {
  const char *k = luaL_checkstring(L, 1);
  const char *v = luaL_checkstring(L, 2);
  int overwrite = lua_isnoneornil(L, 3) ? 1 : (int)lua_tointeger(L, 3);
#ifdef _WIN32
  if (!overwrite && GetEnvironmentVariableA(k, NULL, 0) > 0) { lua_pushboolean(L, 1); return 1; }
  lua_pushboolean(L, SetEnvironmentVariableA(k, v) != 0);
#else
  lua_pushboolean(L, setenv(k, v, overwrite) == 0);
#endif
  return 1;
}

static int env_unset(lua_State *L) {
  const char *k = luaL_checkstring(L, 1);
#ifdef _WIN32
  lua_pushboolean(L, SetEnvironmentVariableA(k, NULL) != 0);
#else
  lua_pushboolean(L, unsetenv(k) == 0);
#endif
  return 1;
}

static int env_keys(lua_State *L) {
  int n = 0;
  lua_newtable(L);
#ifdef _WIN32
  LPCH block = GetEnvironmentStringsA();
  if (block) {
    for (const char *e = block; *e; e += strlen(e) + 1) {
      const char *eq = strchr(e + 1, '=');   /* skip leading '=' of "=C:=..." */
      if (!eq || e[0] == '=') continue;
      lua_pushlstring(L, e, (size_t)(eq - e));
      lua_rawseti(L, -2, ++n);
    }
    FreeEnvironmentStringsA(block);
  }
#else
  for (char **e = environ; e && *e; e++) {
    const char *eq = strchr(*e, '=');
    if (!eq) continue;
    lua_pushlstring(L, *e, (size_t)(eq - *e));
    lua_rawseti(L, -2, ++n);
  }
#endif
  return 1;
}

static const luaL_Reg env_funcs[] = {
  {"get", env_get}, {"set", env_set}, {"put", env_set},
  {"unset", env_unset}, {"keys", env_keys}, {NULL, NULL}
};

int luaopen_env(lua_State *L) {
  lua_newtable(L);
  luaL_register(L, NULL, env_funcs);   /* LuaJIT = Lua 5.1 API */
  return 1;
}

int luaopen_luvi(lua_State *L) {
  lua_newtable(L);
  lua_pushstring(L, "2.18.1-compat");
  lua_setfield(L, -2, "version");
  lua_newtable(L);
  lua_setfield(L, -2, "options");       /* empty; harness stub had none */
  return 1;
}
