/* Off-target stub of <sys/neutrino.h>: syntax-checks the __QNXNTO__ branch
 * without the QNX SDP. Signatures mirror the QNX 8.0 headers. */
#ifndef STUB_NEUTRINO_H
#define STUB_NEUTRINO_H
#include <stdint.h>
#include <errno.h>
#include <time.h>
#define EOK 0
#define ENOSYS 88
#define _NTO_SIDE_CHANNEL 0x80000000
#define _IO_BASE 0x100
#define _IO_MAX  0x2ff
#define _IO_CONNECT 0x101
#define _PULSE_CODE_MINAVAIL -16385
#define _PULSE_CODE_DISCONNECT (_PULSE_CODE_MINAVAIL + 0)
#define _PULSE_CODE_UNBLOCK    (_PULSE_CODE_MINAVAIL + 1)
typedef struct { int coid; int chid; } name_attach_t;
typedef struct _pulse { uint16_t code; uint16_t scoid; uint32_t value; } struct__pulse_stub_t;
typedef struct { int32_t server_scoid; int32_t scoid; int32_t coid; } msg_info_stub_t;
typedef union {
    struct { uint16_t type; uint16_t subtype; } connect_msg;
    struct _pulse pulse;
} stub_recv_u;
typedef union { struct _sigevent_stub { int sigev_notify; int sigev_priority; int sigev_code; int sigev_coid; } stub; } stub_pad;
#define SIGEV_PULSE_INIT(ev, coid_, prio_, code_, value_) \
    do { (ev)->sigev_notify = 1; (ev)->sigev_priority = (prio_); (ev)->sigev_code = (code_); } while (0)
extern name_attach_t *name_attach(void *dispatch, const char *path, unsigned flags);
extern int name_detach(name_attach_t *att, unsigned flags);
extern int name_open(const char *name, unsigned flags);
extern int name_close(int coid);
extern int ConnectAttach(uint32_t nd, uint32_t pid, int chid, unsigned flags, unsigned index);
extern int ConnectDetach(int coid);
extern int MsgReceive(int chid, void *rmsg, size_t rbytes, void *info);
extern int MsgSend(int coid, const void *smsg, size_t sbytes, void *rmsg, size_t rbytes);
extern int MsgReply(int rcvid, int status, const void *rmsg, size_t rbytes);
extern int MsgError(int rcvid, int err);
#define timer_create_qnx_ok 1
#endif
