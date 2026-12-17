/* vb-retro-go-sd: what Mednafen's state.c takes from libretro-common's strl.h */
#ifndef VB_COMPAT_STRL_H
#define VB_COMPAT_STRL_H
#include <string.h>
#include <stddef.h>
static inline size_t vb_strlcpy(char *d, const char *s, size_t n)
{
   size_t l = strlen(s);
   if (n) { size_t k = l < n - 1 ? l : n - 1; memcpy(d, s, k); d[k] = 0; }
   return l;
}
#define strlcpy vb_strlcpy
#endif
