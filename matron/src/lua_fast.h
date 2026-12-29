#pragma once

// the lua functions that fetch arguments, without a call for the usual cases

#include <lauxlib.h>
#include <lua.h>
extern "C" {
#include <lobject.h>
#include <lstate.h>
}

static inline lua_Number fast_checknumber(lua_State *l, int arg) {
    const TValue *o = l->ci->func + arg;
    if (o < l->top) {
        if (ttisfloat(o)) {
            return fltvalue(o);
        }
        if (ttisinteger(o)) {
            return l_int2num(ivalue(o));
        }
    }
    return luaL_checknumber(l, arg);
}

static inline lua_Integer fast_checkinteger(lua_State *l, int arg) {
    const TValue *o = l->ci->func + arg;
    if (o < l->top && ttisinteger(o)) {
        return ivalue(o);
    }
    return luaL_checkinteger(l, arg);
}

static inline int fast_gettop(lua_State *l) {
    return (int)(l->top - (l->ci->func + 1));
}

static inline void fast_settop(lua_State *l, int n) {
    if (n < 0) {
        l->top += n + 1;
        return;
    }
    const StkId top = l->ci->func + 1 + n;
    while (l->top < top) {
        setnilvalue(l->top);
        l->top++;
    }
    l->top = top;
}

#define luaL_checknumber fast_checknumber
#define luaL_checkinteger fast_checkinteger
#define lua_gettop fast_gettop
#define lua_settop fast_settop
