// Included before every source of the Vita build (-include). VitaSDK's <limits.h> leaves out the C99 long long limits in C++
// (newlib's __ISO_C_VISIBLE is not set there); Lua's luaconf.h needs LLONG_MAX.
#ifndef B3_VITA_PRE_H
#define B3_VITA_PRE_H
#ifndef LLONG_MAX
#define LLONG_MAX __LONG_LONG_MAX__
#define LLONG_MIN (-__LONG_LONG_MAX__ - 1LL)
#define ULLONG_MAX (__LONG_LONG_MAX__ * 2ULL + 1ULL)
#endif
#endif
