#ifndef lint2str_h
#define lint2str_h

#include <stdio.h>

#include "luaconf.h"

static inline int l_int2str (char *s, size_t sz, LUA_INTEGER n) {
  if ((int)n == n) {
    char b[10];
    unsigned int u = (n < 0) ? 0u - (unsigned int)n : (unsigned int)n;
    int k = 0, len = 0;
    do { b[k++] = (char)('0' + u % 10u); u /= 10u; } while (u != 0);
    if (n < 0) s[len++] = '-';
    while (k > 0) s[len++] = b[--k];
    s[len] = '\0';
    return len;
  }
  return lua_integer2str(s, sz, n);
}

#endif
