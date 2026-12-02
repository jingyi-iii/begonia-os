#ifndef SHM_H
#define SHM_H

#include "mm/vmm.h"

int shm_share(vmm_space* src, vmm_space* dest,
        u32 src_va, size_t src_size, u32* out_va);
int shm_unshare(vmm_space* vmm, u32 va);

#endif
