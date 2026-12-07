#ifndef PORTAL_H
#define PORTAL_H

#include "typedefs.h"
#include "semaphore.h"
#include "list.h"

/* please use shm to share data greater than this size */
#define PORTAL_BUFFER_SIZE  (256)

typedef enum portal_ctrl_cmd {
    PORTAL_CTRL_CALL,
    PORTAL_CTRL_WAIT,
    PORTAL_CTRL_REPLY,
} portal_ctrl_cmd;

struct portal_resp;

typedef struct portal_req {
    i32                 src_id;
    i32                 dest_id;
    u8*                 payload;
    u32                 payload_size;
    struct portal_resp* resp;
    list_node           this_node;
} portal_req;

typedef struct portal_resp {
    i32                 src_id;
    i32                 dest_id;
    semaphore*          reply_sem;
    int                 ret;
    int                 replied;
    list_node           this_node;
} portal_resp;

typedef struct portal {
    i32                 id;
    u32                 refs;
    list_node           reqs;
    list_node           resps;
    semaphore*          wait_sem;
    list_node           this_node;
} portal;

typedef struct portal_ctrl_config {
    portal_ctrl_cmd     cmd;
    i32                 src_id;
    i32                 dest_id;
    portal_req*         req;
    void*               data;
    u32                 size;
    u32                 out_size;
    int                 ret;
} portal_ctrl_config;

int         portal_init     (i32* out_id);
int         portal_destroy  (i32 id);
int         portal_call     (i32 src_id, void* data, u32 size, u32 dest_id);
portal_req* portal_wait     (i32 src_id, void* buf, u32 buf_size, u32* out_size);
int         portal_reply    (portal_req* req, int ret);
int         portal_env_init (void);

#endif
