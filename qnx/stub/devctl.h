/* Off-target stub of <devctl.h> for scripts/qnx_syntax_check.sh only. */
#ifndef STUB_DEVCTL_H
#define STUB_DEVCTL_H
#include <stddef.h>
int devctl(int fd, int dcmd, void *dev_data_ptr, size_t n_bytes, int *dev_info_ptr);
#endif
