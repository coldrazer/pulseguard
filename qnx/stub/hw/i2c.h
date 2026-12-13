/* Off-target stub of <hw/i2c.h> for scripts/qnx_syntax_check.sh only.
 * Mirrors QNX 8.0 <hw/i2c.h> structures and ioctl commands. */
#ifndef STUB_HW_I2C_H
#define STUB_HW_I2C_H
#include <stdint.h>
#ifndef EOK
#define EOK 0
#endif

#define I2C_ADDRFMT_10BIT 0x0001u
#define I2C_ADDRFMT_7BIT  0x0002u

typedef struct {
    uint32_t addr;
    uint32_t fmt;
} i2c_addr_t;

typedef struct {
    i2c_addr_t slave;
    uint32_t   len;
    uint32_t   stop;
} i2c_send_t;

typedef struct {
    i2c_addr_t slave;
    uint32_t   len;
    uint32_t   stop;
} i2c_recv_t;

typedef struct {
    i2c_addr_t slave;
    uint32_t   send_len;
    uint32_t   recv_len;
    uint32_t   stop;
} i2c_sendrecv_t;

#define DCMD_I2C_SEND     0x2005
#define DCMD_I2C_RECV     0x2006
#define DCMD_I2C_SENDRECV 0x2007
#endif
