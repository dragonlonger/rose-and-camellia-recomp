#include "hle.h"
#include "ipc.h"

SERVICE("ldr:ro", ro_service) {
    (void)s;
    if (req->cmd != 4) {
        LOG("[ro] dynamic module request %u unsupported\n", req->cmd);
        resp->result = 0xF001;
        return;
    }
    if (req->data_size < sizeof(uint64_t) || req->ncopy != 1 || req->copy_handles[0] != 0xFFFF8001u) {
        resp->result = 0xE401;
        return;
    }
    LOG("[ro] registered guest process\n");
}
