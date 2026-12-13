/* Off-target stub of <sys/neutrino.h>: syntax-checks the __QNXNTO__ branch
 * without the QNX SDP. Signatures mirror the QNX 8.0 headers. */
#ifndef STUB_NEUTRINO_H
#define STUB_NEUTRINO_H
#include <errno.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#ifndef EOK
#define EOK 0
#endif
#ifndef ENOSYS
#define ENOSYS 88
#endif
#ifndef EMSGSIZE
#define EMSGSIZE 90
#endif

#define _NTO_SIDE_CHANNEL      0x40000000
#define _IO_BASE               0x100
#define _IO_CONNECT            _IO_BASE
#define _IO_MAX                0x2ff

#define _PULSE_CODE_MINAVAIL   0
#define _PULSE_CODE_MAXAVAIL   127
#define _PULSE_CODE_DISCONNECT (-33)
#define _PULSE_CODE_UNBLOCK    (-32)

typedef struct { int coid; int chid; } name_attach_t;

struct _pulse {
    uint16_t type;
    uint16_t subtype;
    int8_t   code;
    uint8_t  zero[3];
    union sigval value;
    int32_t  scoid;
};

struct _msg_info {
    uint32_t nd;
    uint32_t srcnd;
    pid_t    pid;
    int32_t  tid;
    int32_t  chid;
    int32_t  scoid;
    int32_t  coid;
    int32_t  msglen;
    int32_t  srcmsglen;
    int32_t  dstmsglen;
    int16_t  priority;
    int16_t  flags;
    uint32_t reserved;
};

#define SIGEV_PULSE_INIT(ev, coid_, prio_, code_, value_) \
    do { (void)(ev); (void)(coid_); (void)(prio_); (void)(code_); (void)(value_); } while (0)

#if defined(__APPLE__)
typedef int timer_t;
#ifndef TIMER_ABSTIME
#define TIMER_ABSTIME 1
#endif
struct itimerspec {
    struct timespec it_interval;
    struct timespec it_value;
};
extern int timer_create(clockid_t clockid, struct sigevent *sevp, timer_t *timerid);
extern int timer_settime(timer_t timerid, int flags, const struct itimerspec *new_value, struct itimerspec *old_value);
extern int timer_delete(timer_t timerid);
#endif

extern name_attach_t *name_attach(void *dispatch, const char *path, unsigned flags);
extern int name_detach(name_attach_t *att, unsigned flags);
extern int name_open(const char *name, unsigned flags);
extern int name_close(int coid);
extern int ConnectAttach(uint32_t nd, pid_t pid, int chid, unsigned index, int flags);
extern int ConnectDetach(int coid);
extern int MsgReceive(int chid, void *rmsg, size_t rbytes, struct _msg_info *info);
extern long MsgSend(int coid, const void *smsg, size_t sbytes, void *rmsg, size_t rbytes);
extern int MsgReply(int rcvid, long status, const void *rmsg, size_t rbytes);
extern int MsgError(int rcvid, int err);
#endif
