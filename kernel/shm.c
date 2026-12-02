#include "shm.h"
#include "range.h"
#include "log.h"
#include "heap.h"
#include "string.h"
#include "errno.h"

typedef struct shm_info {
    vmm_space*  src;
    vmm_space*  dest;
    pmm_space*  pmm;
    u32         pa;
    u32         size;
    u32         src_va;
    u32         dest_va;
    list_node   node;
} shm_info;

static DECLARE_HEAD_NODE(inflight_shms);
static DECLARE_SPINLOCK(shm_lock);

int shm_share(vmm_space* src, vmm_space* dest,
        u32 src_va, size_t src_size, u32* out_va)
{
    u32 pa = 0;
    u32 pa_size = 0;
    u32 mapping_size = 0;
    int ret = 0;

    if (!src || !dest || !out_va || src == dest)
        return E_INVAL;

    if (!IS_4KB_ALIGN(src_va))
        return E_INVAL;

    *out_va = 0;
    if (vmm_va_to_pa(src, src_va, &pa, &pa_size))
        return E_NOTFOUND;

    if (!u32_align_up(src_size, PAGE_SIZE, &mapping_size))
        return E_INVAL;

    if (mapping_size == 0 || mapping_size > pa_size)
        return E_INVAL;

    shm_info* info = (shm_info*)malloc(sizeof(shm_info));
    if (!info)
        return E_NOMEM;

    ret = pmm_ref_blocks(src->pmm, pa, mapping_size);
    if (ret) {
        free(info);
        return ret;
    }

    *out_va = (u32)vmm_map_pages(dest, pa,
                mapping_size / PAGE_SIZE, PTE_USER_PAGE);
    if (!(*out_va)) {
        log_err("%s: failed to map the pages in target process\n", __func__);
        pmm_free_blocks(src->pmm, pa, mapping_size);
        free(info);
        *out_va = 0;
        return E_NOMEM;
    }

    memset(info, 0, sizeof(shm_info));
    info->src = src;
    info->dest = dest;
    info->src_va = src_va;
    info->dest_va = *out_va;
    info->pmm = src->pmm;
    info->pa = pa;
    info->size = mapping_size;

    u32 eflags = spinlock_lock_irqsave(&shm_lock);
    list_add(&info->node, &inflight_shms);
    spinlock_unlock_irqrestore(&shm_lock, eflags);

    return 0;
}

int shm_unshare(vmm_space* vmm, u32 va)
{
    int ret = 0;
    int found = 0;
    shm_info tmp = {0};
    shm_info* p_tmp = 0;

    if (!vmm || !va)
        return E_INVAL;

    u32 eflags = spinlock_lock_irqsave(&shm_lock);
    list_for_each_safe(pos, n, &inflight_shms) {
        shm_info* info = list_entry(pos, shm_info, node);

        if (info->dest != vmm || info->dest_va != va)
            continue;

        memcpy(&tmp, info, sizeof(shm_info));
        found = 1;
        p_tmp = info;
        list_del(&info->node);
        break;
    }
    spinlock_unlock_irqrestore(&shm_lock, eflags);

    if (!found)
        return E_NOTFOUND;

    ret = vmm_unmap_pages(vmm, va);
    if (ret) {
        log_err("%s: failed to unmap the pages\n", __func__);
        goto failed;
    }

    ret = pmm_free_blocks(tmp.pmm, tmp.pa, tmp.size);
    if (ret) {
        free(p_tmp);
        log_err("%s: failed to free the pmm blocks\n", __func__);
        return ret;
    }

    free(p_tmp);
    return 0;

failed:
    eflags = spinlock_lock_irqsave(&shm_lock);
    list_add(&p_tmp->node, &inflight_shms);
    spinlock_unlock_irqrestore(&shm_lock, eflags);
    return ret;
}
