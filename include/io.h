#ifndef IO_H
#define IO_H

#include "typedefs.h"
#include <stddef.h>
#include "list.h"
#include "spinlock.h"
#include "errno.h"

/*
 * Port I/O API.
 *
 * ioread8/16/32 and iowrite8/16/32 are safe to call from both kernel mode
 * (CPL0) and user mode (CPL3).  In user mode the privileged in/out
 * instructions are executed at ring 0 through the syscall gate
 * (int $100) instead of being done directly.
 */

u8  ioread8 (u16 port);
u16 ioread16(u16 port);
u32 ioread32(u16 port);

void iowrite8 (u16 port, u8  value);
void iowrite16(u16 port, u16 value);
void iowrite32(u16 port, u32 value);

void io_syscall_init(void);
void io_syscall_exit(void);

#endif
