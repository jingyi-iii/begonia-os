#include "io.h"

#include "port.h"       /* inb/outb/inw/outw/inl/outl */
#include "cpu.h"        /* is_user_mode()             */
#include "interrupt.h"  /* syscall()                  */
#include "syscall.h"    /* SYSCALL_CTRL_ID_IO         */
#include "errno.h"

enum {
    IO_CTRL_IN8   = 0,
    IO_CTRL_IN16  = 1,
    IO_CTRL_IN32  = 2,
    IO_CTRL_OUT8  = 3,
    IO_CTRL_OUT16 = 4,
    IO_CTRL_OUT32 = 5,
};

typedef struct io_ctrl {
    u8   cmd;     /* io_ctrl_cmd                          */
    u16  port;    /* I/O port number                      */
    u32  value;   /* in: value to write / out: value read */
    int  ret;     /* out: return code                     */
} io_ctrl;

/*
 * Port I/O primitives.
 *
 * The in/out instructions are privileged (CPL0 only), so only ring-0 code
 * may execute them.  Port I/O never blocks or switches context, so unlike
 * portal/mailbox there is no need to be inside a gate: io_run_direct() is
 * true for ANY ring-0 caller (kernel drivers, ISRs, even early boot before
 * the first task exists, where trapping via int $100 would be unsafe).
 */
static inline int io_run_direct(void)
{
    return !is_user_mode();
}

/*
 * Shared port I/O logic - the single place that maps an IO_CTRL_*
 * command to the actual in/out instruction.  It runs in two ways:
 *   - directly, from the public wrappers when io_run_direct() (any ring-0
 *     context), and
 *   - inside the syscall gate via io_syscall_isr() (ring-3 callers).
 */
static int io_exec(io_ctrl* cfg)
{
    if (!cfg)
        return E_INVAL;

    switch (cfg->cmd) {
    case IO_CTRL_IN8:
        cfg->value = inb(cfg->port);
        cfg->ret = 0;
        break;
    case IO_CTRL_IN16:
        cfg->value = inw(cfg->port);
        cfg->ret = 0;
        break;
    case IO_CTRL_IN32:
        cfg->value = inl(cfg->port);
        cfg->ret = 0;
        break;
    case IO_CTRL_OUT8:
        outb(cfg->port, (u8)cfg->value);
        cfg->ret = 0;
        break;
    case IO_CTRL_OUT16:
        outw(cfg->port, (u16)cfg->value);
        cfg->ret = 0;
        break;
    case IO_CTRL_OUT32:
        outl(cfg->port, cfg->value);
        cfg->ret = 0;
        break;
    default:
        cfg->ret = E_INVAL;
        break;
    }

    return cfg->ret;
}

/*
 * Public API - thin wrappers.  Each builds a config and either runs the
 * shared io_exec() directly (ring 0) or traps through the io syscall gate
 * (ring 3), so ring-3 code never executes in/out itself.
 */
u8 ioread8(u16 port)
{
    io_ctrl cfg = {0};
    cfg.cmd  = IO_CTRL_IN8;
    cfg.port = port;

    if (io_run_direct())
        io_exec(&cfg);
    else
        syscall(SYSCALL_CTRL_ID_IO, &cfg, sizeof(cfg));

    return (u8)cfg.value;
}

u16 ioread16(u16 port)
{
    io_ctrl cfg = {0};
    cfg.cmd  = IO_CTRL_IN16;
    cfg.port = port;

    if (io_run_direct())
        io_exec(&cfg);
    else
        syscall(SYSCALL_CTRL_ID_IO, &cfg, sizeof(cfg));

    return (u16)cfg.value;
}

u32 ioread32(u16 port)
{
    io_ctrl cfg = {0};
    cfg.cmd  = IO_CTRL_IN32;
    cfg.port = port;

    if (io_run_direct())
        io_exec(&cfg);
    else
        syscall(SYSCALL_CTRL_ID_IO, &cfg, sizeof(cfg));

    return cfg.value;
}

void iowrite8(u16 port, u8 value)
{
    io_ctrl cfg = {0};
    cfg.cmd   = IO_CTRL_OUT8;
    cfg.port  = port;
    cfg.value = value;

    if (io_run_direct())
        io_exec(&cfg);
    else
        syscall(SYSCALL_CTRL_ID_IO, &cfg, sizeof(cfg));
}

void iowrite16(u16 port, u16 value)
{
    io_ctrl cfg = {0};
    cfg.cmd   = IO_CTRL_OUT16;
    cfg.port  = port;
    cfg.value = value;

    if (io_run_direct())
        io_exec(&cfg);
    else
        syscall(SYSCALL_CTRL_ID_IO, &cfg, sizeof(cfg));
}

void iowrite32(u16 port, u32 value)
{
    io_ctrl cfg = {0};
    cfg.cmd   = IO_CTRL_OUT32;
    cfg.port  = port;
    cfg.value = value;

    if (io_run_direct())
        io_exec(&cfg);
    else
        syscall(SYSCALL_CTRL_ID_IO, &cfg, sizeof(cfg));
}

/*
 * I/O syscall gate (SYSCALL_CTRL_ID_IO).  Ring-3 entry point; the handler
 * runs in the caller's context and defers to the shared io_exec().
 */
static int io_syscall_isr(void* data)
{
    io_ctrl* cfg = (io_ctrl*)data;
    if (!cfg)
        return E_INVAL;

    /*
     * TODO(cap): once the capability layer exists, check CAP_ACCESS_IO here
     * for ring-3 callers.  Kernel callers are trusted and skip the check.
     */

    return io_exec(cfg);
}

void io_syscall_init(void)
{
    (void)syscall_register(SYSCALL_CTRL_ID_IO, io_syscall_isr, sizeof(io_ctrl));
}

void io_syscall_exit(void)
{
    syscall_unregister(SYSCALL_CTRL_ID_IO);
}
