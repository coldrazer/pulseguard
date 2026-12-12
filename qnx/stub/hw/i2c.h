/* Off-target stub of <hw/i2c.h> for scripts/qnx_syntax_check.sh only. */
#ifndef STUB_HW_I2C_H
#define STUB_HW_I2C_H
#include <stdint.h>
#ifndef EOK
#define EOK 0
#endif
typedef union i2c_addr { uint8_t addr; uint16_t busy; } i2c_addr_t;
typedef struct { i2c_addr_t slave; uint32_t len; uint32_t stop; } i2c_send_t;
typedef struct { i2c_addr_t slave; uint32_t len; uint32_t stop; uint8_t status; } i2c_recv_t;
#define DCMD_I2C_SEND 0x2005
#define DCMD_I2C_RECV 0x2006
#endif
