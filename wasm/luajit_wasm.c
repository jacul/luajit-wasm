/*
** WebAssembly C bridge for LuaJIT.
** Exposes a minimal C API for JavaScript: create/close state, run strings,
** call global functions with string arguments, and capture tracebacks.
**
** Copyright (C) 2026 Contributors.
** Released under the MIT license (same as LuaJIT).
*/

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#define LJW_EXPORT EMSCRIPTEN_KEEPALIVE
#else
#define LJW_EXPORT
#endif

typedef struct LjwBuf {
  char *data;
  size_t len;
  int valid;
} LjwBuf;

static LjwBuf g_res = { NULL, 0, 0 };
static LjwBuf g_err = { NULL, 0, 0 };

static void buf_clear(LjwBuf *b)
{
  free(b->data);
  b->data = NULL;
  b->len = 0;
  b->valid = 0;
}

static void buf_set(LjwBuf *b, const char *s, size_t len)
{
  char *copy = (char *)malloc(len + 1);
  if (!copy) {
    buf_clear(b);
    return;
  }
  if (len > 0) memcpy(copy, s, len);
  copy[len] = '\0';
  free(b->data);
  b->data = copy;
  b->len = len;
  b->valid = 1;
}

/* Error handler that appends a Lua stack traceback to string/convertible errors. */
static int ljw_traceback(lua_State *L)
{
  const char *msg = lua_tostring(L, 1);
  if (!msg) {
    if (luaL_callmeta(L, 1, "__tostring") && lua_type(L, -1) == LUA_TSTRING)
      return 1;
    msg = lua_pushfstring(L, "(error object is a %s value)", luaL_typename(L, 1));
  }
  lua_getfield(L, LUA_GLOBALSINDEX, "debug");
  if (!lua_istable(L, -1)) {
    lua_pop(L, 1);
    return 1;
  }
  lua_getfield(L, -1, "traceback");
  if (!lua_isfunction(L, -1)) {
    lua_pop(L, 2);
    return 1;
  }
  lua_pushvalue(L, 1);  /* pass error message */
  lua_pushinteger(L, 2);  /* skip this function and traceback */
  lua_call(L, 2, 1);
  return 1;
}

static void save_error_from_stack(lua_State *L)
{
  size_t len = 0;
  const char *s = lua_tolstring(L, -1, &len);
  if (s) {
    buf_set(&g_err, s, len);
  } else {
    const char *fallback = "non-string Lua error";
    buf_set(&g_err, fallback, strlen(fallback));
  }
}

static void save_result_from_stack(lua_State *L)
{
  if (lua_isnil(L, -1)) {
    buf_clear(&g_res);
    return;
  }
  if (lua_type(L, -1) == LUA_TSTRING || lua_type(L, -1) == LUA_TNUMBER) {
    size_t len = 0;
    const char *s = lua_tolstring(L, -1, &len);
    if (s) {
      buf_set(&g_res, s, len);
      return;
    }
  } else if (lua_type(L, -1) == LUA_TBOOLEAN) {
    const char *s = lua_toboolean(L, -1) ? "true" : "false";
    buf_set(&g_res, s, strlen(s));
    return;
  }
  buf_clear(&g_res);
}

LJW_EXPORT lua_State *ljw_new(void)
{
  lua_State *L = luaL_newstate();
  if (!L) return NULL;
  luaL_openlibs(L);
  return L;
}

LJW_EXPORT void ljw_close(lua_State *L)
{
  if (L) lua_close(L);
  buf_clear(&g_res);
  buf_clear(&g_err);
}

LJW_EXPORT int ljw_chdir(const char *path)
{
  return chdir(path);
}

LJW_EXPORT int ljw_dostring(lua_State *L, const char *code, size_t len,
			    const char *name)
{
  int base = lua_gettop(L);
  int status;
  buf_clear(&g_res);
  buf_clear(&g_err);

  lua_pushcfunction(L, ljw_traceback);
  status = luaL_loadbuffer(L, code, len, name ? name : "=chunk");
  if (status != 0) {
    save_error_from_stack(L);
    lua_settop(L, base);
    return status;
  }

  status = lua_pcall(L, 0, 1, base + 1);
  if (status != 0) {
    save_error_from_stack(L);
    lua_settop(L, base);
    return status;
  }

  save_result_from_stack(L);
  lua_settop(L, base);
  return 0;
}

LJW_EXPORT int ljw_call_global(lua_State *L, const char *fname, int nargs,
			       const char **args, const size_t *arglens)
{
  int base = lua_gettop(L);
  int i, status;
  buf_clear(&g_res);
  buf_clear(&g_err);

  lua_pushcfunction(L, ljw_traceback);
  lua_getglobal(L, fname);
  if (!lua_isfunction(L, -1)) {
    const char *msg = lua_pushfstring(L, "global '%s' is not a function", fname);
    buf_set(&g_err, msg, strlen(msg));
    lua_settop(L, base);
    return -1;
  }

  for (i = 0; i < nargs; i++) {
    if (args[i] == NULL)
      lua_pushnil(L);
    else
      lua_pushlstring(L, args[i], arglens[i]);
  }

  status = lua_pcall(L, nargs, 1, base + 1);
  if (status != 0) {
    save_error_from_stack(L);
    lua_settop(L, base);
    return status;
  }

  save_result_from_stack(L);
  lua_settop(L, base);
  return 0;
}

LJW_EXPORT int ljw_has_result(void)      { return g_res.valid; }
LJW_EXPORT const char *ljw_result_ptr(void) { return g_res.data; }
LJW_EXPORT size_t ljw_result_len(void)   { return g_res.len; }

LJW_EXPORT const char *ljw_error_ptr(void)  { return g_err.data; }
LJW_EXPORT size_t ljw_error_len(void)    { return g_err.len; }

LJW_EXPORT void ljw_clear_buffers(void)
{
  buf_clear(&g_res);
  buf_clear(&g_err);
}
