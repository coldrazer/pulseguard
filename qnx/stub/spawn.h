/* Off-target stub wrapper for <spawn.h> used by scripts/qnx_syntax_check.sh.
 * Provides POSIX RT spawn scheduling extensions missing on macOS headers. */
#include_next <spawn.h>
#include <sched.h>

#ifndef POSIX_SPAWN_SETSCHEDULER
#define POSIX_SPAWN_SETSCHEDULER  0x0020
#endif
#ifndef POSIX_SPAWN_SETSCHEDPARAM
#define POSIX_SPAWN_SETSCHEDPARAM 0x0010
#endif

#if defined(__APPLE__)
extern int posix_spawnattr_setschedpolicy(posix_spawnattr_t *attr, int schedpolicy);
extern int posix_spawnattr_setschedparam(posix_spawnattr_t *attr, const struct sched_param *schedparam);
#endif
