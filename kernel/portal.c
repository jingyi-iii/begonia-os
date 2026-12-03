#include "portal.h"
#include "errno.h"
#include "string.h"
#include "shm.h"
#include "spinlock.h"
#include "syscall.h"
#include "heap.h"
#include "log.h"
#include "cpu.h"

static DECLARE_HEAD_NODE(portals);
static spinlock portal_lock = SPINLOCK_INIT;
static u32 used_portal_id = 1;

static inline int may_run_directly(void)
{
    return is_user_mode() == 0;
}

static portal* portal_get_by_id(u32 id)
{
    list_for_each(node, &portals) {
        portal* p = list_entry(node, portal, this_node);
        if (p->id == id)
            return p;
    }

    return 0;
}

static int portal_exec(portal_ctrl_config* cfg)
{
    if (!cfg)
        return E_INVAL;

    switch (cfg->cmd) {
    case PORTAL_CTRL_CALL:
        return portal_call(cfg->src_id, cfg->va, cfg->va_size, cfg->dest_id);

    case PORTAL_CTRL_REPLY:
        return portal_reply(cfg->req, cfg->ret);

    case PORTAL_CTRL_WAIT:
        cfg->req = portal_wait(cfg->dest_id, &cfg->va, &cfg->va_size);
        return cfg->req ? 0 : E_NOTFOUND;

    default:
        return E_INVAL;
    }
}

static int portal_syscall_isr(void* data)
{
    portal_ctrl_config* cfg = (portal_ctrl_config*)data;
    if (!cfg)
        return E_INVAL;

    return portal_exec(cfg);
}


int portal_init(vmm_space* vmm, u32* out_id)
{
    if (!vmm || !out_id)
        return E_INVAL;

    portal* p = (portal*)malloc(sizeof(portal));
    if (!p)
        return E_NOMEM;

    memset(p, 0, sizeof(portal));
    p->vmm = vmm;
    p->req_sem = semaphore_create(0);
    if (!p->req_sem) {
        free(p);
        return E_NOMEM;
    }

    list_init(&p->reqs);
    list_init(&p->this_node);

    u32 eflags = spinlock_lock_irqsave(&portal_lock);
    p->id = used_portal_id++;
    list_add(&p->this_node, &portals);
    spinlock_unlock_irqrestore(&portal_lock, eflags);

    *out_id = p->id;
    return 0;
}

int portal_destroy(u32 portal_id)
{
    int ret = 0;

    u32 eflags = spinlock_lock_irqsave(&portal_lock);

    portal* p = portal_get_by_id(portal_id);
    if (!p) {
        spinlock_unlock_irqrestore(&portal_lock, eflags);
        return E_NOTFOUND;
    }

    /* A portal cannot be torn down while a server or client is blocked on
     * one of its semaphores.  Check first so a failed destroy leaves every
     * semaphore intact. */
    if (p->req_sem) {
        ret = thread_has_waiters(&p->req_sem->wq);
        if (ret) {
            spinlock_unlock_irqrestore(&portal_lock, eflags);
            return ret < 0 ? ret : E_BUSY;
        }
    }

    list_for_each(pos, &p->reqs) {
        portal_req* r = list_entry(pos, portal_req, this_node);
        if (!r->done_sem)
            continue;

        ret = thread_has_waiters(&r->done_sem->wq);
        if (ret) {
            spinlock_unlock_irqrestore(&portal_lock, eflags);
            return ret < 0 ? ret : E_BUSY;
        }
    }

    list_for_each_safe(pos, n, &p->reqs) {
        portal_req* r = list_entry(pos, portal_req, this_node);
        list_del(pos);

        if (r->done_sem)
            semaphore_destroy(r->done_sem);
        if (r->shm_va && p->vmm)
            shm_unshare(p->vmm, (u32)r->shm_va);
        free(r);
    }
    list_del(&p->this_node);
    spinlock_unlock_irqrestore(&portal_lock, eflags);

    ret = semaphore_destroy(p->req_sem);
    if (ret)
        log_warn("%s: failed to destroy request semaphore (%d)\n",
                 __func__, ret);

    free(p);
    return 0;
}

int portal_call(u32 src_id, void* va, u32 size, u32 dest_id)
{
    portal_req* req = 0;
    portal* src = 0;
    portal* dest = 0;
    int ret = 0;
    u32 out_va = 0;
    u32 eflags = 0;

    if (!may_run_directly()) {
        portal_ctrl_config cfg;
        cfg.cmd = PORTAL_CTRL_CALL;
        cfg.va = va;
        cfg.va_size = size;
        cfg.dest_id = dest_id;
        cfg.src_id = src_id;
        cfg.ret = syscall(SYSCALL_CTRL_ID_PORTAL, &cfg, sizeof(cfg));

        return cfg.ret;
    }

    src = portal_get_by_id(src_id);
    if (!src)
        return E_NOTFOUND;

    dest = portal_get_by_id(dest_id);
    if (!dest)
        return E_NOTFOUND;

    ret = shm_share(src->vmm, dest->vmm, (u32)va, size, &out_va);
    if (ret)
        return ret;

    req = (portal_req*)malloc(sizeof(portal_req));
    if (!req) {
        shm_unshare(dest->vmm, out_va);
        return E_NOMEM;
    }

    memset(req, 0, sizeof(*req));
    req->src_id = src_id;
    req->dest_id = dest_id;
    req->shm_va = (void*)out_va;
    req->shm_size = size;
    req->done_sem = semaphore_create(0);
    if (!req->done_sem) {
        shm_unshare(dest->vmm, out_va);
        free(req);
        return E_NOMEM;
    }

    eflags = spinlock_lock_irqsave(&portal_lock);
    list_add(&req->this_node, &dest->reqs);
    spinlock_unlock_irqrestore(&portal_lock, eflags);

    semaphore_signal(dest->req_sem);
    semaphore_wait(req->done_sem);

    if (req->shm_va) {
        portal* tmp = portal_get_by_id(req->dest_id);
        if (tmp)
            ret = shm_unshare(tmp->vmm, (u32)req->shm_va);
        else
            ret = E_NOTFOUND;
    }

    eflags = spinlock_lock_irqsave(&portal_lock);
    if (!req->dequeued)
        list_del(&req->this_node);
    spinlock_unlock_irqrestore(&portal_lock, eflags);

    if (req->done_sem) {
        semaphore_destroy(req->done_sem);
        free(req);
    }

    return ret;
}

portal_req* portal_wait(u32 id, void** out_shm_va, u32* out_shm_size)
{
    portal* p = 0;
    portal_req* req = 0;
    u32 eflags = 0;

    if (!may_run_directly()) {
        portal_ctrl_config cfg;
        cfg.cmd = PORTAL_CTRL_WAIT;
        cfg.dest_id = id;
        cfg.ret = syscall(SYSCALL_CTRL_ID_PORTAL, &cfg, sizeof(cfg));

        portal_req* out_req = (portal_req*)cfg.req;

        if (out_req) {
            if (out_shm_va)
                *out_shm_va = (void*)cfg.va;
            if (out_shm_size)
                *out_shm_size = cfg.va_size;
        }

        return out_req;
    }

    p = portal_get_by_id(id);
    if (!p)
        return 0;

    semaphore_wait(p->req_sem);

    eflags = spinlock_lock_irqsave(&portal_lock);
    if (!list_empty(&p->reqs)) {
        req = list_entry(p->reqs.next, portal_req, this_node);
        list_del(&req->this_node);   /* hand off: dequeue now */
        req->dequeued = 1;
    }
    spinlock_unlock_irqrestore(&portal_lock, eflags);

    if (out_shm_va)
        *out_shm_va = req ? req->shm_va : 0;
    if (out_shm_size)
        *out_shm_size = req ? req->shm_size : 0;

    return req;
}

int portal_reply(portal_req* req, int resp_ret)
{
    if (!may_run_directly()) {
        portal_ctrl_config cfg;
        cfg.cmd = PORTAL_CTRL_REPLY;
        cfg.req = req;
        cfg.ret = resp_ret;
        cfg.ret = syscall(SYSCALL_CTRL_ID_PORTAL, &cfg, sizeof(cfg));

        return cfg.ret;
    }

    if (!req || !req->done_sem)
        return E_INVAL;

    req->resp.ret = resp_ret;
    semaphore_signal(req->done_sem);

    return 0;
}

int portal_env_init(void)
{
    return syscall_register(SYSCALL_CTRL_ID_PORTAL,
            portal_syscall_isr, sizeof(portal_ctrl_config));
}
