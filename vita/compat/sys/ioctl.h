// no ioctl on the Vita; tools/native/run_log.h's tee (FIONREAD on its pipe) is not used there (the Vita build sends
// stdout / stderr to a file itself)
#ifndef B3_VITA_COMPAT_SYS_IOCTL_H
#define B3_VITA_COMPAT_SYS_IOCTL_H
#include <errno.h>
#define FIONREAD 0x541B
static inline int ioctl(int fd, unsigned long req, ...) { (void)fd; (void)req; errno = ENOSYS; return -1; }
#endif
