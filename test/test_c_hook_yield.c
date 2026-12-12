#include <stdio.h>
#include <stdlib.h>
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

static int yields = 0;

static void count_hook(lua_State *L, lua_Debug *ar) {
  (void)ar;
  yields++;
  lua_yield(L, 0);
}

int main(void) {
  lua_State *L = luaL_newstate();
  luaL_openlibs(L);
  lua_State *co = lua_newthread(L);
  const char *code =
    "local function f(n)\n"
    "  local s = 0\n"
    "  for i = 1, n do s = s + i end\n"
    "  return s\n"
    "end\n"
    "return f(20)\n";
  if (luaL_loadstring(co, code) != 0) {
    fprintf(stderr, "load error: %s\n", lua_tostring(co, -1));
    return 1;
  }
  lua_sethook(co, count_hook, LUA_MASKCOUNT, 5);
  int st;
  while ((st = lua_resume(co, 0)) == LUA_YIELD) {
    /* resume */
  }
  if (st != 0) {
    fprintf(stderr, "resume error: %s\n", lua_tostring(co, -1));
    return 1;
  }
  int res = (int)lua_tointeger(co, -1);
  lua_close(L);
  if (res != 210 || yields < 5) {
    fprintf(stderr, "FAIL: res=%d yields=%d\n", res, yields);
    return 1;
  }
  printf("C HOOK YIELD OK (res=%d, yields=%d)\n", res, yields);
  return 0;
}
