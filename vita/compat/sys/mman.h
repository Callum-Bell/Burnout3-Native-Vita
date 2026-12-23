// no shared memory between processes on the Vita: the live feed's ring (include/b3live/ring.h) is only for the
// out-of-process renderer, which the Vita build does not have; every call fails cleanly
#ifndef B3_VITA_COMPAT_SYS_MMAN_H
#define B3_VITA_COMPAT_SYS_MMAN_H
#include <sys/types.h>
#include <errno.h>
#define PROT_NONE 0
#define PROT_READ 1
#define PROT_WRITE 2
#define MAP_SHARED 1
#define MAP_PRIVATE 2
#define MAP_ANONYMOUS 0x20
#define MAP_FAILED ((void*)-1)
static inline void* mmap(void* a, size_t n, int p, int f, int fd, off_t o) { (void)a; (void)n; (void)p; (void)f; (void)fd; (void)o; errno = ENOSYS; return MAP_FAILED; }
static inline int munmap(void* a, size_t n) { (void)a; (void)n; return -1; }
static inline int shm_open(const char* n, int f, mode_t m) { (void)n; (void)f; (void)m; errno = ENOSYS; return -1; }
static inline int shm_unlink(const char* n) { (void)n; return -1; }
#endif
