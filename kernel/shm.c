#include "shm.h"
#include "range.h"
#include "log.h"
#include "heap.h"
#include "string.h"

typedef struct shm_info {
    i32         src_pid;
    i32         dest_pid;
    pmm_space*  pmm;
    u32         pa;
    u32         size;
    u32         src_va;
    u32         dest_va;
    list_node   node;
} shm_info;

static DECLARE_HEAD_NODE(inflight_shms);
static DECLARE_SPINLOCK(shm_lock);

int shm_share(i32 target_pid, u32 src_va, size_t src_size, u32* out_va)
{
    tcb* thread = thread_get_current();
    pcb* src = thread ? thread->parent : 0;
    pcb* target = proc_get_by_pid(target_pid);
    u32 pa = 0;
    u32 pa_size = 0;
    u32 mapping_size = 0;
    int ret = 0;

    if (!out_va)
        return E_INVAL;

    *out_va = 0;

    if (!src || !target)
        return E_NOTFOUND;

    if (!IS_4KB_ALIGN(src_va))
        return E_INVAL;

    if (vmm_va_to_pa(&src->vmm, src_va, &pa, &pa_size))
        return E_NOTFOUND;

    if (!u32_align_up(src_size, PAGE_SIZE, &mapping_size))
        return E_INVAL;

    if (mapping_size == 0 || mapping_size > pa_size)
        return E_INVAL;

    shm_info* info = (shm_info*)malloc(sizeof(shm_info));
    if (!info)
        return E_NOMEM;

    ret = pmm_ref_blocks(src->vmm.pmm, pa, mapping_size);
    if (ret) {
        free(info);
        return ret;
    }

    *out_va = (u32)vmm_map_pages(&target->vmm, pa,
                mapping_size / PAGE_SIZE, PTE_USER_PAGE);
    if (!(*out_va)) {
        log_err("%s: failed to map the pages in target process\n", __func__);
        pmm_free_blocks(src->vmm.pmm, pa, mapping_size);
        free(info);
        *out_va = 0;
        return E_NOMEM;
    }

    memset(info, 0, sizeof(shm_info));
    info->src_pid = src->pid;
    info->dest_pid = target->pid;
    info->src_va = src_va;
    info->dest_va = *out_va;
    info->pmm = src->vmm.pmm;
    info->pa = pa;
    info->size = mapping_size;

    u32 eflags = spinlock_lock_irqsave(&shm_lock);
    list_add(&info->node, &inflight_shms);
    spinlock_unlock_irqrestore(&shm_lock, eflags);

    return 0;
}

int shm_unshare(i32 target_pid, u32 target_va)
{
    pcb* target = proc_get_by_pid(target_pid);
    int ret = 0;
    int found = 0;
    shm_info tmp = {0};
    shm_info* p_tmp = 0;

    if (!target)
        return E_NOTFOUND;

    u32 eflags = spinlock_lock_irqsave(&shm_lock);
    list_for_each_safe(pos, n, &inflight_shms) {
        shm_info* info = list_entry(pos, shm_info, node);

        if (info->dest_pid != target_pid || info->dest_va != target_va)
            continue;

        memcpy(&tmp, info, sizeof(shm_info));
        found = 1;
        p_tmp = info;
        list_del(&info->node);
        break;
    }
    spinlock_unlock_irqrestore(&shm_lock, eflags);

    if (!found)
        return E_INVAL;

    ret = vmm_unmap_pages(&target->vmm, target_va);
    if (ret) {
        log_err("%s: failed to unmap the pages\n", __func__);
        goto failed;
    }

    ret = pmm_free_blocks(tmp.pmm, tmp.pa, tmp.size);
    if (ret) {
        log_err("%s: failed to free the pmm blocks\n", __func__);
        goto failed;
    }

    eflags = spinlock_lock_irqsave(&shm_lock);
    list_del(&tmp.node);
    free(p_tmp);
    spinlock_unlock_irqrestore(&shm_lock, eflags);
    return 0;

failed:
    eflags = spinlock_lock_irqsave(&shm_lock);
    list_add(&p_tmp->node, &inflight_shms);
    spinlock_unlock_irqrestore(&shm_lock, eflags);
    return ret;
}

int shm_unshare_by_pid(i32 pid)
{
    int ret = 0;

    u32 eflags = spinlock_lock_irqsave(&shm_lock);
    list_for_each_safe(pos, n, &inflight_shms) {
        shm_info* info = list_entry(pos, shm_info, node);
        pcb* src = 0;
        pcb* dest = 0;

        if (pid == info->src_pid || pid == info->dest_pid) {
            src = proc_get_by_pid(info->src_pid);
            dest = proc_get_by_pid(info->dest_pid);
            if (!src || !dest)
                continue;

            ret = vmm_unmap_pages(&dest->vmm, info->dest_va);
            if (ret) {
                spinlock_unlock_irqrestore(&shm_lock, eflags);
                log_err("%s: failed to unmap the pages\n", __func__);
                return ret;
            }

            ret = pmm_free_blocks(info->pmm, info->pa, info->size);
            if (ret) {
                spinlock_unlock_irqrestore(&shm_lock, eflags);
                log_err("%s: failed to free the pmm blocks\n", __func__);
                return ret;
            }

            list_del(&info->node);
            free(info);
        }
    }
    spinlock_unlock_irqrestore(&shm_lock, eflags);

    return 0;
}