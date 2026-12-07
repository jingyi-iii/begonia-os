#include "portal.h"
#include "errno.h"
#include "string.h"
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

/* caller must hold portal_lock */
static portal* portal_get_by_id(i32 id)
{
    list_for_each(node, &portals) {
        portal* p = list_entry(node, portal, this_node);
        if (p->id == id)
            return p;
    }

    return 0;
}

/* pin a portal while a call/wait is using it */
static portal* portal_get_ref(i32 id)
{
    u32 eflags = spinlock_lock_irqsave(&portal_lock);
    portal* p = portal_get_by_id(id);

    if (p)
        p->refs++;

    spinlock_unlock_irqrestore(&portal_lock, eflags);
    return p;
}

static void portal_put_ref(portal* p)
{
    if (!p)
        return;

    u32 eflags = spinlock_lock_irqsave(&portal_lock);
    if (p->refs)
        p->refs--;
    spinlock_unlock_irqrestore(&portal_lock, eflags);
}

static void portal_put_ref_pair(portal* a, portal* b)
{
    u32 eflags = spinlock_lock_irqsave(&portal_lock);

    if (a && a->refs)
        a->refs--;
    if (b && b->refs)
        b->refs--;

    spinlock_unlock_irqrestore(&portal_lock, eflags);
}

int portal_init(i32* out_id)
{
    if (!out_id)
        return E_INVAL;

    portal* p = (portal*)malloc(sizeof(portal));
    if (!p)
        return E_NOMEM;

    memset(p, 0, sizeof(portal));
    p->refs = 1;
    p->wait_sem = semaphore_create(0);
    if (!p->wait_sem) {
        free(p);
        return E_NOMEM;
    }

    list_init(&p->reqs);
    list_init(&p->resps);
    list_init(&p->this_node);

    u32 eflags = spinlock_lock_irqsave(&portal_lock);
    p->id = used_portal_id++;
    list_add(&p->this_node, &portals);
    spinlock_unlock_irqrestore(&portal_lock, eflags);

    *out_id = p->id;
    return 0;
}

int portal_destroy(i32 id)
{
    u32 eflags = spinlock_lock_irqsave(&portal_lock);
    portal* p = portal_get_by_id(id);

    if (!p) {
        spinlock_unlock_irqrestore(&portal_lock, eflags);
        return E_NOTFOUND;
    }

    if (p->refs != 1 ||
        !list_empty(&p->reqs) ||
        !list_empty(&p->resps)) {
        spinlock_unlock_irqrestore(&portal_lock, eflags);
        return E_BUSY;
    }

    if (semaphore_destroy(p->wait_sem)) {
        spinlock_unlock_irqrestore(&portal_lock, eflags);
        return E_BUSY;
    }

    list_del(&p->this_node);
    spinlock_unlock_irqrestore(&portal_lock, eflags);

    free(p);
    return 0;
}

int portal_call(i32 src_id, void* data, u32 size, u32 dest_id)
{
    portal_req* req = 0;
    portal_resp* resp = 0;
    portal* src = 0;
    portal* dest = 0;
    u8* payload = 0;
    int ret = 0;
    int req_added = 0;
    int resp_added = 0;
    u32 eflags = 0;

    if (!may_run_directly()) {
        portal_ctrl_config cfg = {0};
        cfg.cmd = PORTAL_CTRL_CALL;
        cfg.dest_id = dest_id;
        cfg.src_id = src_id;
        cfg.data = data;
        cfg.size = size;
        cfg.ret = syscall(SYSCALL_CTRL_ID_PORTAL, &cfg, sizeof(cfg));
        return cfg.ret;
    }

    src = portal_get_ref(src_id);
    if (!src)
        return E_NOTFOUND;

    dest = portal_get_ref(dest_id);
    if (!dest) {
        portal_put_ref(src);
        return E_NOTFOUND;
    }

    req = (portal_req*)malloc(sizeof(portal_req));
    if (!req) {
        ret = E_NOMEM;
        goto cleanup;
    }

    resp = (portal_resp*)malloc(sizeof(portal_resp));
    if (!resp) {
        ret = E_NOMEM;
        goto cleanup;
    }

    if (size > 0) {
        payload = (u8*)malloc(size);
        if (!payload) {
            ret = E_NOMEM;
            goto cleanup;
        }
        memcpy(payload, data, size);
    }

    memset(resp, 0, sizeof(*resp));
    resp->src_id = src_id;
    resp->dest_id = dest_id;
    resp->reply_sem = semaphore_create(0);
    if (!resp->reply_sem) {
        ret = E_NOMEM;
        goto cleanup;
    }
    list_init(&resp->this_node);

    memset(req, 0, sizeof(*req));
    req->src_id = src_id;
    req->dest_id = dest_id;
    req->payload = payload;
    req->payload_size = size;
    req->resp = resp;
    list_init(&req->this_node);

    eflags = spinlock_lock_irqsave(&portal_lock);
    list_add(&req->this_node, &dest->reqs);
    req_added = 1;
    list_add(&resp->this_node, &src->resps);
    resp_added = 1;
    spinlock_unlock_irqrestore(&portal_lock, eflags);

    ret = semaphore_signal(dest->wait_sem);
    if (ret)
        goto cleanup;

    ret = semaphore_wait(resp->reply_sem);
    if (ret)
        goto cleanup;

    ret = resp->ret;

    /* the server takes the payload when it dequeues the request */
    payload = 0;

cleanup:
    if (req_added || resp_added) {
        eflags = spinlock_lock_irqsave(&portal_lock);
        if (req_added)
            list_del(&req->this_node);
        if (resp_added)
            list_del(&resp->this_node);
        spinlock_unlock_irqrestore(&portal_lock, eflags);
    }

    if (resp && resp->reply_sem)
        semaphore_destroy(resp->reply_sem);

    /* payload may already have been consumed by the server's wait */
    if (req && req->payload == 0)
        payload = 0;

    if (payload)
        free(payload);
    if (req)
        free(req);
    if (resp)
        free(resp);

    portal_put_ref_pair(src, dest);

    return ret;
}

portal_req* portal_wait(i32 src_id, void* buf, u32 buf_size, u32* out_size)
{
    portal_req* req = 0;
    portal* p = 0;
    u32 eflags = 0;
    u32 size = 0;

    if (!may_run_directly()) {
        portal_ctrl_config cfg = {0};
        cfg.cmd = PORTAL_CTRL_WAIT;
        cfg.src_id = src_id;
        cfg.data = buf;
        cfg.size = buf_size;

        (void)syscall(SYSCALL_CTRL_ID_PORTAL, &cfg, sizeof(cfg));

        if (out_size)
            *out_size = cfg.out_size;

        return (portal_req*)cfg.req;
    }

    p = portal_get_ref(src_id);
    if (!p)
        return 0;

    if (semaphore_wait(p->wait_sem)) {
        portal_put_ref(p);
        return 0;
    }

    eflags = spinlock_lock_irqsave(&portal_lock);
    if (!list_empty(&p->reqs))
        req = list_entry(p->reqs.next, portal_req, this_node);

    if (!req) {
        spinlock_unlock_irqrestore(&portal_lock, eflags);
        portal_put_ref(p);
        return 0;
    }

    /*
     * Do not dequeue the request if the caller's buffer is too small.
     * Leave it in the queue, tell the caller the required size and wake
     * another waiter so the request is not stuck.
     */
    if (req->payload_size > buf_size) {
        spinlock_unlock_irqrestore(&portal_lock, eflags);
        if (out_size)
            *out_size = req->payload_size;
        semaphore_signal(p->wait_sem);
        portal_put_ref(p);
        return 0;
    }

    list_del(&req->this_node);
    spinlock_unlock_irqrestore(&portal_lock, eflags);

    size = req->payload_size;
    if (size && req->payload)
        memcpy(buf, req->payload, size);

    if (req->payload) {
        free(req->payload);
        req->payload = 0;
    }
    req->payload_size = 0;

    if (out_size)
        *out_size = size;

    portal_put_ref(p);
    return req;
}

int portal_reply(portal_req* req, int resp_ret)
{
    int ret = 0;

    if (!may_run_directly()) {
        portal_ctrl_config cfg = {0};
        cfg.cmd = PORTAL_CTRL_REPLY;
        cfg.req = req;
        cfg.ret = resp_ret;
        return syscall(SYSCALL_CTRL_ID_PORTAL, &cfg, sizeof(cfg));
    }

    if (!req || !req->resp || !req->resp->reply_sem)
        return E_INVAL;

    if (req->resp->replied)
        return E_ALREADY;

    req->resp->ret = resp_ret;
    req->resp->replied = 1;
    ret = semaphore_signal(req->resp->reply_sem);
    if (ret)
        req->resp->replied = 0;

    return ret;
}

static int portal_exec(portal_ctrl_config* cfg)
{
    if (!cfg)
        return E_INVAL;

    switch (cfg->cmd) {
    case PORTAL_CTRL_CALL:
        return portal_call(cfg->src_id, cfg->data, cfg->size, cfg->dest_id);

    case PORTAL_CTRL_REPLY:
        return portal_reply(cfg->req, cfg->ret);

    case PORTAL_CTRL_WAIT:
        cfg->req = portal_wait(cfg->src_id, cfg->data, cfg->size,
                               &cfg->out_size);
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

int portal_env_init(void)
{
    return syscall_register(SYSCALL_CTRL_ID_PORTAL,
            portal_syscall_isr, sizeof(portal_ctrl_config));
}
