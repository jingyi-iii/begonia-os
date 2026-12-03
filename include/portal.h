#ifndef PORTAL_H
#define PORTAL_H

#include "typedefs.h"
#include "semaphore.h"
#include "list.h"
#include "mm/vmm.h"

#define PORTAL_ID_ANY  (0)

typedef enum portal_ctrl_cmd {
    PORTAL_CTRL_CALL,
    PORTAL_CTRL_WAIT,
    PORTAL_CTRL_REPLY,
} portal_ctrl_cmd;

typedef struct portal_resp {
    u8*         payload;
    u32         resp_size;
    int         ret;
} portal_resp;

typedef struct portal_req {
    u32         src_id;
    u32         dest_id;
    void*       shm_va;
    u32         shm_size;
    int         dequeued;
    semaphore*  done_sem;
    portal_resp resp;
    list_node   this_node;
} portal_req;

typedef struct portal {
    u32         id;
    vmm_space*  vmm;
    list_node   reqs;
    semaphore*  req_sem;
    list_node   this_node;
} portal;

typedef struct portal_ctrl_config {
    portal_ctrl_cmd cmd;
    u32             src_id;
    u32             dest_id;
    void*           va;
    u32             va_size;
    portal_req*     req;
    void*           out;
    void*           in;
    int             ret;
} portal_ctrl_config;

int         portal_init     (vmm_space* vmm, u32* out_id);
int         portal_destroy  (u32 portal_id);
int         portal_call     (u32 src_id, void* va, u32 size, u32 dest_id);
portal_req* portal_wait     (u32 id, void** out_shm_va, u32* out_shm_size);
int         portal_reply    (portal_req* req, int resp_ret);
int         portal_env_init (void);

#endif
