#include "process.h"
#include "heap.h"
#include "log.h"
#include "string.h"
#include "cpu.h"
#include "irq.h"
#include "syscall.h"
#include "elf.h"
#include "range.h"
#include "multiboot.h"
#include "portal.h"

typedef enum {
    THREAD_CTRL_CREATE = 0,
    THREAD_CTRL_DELETE,
    THREAD_CTRL_YIELD,
    THREAD_CTRL_BLOCK,
    THREAD_CTRL_UNBLOCK,
    THREAD_CTRL_PREPARE_WAIT,
    THREAD_CTRL_WAIT,
    THREAD_CTRL_HAS_WAITERS,
    THREAD_CTRL_WAKE_ONE,
    THREAD_CTRL_WAKE_BY_TID,
    THREAD_CTRL_WAKE_ALL,
    PROC_CTRL_CREATE,
    PROC_CTRL_LOAD_FROM_ELF,
    PROC_CTRL_EXIT,
    PROC_CTRL_BLOCK,
    PROC_CTRL_UNBLOCK,
} proc_thread_cmd;

typedef struct {
    proc_thread_cmd cmd;
    i32             pid;    // out param for create, in param for delete, block and unblock
    i32             tid;    // out param for create, in param for delete, block and unblock
    task_priv       priv;
    task_entry      entry;
    void*           param;
    pcb*            thread_parent;
} proc_thread_ctrl;

static DECLARE_HEAD_NODE(threads);
static DECLARE_HEAD_NODE(processes);
static spinlock schedule_lock = SPINLOCK_INIT;
static tcb* g_current_thread = 0;
static irq* g_proc_timer_irq = 0;
static i32 used_pid = 0;
static i32 used_tid = 0;
static vmm_space* g_krn_vmm = 0;

static inline int may_run_directly(void)
{
    return is_user_mode() == 0;
}

static inline void thread_set_current(tcb* thread)
{
    if (thread)
        g_current_thread = thread;
}

tcb* thread_get_current(void)
{
    return g_current_thread;
}

static tcb* thread_get_next_runnable(tcb* current)
{
    list_node* head;
    list_node* start;
    tcb* found = 0;
    u32 eflags;

    eflags = spinlock_lock_irqsave(&schedule_lock);

    head = &threads;
    start = current ? current->node.next : head->next;

    /* Round robin: the first ready thread after the current one wins,
     * so a thread that just yielded queues up behind its peers instead
     * of being picked again.  The scan wraps once to cover the threads
     * ahead of the current one. */
    for (list_node* node = start; node != head; node = node->next) {
        tcb* thread = list_entry(node, tcb, node);
        if (thread->state == TS_READY) {
            found = thread;
            break;
        }
    }

    if (!found && current) {
        for (list_node* node = head->next; node != &current->node;
             node = node->next) {
            tcb* thread = list_entry(node, tcb, node);
            if (thread->state == TS_READY) {
                found = thread;
                break;
            }
        }
    }

    spinlock_unlock_irqrestore(&schedule_lock, eflags);

    return found;
}

pcb* process_get_by_pid(i32 pid)
{
    u32 eflags = spinlock_lock_irqsave(&schedule_lock);

    list_for_each(node, &processes) {
        pcb* proc = list_entry(node, pcb, node);
        if (proc && proc->pid == pid) {
            spinlock_unlock_irqrestore(&schedule_lock, eflags);
            return proc;
        }
    }
    spinlock_unlock_irqrestore(&schedule_lock, eflags);

    return 0;
}

static inline void thread_release_zombies(void)
{
    u32 eflags = spinlock_lock_irqsave(&schedule_lock);

    list_for_each_safe(node, next, &threads) {
        tcb* thread = list_entry(node, tcb, node);
        if (thread->state == TS_ZOMBIE) {
            pcb* parent = thread->parent;

            list_del(&thread->node);
            list_del(&thread->this_child);
            if (thread->waiting_on) {
                list_del(&thread->wait_node);
                thread->waiting_on = 0;
            }

            /*
             * A process lives as long as it has a thread: when the last one
             * goes away, mark the pcb so process_release_zombies() right after
             * this call can free it together with its address space.
             */
            if (parent && parent->state != PS_ZOMBIE &&
                list_empty(&parent->children))
                parent->state = PS_ZOMBIE;

            memset(thread, 0, sizeof(tcb));
            free(thread);
        }
    }

    spinlock_unlock_irqrestore(&schedule_lock, eflags);
}

static inline void process_release_zombies(void)
{
    for (;;) {
        pcb* proc = 0;
        u32 eflags = spinlock_lock_irqsave(&schedule_lock);

        list_for_each(node, &processes) {
            pcb* p = list_entry(node, pcb, node);
            if (p->state == PS_ZOMBIE && list_empty(&p->children)) {
                proc = p;
                break;
            }
        }

        if (!proc) {
            spinlock_unlock_irqrestore(&schedule_lock, eflags);
            return;
        }

        spinlock_unlock_irqrestore(&schedule_lock, eflags);

        int ret = portal_destroy(proc->portal_id);
        if (ret && ret != E_NOTFOUND)
            return;             /* keep pcb in the list and retry later */
        proc->portal_id = 0;

        if (vmm_destroy_space(&proc->vmm))
            return;             /* keep pcb in the list and retry later */

        eflags = spinlock_lock_irqsave(&schedule_lock);
        list_del(&proc->node);
        spinlock_unlock_irqrestore(&schedule_lock, eflags);
        free(proc);
    }
}

static int thread_switch(thread_state from_state, tcb* to)
{
    u32 eflags = spinlock_lock_irqsave(&schedule_lock);

    if (!to || to->state != TS_READY) {
        spinlock_unlock_irqrestore(&schedule_lock, eflags);
        return E_INVAL;
    }

    tcb* curr = thread_get_current();
    if (curr)
        curr->state = from_state;
    to->state = TS_RUNNING;
    g_current_thread = to;

    spinlock_unlock_irqrestore(&schedule_lock, eflags);

    vmm_switch_to_space(&to->parent->vmm);
    task_switch(g_task_ctx, &to->ctx);
    thread_release_zombies();
    process_release_zombies();

    return 0;
}

void thread_start(void)
{
    if (thread_get_current())
        return;

    if (thread_switch(TS_NULL, thread_get_next_runnable(0)))
        cpu_halt();
}

static void thread_entry(void)
{
    tcb* self = thread_get_current();

    if (self->priv == THREAD_PRIV_USER)
        task_switch_to_ring3(&self->ctx);

    ((task_entry)self->ctx.entry)();
    thread_exit(self->tid);
}

i32 thread_create(task_priv priv, task_entry entry, void* param, pcb* parent)
{
    if (!may_run_directly()) {
        proc_thread_ctrl config = {0};
        config.cmd = THREAD_CTRL_CREATE;
        config.priv = (task_priv)priv;
        config.entry = entry;
        config.param = param;
        config.thread_parent = parent;

        int ret = syscall(SYSCALL_CTRL_ID_PROC, &config, sizeof(config));
        if (ret < 0)
            return ret;

        return config.tid;
    }

    int ret = 0;
    u32 eflags = 0;
    tcb* thread = 0;

    if (!parent) {
        log_err("%s: no parent process, return\n", __func__);
        return E_PROC_NOTFOUND;
    }

    thread = (tcb*)malloc(sizeof(tcb));
    if (!thread) {
        log_err("%s: failed to alloc memory for tcb\n", __func__);
        return E_NOMEM;
    }

    memset(thread, 0, sizeof(tcb));
    ret = task_init(&thread->ctx, thread_entry, priv);
    if (ret) {
        log_err("%s: failed to init thread context\n", __func__);
        free(thread);
        return ret;
    }

    if (priv == TASK_PRIV_USER && parent) {
        u32 stack = (u32)vmm_alloc_and_map_pages(&parent->vmm, 1, PTE_USER_PAGE);
        if (stack) {
            thread->ctx.ustack_top = stack + PAGE_SIZE;
        } else {
            log_err("%s: failed to alloc user stack\n", __func__);
            free(thread);
            return E_NOMEM;
        }
    }

    thread->ctx.entry = (u32)entry;
    thread->priv = (thread_priv)priv;
    thread->parent = parent;
    thread->state = TS_READY;
    thread->waiting_on = 0;
    list_init(&thread->node);
    list_init(&thread->this_child);
    list_init(&thread->wait_node);

    eflags = spinlock_lock_irqsave(&schedule_lock);
    thread->tid = used_tid++;
    list_add(&thread->this_child, &parent->children);
    list_add(&thread->node, &threads);
    spinlock_unlock_irqrestore(&schedule_lock, eflags);

    return thread->tid;
}

void thread_exit(i32 tid)
{
    if (!may_run_directly()) {
        proc_thread_ctrl config = {0};
        config.cmd = THREAD_CTRL_DELETE;
        config.tid = tid;

        syscall(SYSCALL_CTRL_ID_PROC, &config, sizeof(config));
        return;
    }

    tcb* thread = thread_get_by_tid(tid);
    if (!thread)
        return;

    if (thread_get_current() != thread) {
        u32 eflags = spinlock_lock_irqsave(&schedule_lock);
        pcb* parent = thread->parent;

        list_del(&thread->node);
        list_del(&thread->this_child);
        if (thread->waiting_on) {
            list_del(&thread->wait_node);
            thread->waiting_on = 0;
        }

        /*
            * A process lives as long as it has a thread: when the last one
            * goes away, mark the pcb so process_release_zombies() right after
            * this call can free it together with its address space.
            */
        if (parent && parent->state != PS_ZOMBIE &&
            list_empty(&parent->children))
            parent->state = PS_ZOMBIE;

        spinlock_unlock_irqrestore(&schedule_lock, eflags);
        memset(thread, 0, sizeof(tcb));
        free(thread);
        return;
    }

    tcb* next = thread_get_next_runnable(thread);
    if (!next) {
        log_warn("%s: last runnable thread, halting\n", __func__);
        cpu_halt();
    }

    (void)thread_switch(TS_ZOMBIE, next);
    cpu_halt();
}

void thread_yield(void)
{
    if (!may_run_directly()) {
        proc_thread_ctrl config = {0};
        config.cmd = THREAD_CTRL_YIELD;

        syscall(SYSCALL_CTRL_ID_PROC, &config, sizeof(config));
        return;
    }

    tcb* thread = thread_get_current();
    if (!thread || thread->state != TS_RUNNING)
        return;

    (void)thread_switch(TS_READY, thread_get_next_runnable(thread));
}

void thread_block(i32 tid)
{
    if (!may_run_directly()) {
        proc_thread_ctrl config = {0};
        config.cmd = THREAD_CTRL_BLOCK;
        config.tid = tid;

        syscall(SYSCALL_CTRL_ID_PROC, &config, sizeof(config));
        return;
    }

    tcb* thread = 0;
    u32 eflags = 0;

    thread = thread_get_by_tid(tid);
    if (!thread || (thread->state == TS_PENDING || thread->state == TS_NULL)) {
        log_warn("%s: no such thread or the thread is already blocked\n", __func__);
        return;
    }

    if (thread_get_current() != thread) {
        eflags = spinlock_lock_irqsave(&schedule_lock);
        thread->state = TS_PENDING;
        spinlock_unlock_irqrestore(&schedule_lock, eflags);
        return;
    }

    (void)thread_switch(TS_PENDING, thread_get_next_runnable(thread));
}

void thread_unblock(i32 tid)
{
    if (!may_run_directly()) {
        proc_thread_ctrl config = {0};
        config.cmd = THREAD_CTRL_UNBLOCK;
        config.tid = tid;

        syscall(SYSCALL_CTRL_ID_PROC, &config, sizeof(config));
        return;
    }

    tcb* thread = 0;
    u32 eflags = 0;

    thread = thread_get_by_tid(tid);
    eflags = spinlock_lock_irqsave(&schedule_lock);
    if (!thread || thread->state != TS_PENDING) {
        spinlock_unlock_irqrestore(&schedule_lock, eflags);
        return;
    }

    thread->state = TS_READY;
    spinlock_unlock_irqrestore(&schedule_lock, eflags);
}

i32 thread_prepare_wait(wait_queue* wq)
{
    if (!wq) {
        log_warn("%s: wait queue is null\n", __func__);
        return E_INVAL;
    }

    if (!may_run_directly()) {
        proc_thread_ctrl config = {0};
        config.cmd = THREAD_CTRL_PREPARE_WAIT;
        config.param = (void*)wq;
        return syscall(SYSCALL_CTRL_ID_PROC, &config, sizeof(config));
    }

    tcb* thread = thread_get_current();
    if (!thread) {
        log_warn("%s: no current thread\n", __func__);
        return E_NOTFOUND;
    }

    u32 eflags = spinlock_lock_irqsave(&schedule_lock);
    if (thread->waiting_on) {
        log_warn("%s: thread %d is already waiting\n", __func__, thread->tid);
        spinlock_unlock_irqrestore(&schedule_lock, eflags);
        return E_BUSY;
    }

    thread->waiting_on = wq;
    thread->state = TS_PENDING;
    list_add_tail(&thread->wait_node, &wq->waiters);
    spinlock_unlock_irqrestore(&schedule_lock, eflags);

    return 0;
}

i32 thread_wait(void)
{
    if (!may_run_directly()) {
        proc_thread_ctrl config = {0};
        config.cmd = THREAD_CTRL_WAIT;
        return syscall(SYSCALL_CTRL_ID_PROC, &config, sizeof(config));
    }

    tcb* thread = thread_get_current();
    if (!thread) {
        log_warn("%s: no current thread\n", __func__);
        return E_NOTFOUND;
    }

    if (thread_switch(TS_PENDING, thread_get_next_runnable(thread))) {
        u32 f = spinlock_lock_irqsave(&schedule_lock);
        thread->state = TS_RUNNING;
        thread->waiting_on = 0;
        list_del(&thread->wait_node);
        spinlock_unlock_irqrestore(&schedule_lock, f);

        log_warn("%s: nothing else can run, not blocking\n", __func__);
        return E_AGAIN;
    }

    return 0;
}

i32 thread_has_waiters(wait_queue* wq)
{
    if (!wq) {
        log_warn("%s: wait queue is null\n", __func__);
        return E_INVAL;
    }

    if (!may_run_directly()) {
        proc_thread_ctrl config = {0};
        config.cmd = THREAD_CTRL_HAS_WAITERS;
        config.param = (void*)wq;
        return syscall(SYSCALL_CTRL_ID_PROC, &config, sizeof(config));
    }

    i32 has_waiters = 0;
    u32 eflags = spinlock_lock_irqsave(&schedule_lock);
    has_waiters = !list_empty(&wq->waiters);
    spinlock_unlock_irqrestore(&schedule_lock, eflags);

    return has_waiters;
}

void thread_wake_one(wait_queue* wq)
{
    if (!wq) {
        log_warn("%s: wait queue is null\n", __func__);
        return;
    }

    if (!may_run_directly()) {
        proc_thread_ctrl config = {0};
        config.cmd = THREAD_CTRL_WAKE_ONE;
        config.param = (void*)wq;
        syscall(SYSCALL_CTRL_ID_PROC, &config, sizeof(config));
        return;
    }

    u32 eflags = spinlock_lock_irqsave(&schedule_lock);
    if (list_empty(&wq->waiters)) {
        spinlock_unlock_irqrestore(&schedule_lock, eflags);
        return;
    }

    list_for_each_safe(pos, n, &wq->waiters) {
        list_node* node = pos;
        tcb* thread = list_entry(node, tcb, wait_node);

        thread->waiting_on = 0;
        list_del(node);
        if (thread->state == TS_PENDING)
            thread->state = TS_READY;

        spinlock_unlock_irqrestore(&schedule_lock, eflags);
        return;
    }

    spinlock_unlock_irqrestore(&schedule_lock, eflags);
}

void thread_wake_by_tid(wait_queue* wq, i32 tid)
{
    if (!wq) {
        log_warn("%s: wait queue is null\n", __func__);
        return;
    }

    if (!may_run_directly()) {
        proc_thread_ctrl config = {0};
        config.cmd = THREAD_CTRL_WAKE_BY_TID;
        config.param = (void*)wq;
        config.tid = tid;
        syscall(SYSCALL_CTRL_ID_PROC, &config, sizeof(config));
        return;
    }

    u32 eflags = spinlock_lock_irqsave(&schedule_lock);
    if (list_empty(&wq->waiters)) {
        spinlock_unlock_irqrestore(&schedule_lock, eflags);
        return;
    }

    list_for_each_safe(pos, n, &wq->waiters) {
        list_node* node = pos;
        tcb* thread = list_entry(node, tcb, wait_node);

        if (thread->tid != tid)
            continue;

        thread->waiting_on = 0;
        list_del(node);
        if (thread->state == TS_PENDING)
            thread->state = TS_READY;
        break;
    }

    spinlock_unlock_irqrestore(&schedule_lock, eflags);
}

void thread_wake_all(wait_queue* wq)
{
    if (!wq) {
        log_warn("%s: wait queue is null\n", __func__);
        return;
    }

    if (!may_run_directly()) {
        proc_thread_ctrl config = {0};
        config.cmd = THREAD_CTRL_WAKE_ALL;
        config.param = (void*)wq;
        syscall(SYSCALL_CTRL_ID_PROC, &config, sizeof(config));
        return;
    }

    u32 eflags = spinlock_lock_irqsave(&schedule_lock);
    if (list_empty(&wq->waiters)) {
        spinlock_unlock_irqrestore(&schedule_lock, eflags);
        return;
    }

    list_for_each_safe(pos, n, &wq->waiters) {
        list_node* node = pos;
        tcb* thread = list_entry(node, tcb, wait_node);

        thread->waiting_on = 0;
        list_del(node);
        if (thread->state == TS_PENDING)
            thread->state = TS_READY;
    }
    spinlock_unlock_irqrestore(&schedule_lock, eflags);
}

tcb* thread_get_by_tid(i32 tid)
{
    u32 eflags = spinlock_lock_irqsave(&schedule_lock);

    list_for_each(node, &threads) {
        tcb* thread = list_entry(node, tcb, node);
        if (thread && thread->tid == tid) {
            spinlock_unlock_irqrestore(&schedule_lock, eflags);
            return thread;
        }
    }
    spinlock_unlock_irqrestore(&schedule_lock, eflags);

    return 0;
}

i32 process_create(proc_priv priv, task_entry entry, void* param)
{
    if (!may_run_directly()) {
        proc_thread_ctrl config = {0};
        config.cmd = PROC_CTRL_CREATE;
        config.priv = (task_priv)priv;
        config.entry = entry;
        config.param = param;

        return syscall(SYSCALL_CTRL_ID_PROC, &config, sizeof(config));
    }

    int ret = 0;
    pcb* proc = 0;
    u32 eflags = 0;

    if (!g_krn_vmm || !g_krn_vmm->page_tbl) {
        log_err("%s: process environment not setup\n", __func__);
        return E_FAULT;
    }

    proc = (pcb*)malloc(sizeof(pcb));
    if (!proc) {
        log_err("%s: failed to alloc memory for pcb\n", __func__);
        return E_NOMEM;
    }

    memset(proc, 0, sizeof(pcb));
    proc->priv = priv;
    proc->state = PS_READY;

    ret = vmm_create_space(g_krn_vmm->pmm, &proc->vmm);
    if (ret) {
        log_err("%s: failed to create vmm for process, ret = %d\n",
                __func__, ret);
        free(proc);
        return ret;
    }

    ret = vmm_map_kernel_window(proc->vmm.page_tbl);
    if (ret) {
        log_err("%s: failed to map kernel window for process, ret = %d\n",
                __func__, ret);
        if (!vmm_destroy_space(&proc->vmm))
            free(proc);
        return ret;
    }

    ret = portal_init(&proc->portal_id);
    if (ret) {
        log_err("%s: failed to init portal for process, ret = %d\n",
                __func__, ret);
        if (!vmm_destroy_space(&proc->vmm))
            free(proc);
        return ret;
    }

    list_init(&proc->node);
    list_init(&proc->children);

    eflags = spinlock_lock_irqsave(&schedule_lock);
    proc->pid = used_pid++;
    list_add(&proc->node, &processes);
    spinlock_unlock_irqrestore(&schedule_lock, eflags);

    ret = thread_create((task_priv)priv, entry, param, proc);
    if (ret < 0) {
        log_err("%s: failed to create main thread for process\n", __func__);

        eflags = spinlock_lock_irqsave(&schedule_lock);
        list_del(&proc->node);
        spinlock_unlock_irqrestore(&schedule_lock, eflags);

        portal_destroy(proc->portal_id);
        if (!vmm_destroy_space(&proc->vmm))
            free(proc);

        return ret;
    }

    return proc->pid;
}


static int elf_load_image(vmm_space* vmm, const void* image, u32 image_size, u32* out_entry)
{
    elf_image img = {0};
    void* dst[ELF_MAX_LOAD_SEGMENTS] = {0};
    u32 va[ELF_MAX_LOAD_SEGMENTS] = {0};
    u32 pa[ELF_MAX_LOAD_SEGMENTS] = {0};
    u32 sz[ELF_MAX_LOAD_SEGMENTS] = {0};
    u32 n = 0;
    int ret;

    if (!vmm || !vmm->pmm || !image || !out_entry)
        return E_INVAL;

    ret = elf_parse(image, image_size, &img);
    if (ret)
        return ret;

    /* the entry point has to land in the user window as well */
    if (!u32_range_within(img.entry, 1, USER_BASE_VA, KERNEL_BASE_VA))
        return E_INVAL;

    for (u32 i = 0; i < img.seg_count; i++) {
        u32 page_base = img.seg[i].vaddr & ~(PAGE_SIZE - 1);
        u32 offset    = img.seg[i].vaddr - page_base;
        u32 size;

        /* user mappings only, and the whole segment has to fit the window */
        if (!u32_range_within(img.seg[i].vaddr, img.seg[i].memsz,
                              USER_BASE_VA, KERNEL_BASE_VA)) {
            ret = E_INVAL;
            goto fail;
        }

        /* a segment may start mid-page and always needs room for its bss tail */
        if (!u32_align_up(offset + img.seg[i].memsz, PAGE_SIZE, &size)) {
            ret = E_INVAL;
            goto fail;
        }

        if (pmm_alloc_blocks(vmm->pmm, size, &pa[n])) {
            ret = E_NOMEM;
            goto fail;
        }

        if (!vmm_map_pages_at(vmm, page_base, pa[n],
                              size / PAGE_SIZE, PTE_USER_PAGE)) {
            pmm_free_blocks(vmm->pmm, pa[n], size);
            ret = E_NOMEM;
            goto fail;
        }

        va[n]  = page_base;
        dst[n] = (u8*)pa_to_va(pa[n]) + offset;     /* kernel-side alias */
        sz[n] = size;
        n++;
    }

    ret = elf_load_into(image, image_size, &img, dst);
    if (ret)
        goto fail;

    *out_entry = img.entry;
    return 0;

fail:
    while (n > 0) {
        n--;
        vmm_unmap_pages(vmm, va[n]);
        pmm_free_blocks(vmm->pmm, pa[n], sz[n]);
    }

    return ret;
}

i32 process_load_from_elf(const char* name)
{
    if (!may_run_directly()) {
        proc_thread_ctrl config = {0};
        config.cmd = PROC_CTRL_LOAD_FROM_ELF;
        config.param = (void*)name;

        return syscall(SYSCALL_CTRL_ID_PROC, &config, sizeof(config));
    }

    int ret = 0;
    pcb* proc = 0;
    u32 eflags = 0;
    int cnt = mboot_module_count();
    u8* start_va = 0;
    u8* end_va = 0;
    u32 file_size = 0;
    u32 align_size = 0;
    u32 load_pa = 0;
    u32 load_va = 0;
    u32 entry = 0;
    int i = 0;

    if (!g_krn_vmm || !g_krn_vmm->page_tbl) {
        log_err("%s: process environment not setup\n", __func__);
        return E_FAULT;
    }

    proc = (pcb*)malloc(sizeof(pcb));
    if (!proc) {
        log_err("%s: failed to alloc memory for pcb\n", __func__);
        return E_NOMEM;
    }

    memset(proc, 0, sizeof(pcb));
    proc->priv = PROC_PRIV_USER;
    proc->state = PS_READY;

    list_init(&proc->node);
    list_init(&proc->children);

    for (i = 0; i < cnt; i++) {
        if (mboot_module_get(i, &start_va, &end_va) != 0)
            continue;
        if (!module_name_matches(mboot_module_name(i), name))
            continue;

        file_size = (u32)end_va - (u32)start_va;
        if (!u32_align_up(file_size, PAGE_SIZE, &align_size))
            continue;

        if (pmm_alloc_blocks(g_krn_vmm->pmm, align_size, &load_pa)) {
            ret = E_NOMEM;
            goto failed;
        }

        load_va = (u32)pa_to_va(load_pa);
        memcpy((void*)load_va, start_va, file_size);
        memset((void*)load_va + file_size, 0, align_size - file_size);

        ret = vmm_create_space(g_krn_vmm->pmm, &proc->vmm);
        if (ret) {
            pmm_free_blocks(g_krn_vmm->pmm, load_pa, align_size);
            log_err("%s: failed to create vmm for process, ret = %d\n",
                    __func__, ret);
            goto failed;
        }

        ret = vmm_map_kernel_window(proc->vmm.page_tbl);
        if (ret) {
            pmm_free_blocks(g_krn_vmm->pmm, load_pa, align_size);
            log_err("%s: failed to map kernel window for process, ret = %d\n",
                    __func__, ret);
            goto failed;
        }

        ret = portal_init(&proc->portal_id);
        if (ret) {
            log_err("%s: failed to init portal for process, ret = %d\n",
                    __func__, ret);
            goto failed;
        }

        ret = elf_load_image(&proc->vmm, (void*)load_va, align_size, &entry);
        if (ret) {
            pmm_free_blocks(g_krn_vmm->pmm, load_pa, align_size);
            log_err("%s: elf_load_image('%s') failed, return %d", __func__, name, ret);
            goto failed;
        }
        pmm_free_blocks(g_krn_vmm->pmm, load_pa, align_size);

        eflags = spinlock_lock_irqsave(&schedule_lock);
        proc->pid = used_pid++;
        list_add(&proc->node, &processes);
        spinlock_unlock_irqrestore(&schedule_lock, eflags);

        ret = thread_create(TASK_PRIV_USER, (task_entry)entry, 0, proc);
        if (ret < 0) {
            eflags = spinlock_lock_irqsave(&schedule_lock);
            list_del(&proc->node);
            spinlock_unlock_irqrestore(&schedule_lock, eflags);

            log_err("%s: failed to create main thread for process\n", __func__);
            goto failed;
        }

        return proc->pid;
    }

failed:
    if (proc->portal_id)
        portal_destroy(proc->portal_id);

    if (proc->vmm.page_tbl) {
        if (!vmm_destroy_space(&proc->vmm))
            free(proc);
    }
    return ret ? ret : E_NOTFOUND;
}

void process_exit(i32 pid)
{
    if (!may_run_directly()) {
        proc_thread_ctrl config = {0};
        config.cmd = PROC_CTRL_EXIT;
        config.pid = pid;

        syscall(SYSCALL_CTRL_ID_PROC, &config, sizeof(config));
        return;
    }

    pcb* proc = 0;
    tcb* curr_thread = 0;
    u32 eflags = 0;
    u8 self_in_del_list = 0;

    proc = process_get_by_pid(pid);
    if (!proc)
        return;

    eflags = spinlock_lock_irqsave(&schedule_lock);
    curr_thread = thread_get_current();
    list_for_each_safe(pos, n, &proc->children) {
        tcb* thread = list_entry(pos, tcb, this_child);
        if (thread == curr_thread) {
            self_in_del_list = 1;
            thread->state = TS_ZOMBIE;
            continue;
        }

        // do not call thread_exit() here to prevent schedule
        list_del(&thread->node);
        list_del(&thread->this_child);
        if (thread->waiting_on) {
            list_del(&thread->wait_node);
            thread->waiting_on = 0;
        }
        memset(thread, 0, sizeof(tcb));
        free(thread);
    }

    // no children: leave it in the zombie list, process_release_zombies()
    // will destroy the portal/vmm outside schedule_lock and retry on error.
    if (list_empty(&proc->children)) {
        proc->state = PS_ZOMBIE;
        spinlock_unlock_irqrestore(&schedule_lock, eflags);
        return;
    }

    // child in running
    proc->state = PS_ZOMBIE;
    spinlock_unlock_irqrestore(&schedule_lock, eflags);
    if (self_in_del_list)
        thread_exit(curr_thread->tid);
    cpu_halt();
}

void process_block(i32 pid)
{
    if (!may_run_directly()) {
        proc_thread_ctrl config = {0};
        config.cmd = PROC_CTRL_BLOCK;
        config.pid = pid;

        syscall(SYSCALL_CTRL_ID_PROC, &config, sizeof(config));
        return;
    }

    u32 eflags = 0;
    pcb* proc = 0;
    u8 need_schedule = 0;

    proc = process_get_by_pid(pid);
    if (!proc) {
        log_warn("%s: no such process\n", __func__);
        return;
    }

    eflags = spinlock_lock_irqsave(&schedule_lock);
    if (proc->state != PS_READY) {
        log_warn("%s: the process is already blocked\n", __func__);
        spinlock_unlock_irqrestore(&schedule_lock, eflags);
        return;
    }

    proc->state = PS_PENDING;
    list_for_each(pos, &proc->children) {
        tcb* thread = list_entry(pos, tcb, this_child);
        if (thread == thread_get_current())
            need_schedule = 1;
    }
    spinlock_unlock_irqrestore(&schedule_lock, eflags);

    if (need_schedule) {
        tcb* thread = thread_get_current();
        thread_switch(TS_PENDING, thread_get_next_runnable(thread));
    }
}

void process_unblock(i32 pid)
{
    if (!may_run_directly()) {
        proc_thread_ctrl config = {0};
        config.cmd = PROC_CTRL_UNBLOCK;
        config.pid = pid;

        syscall(SYSCALL_CTRL_ID_PROC, &config, sizeof(config));
        return;
    }

    u32 eflags = 0;
    pcb* proc = 0;

    proc = process_get_by_pid(pid);
    if (!proc) {
        log_warn("%s: no such process\n", __func__);
        return;
    }

    eflags = spinlock_lock_irqsave(&schedule_lock);
    if (proc->state != PS_PENDING) {
        log_warn("%s: the process is already unblocked\n", __func__);
        spinlock_unlock_irqrestore(&schedule_lock, eflags);
        return;
    }

    proc->state = PS_READY;
    list_for_each(pos, &proc->children) {
        tcb* thread = list_entry(pos, tcb, this_child);
        if (thread->state == TS_PENDING)
            thread->state = TS_READY;
    }
    spinlock_unlock_irqrestore(&schedule_lock, eflags);
}

static void process_timer_handler(void* context)
{
    (void)context;

    static u32 timeslice = 0;
    timeslice++;

    if (timeslice < 10)
        return;

    timeslice = 0;
    LOG("%s: timer interrupt, yield current thread\n", __func__);
    thread_yield();
}

static int process_syscall_exec(void* data)
{
    proc_thread_ctrl* cfg = (proc_thread_ctrl*)data;
    if (!cfg)
        return E_INVAL;

    switch (cfg->cmd) {
        case THREAD_CTRL_CREATE: {
            int tid = thread_create(cfg->priv, cfg->entry,
                                    cfg->param, cfg->thread_parent);
            if (tid < 0)
                return tid;

            cfg->tid = tid;
            return 0;
        }
        case THREAD_CTRL_DELETE:
            thread_exit(cfg->tid);
            return 0;
        case THREAD_CTRL_YIELD:
            thread_yield();
            return 0;
        case THREAD_CTRL_BLOCK:
            thread_block(cfg->tid);
            return 0;
        case THREAD_CTRL_UNBLOCK:
            thread_unblock(cfg->tid);
            return 0;
        case THREAD_CTRL_PREPARE_WAIT:
            return thread_prepare_wait((wait_queue*)cfg->param);
        case THREAD_CTRL_WAIT:
            return thread_wait();
        case THREAD_CTRL_HAS_WAITERS:
            return thread_has_waiters((wait_queue*)cfg->param);
        case THREAD_CTRL_WAKE_ONE:
            thread_wake_one((wait_queue*)cfg->param);
            return 0;
        case THREAD_CTRL_WAKE_BY_TID:
            thread_wake_by_tid((wait_queue*)cfg->param, cfg->tid);
            return 0;
        case THREAD_CTRL_WAKE_ALL:
            thread_wake_all((wait_queue*)cfg->param);
            return 0;
        case PROC_CTRL_CREATE:
            return process_create((proc_priv)cfg->priv, cfg->entry, cfg->param);
        case PROC_CTRL_LOAD_FROM_ELF:
            return process_load_from_elf(cfg->param);
        case PROC_CTRL_EXIT:
            process_exit(cfg->pid);
            return 0;
        case PROC_CTRL_BLOCK:
            process_block(cfg->pid);
            return 0;
        case PROC_CTRL_UNBLOCK:
            process_unblock(cfg->pid);
            return 0;
        default:
            log_err("%s: unknown command %d\n", __func__, cfg->cmd);
            return E_INVAL;
    }
}

void process_env_init(vmm_space* vmm)
{
    g_krn_vmm = vmm;

    tss_init();
    irq_request(&g_proc_timer_irq, "proc_timer", 0, 0, process_timer_handler, 0);
    if (g_proc_timer_irq)
        irq_unmask(g_proc_timer_irq);

    syscall_register(SYSCALL_CTRL_ID_PROC, process_syscall_exec,
                     sizeof(proc_thread_ctrl));

    portal_env_init();
}
