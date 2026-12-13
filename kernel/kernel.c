#include "boot.h"
#include "com.h"
#include "task.h"
#include "process.h"
#include "pic.h"
#include "syscall.h"
#include "mailbox.h"
#include "io.h"
#include "mm/vmm.h"
#include "mm/pmm.h"
#include "log.h"
#include "elf.h"
#include "range.h"
#include "errno.h"
#include "multiboot.h"
#include "string.h"
#include "heap.h"

static page_table krn_pt __attribute__((aligned(PAGE_SIZE))) = {0};
static vmm_space krn_vmm = {0};

extern u8 kernel_start[];   /* linker.ld: physical start of the image */
extern u8 kernel_end[];     /* linker.ld: physical end of the image */

void first_task(void)
{
    syscall(0, 0, 0);
    com_print("first task running!\r\n");
    while (1) {
        thread_yield();
    }
}

void second_task(void)
{
    static u32 count = 0;
    com_print("second task running!\r\n");
    while (1) {
        count++;
        if (count > 1000)
            exit_from_qemu();
    }
}

void kmain(void)
{
    int ret = 0;

    com_print("kernel main running!\r\n");
    pit_init(100);

    /*
     * boot_mbi is a physical address stored at a low virtual one, so hand it
     * to the parser now: boot_pd still identity-maps low memory, while krn_pt
     * below only maps the high window.  After this the parser goes through
     * pa_to_va(), so it can be used from the high half too.
     */
    int mbi_ret = mboot_init(boot_mbi);
    LOG("multiboot: init(boot_mbi=0x%x) -> %d", boot_mbi, mbi_ret);

    if (!vmm_map_kernel_window(&krn_pt))
        page_load_table(&krn_pt);

    pmm_space* pmm = 0;
    if (pmm_create_space(0, KERNEL_WINDOW_SIZE, PAGE_SIZE, &pmm)) {
        log_err("kmain: failed to alloc pmm space\n");
        return;
    }

    ret = pmm_reserve_blocks(pmm, 0, (u32)kernel_end);
    if (ret) {
        log_err("kmain: failed to reserve the pa for kernel, return %d\n", ret);
        return;
    }

    /*
     * The bootloader also placed the multiboot info block and the modules
     * (with their command lines) in physical memory, usually right above the
     * kernel image.  Leaving them out lets the first allocation zero the
     * module data through the kernel window.
     */
    u32 mb_pa = 0;
    u32 mb_size = 0;

    ret = mboot_get_total_range(&mb_pa, &mb_size);
    if (ret) {
        log_err("kmain: mboot_get_total_range() failed, return %d\n", ret);
        return;
    }

    u32 mb_end = mb_pa + mb_size;

    if (mb_pa < (u32)kernel_end)
        mb_pa = (u32)kernel_end;    /* the kernel reservation covers it */

    if (mb_end > mb_pa) {
        u32 mb_reserve = PAGE_ALIGN(mb_end - mb_pa);

        ret = pmm_reserve_blocks(pmm, mb_pa, mb_reserve);
        if (ret) {
            log_err("kmain: failed to reserve the boot info/modules, return %d\n",
                    ret);
            return;
        }

        LOG("kmain: reserved boot info/modules [0x%x, 0x%x)",
            mb_pa, mb_pa + mb_reserve);
    }

    ret = vmm_create_space(pmm, &krn_vmm);
    if (ret) {
        log_err("kmain: vmm_create_space() failed, return %d\n", ret);
        return;
    }

    ret = vmm_map_kernel_window(krn_vmm.page_tbl);
    if (ret) {
        vmm_destroy_space(&krn_vmm);
        log_err("kmain: vmm_map_kernel_window() failed, return %d\n", ret);
        return;
    }

    process_env_init(&krn_vmm);
    mailbox_syscall_init();
    io_syscall_init();
    process_create(PROC_PRIV_KERNEL, second_task, 0);
    process_create(PROC_PRIV_KERNEL, first_task, 0);

    /* Test the module list path: hello.elf is also shipped as a GRUB module. */
    i32 hello_module = process_load_from_elf("hello.elf");
    LOG("hello.elf: pid %d", hello_module);

    thread_start();

    // current flow:
    //   thread_start() -> thread_switch() -> common thread_entry() ->
    //     1. target is ring3 -> task_switch_to_ring3() -> iret with ctx.entry
    //     2. target is ring0 -> task_switch_asm -> ret with ctx.entry
}

int vmm_map_kernel_window(page_table* table)
{
    return page_map_4mb_range(table, KERNEL_VMA, 0, KERNEL_WINDOW_SIZE,
                              PTE_KERNEL_PAGE);
}
