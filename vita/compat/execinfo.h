// no glibc backtrace on the Vita (crash dumps are the system's psp2core files instead)
#ifndef B3_VITA_COMPAT_EXECINFO_H
#define B3_VITA_COMPAT_EXECINFO_H
static inline int backtrace(void** b, int n) { (void)b; (void)n; return 0; }
static inline char** backtrace_symbols(void* const* b, int n) { (void)b; (void)n; return 0; }
static inline void backtrace_symbols_fd(void* const* b, int n, int fd) { (void)b; (void)n; (void)fd; }
#endif
