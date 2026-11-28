/* mfs/mfs_ipc.c - 规范 9.1/9.2 的同步请求处理与畸形输入防线。 */
#include "mfs_int.h"

static int shm_range(unsigned int off, unsigned int len, unsigned int size)
{
    return off <= size && len <= size - off;
}

static unsigned int nul_bytes(const unsigned char* s, unsigned int cap)
{
    unsigned int i;
    for (i = 0; i < cap; i++) if (!s[i]) return i + 1u;
    return 0;
}

/* 路径长度包含末尾 NUL；返回指向请求或共享内存的只读指针。 */
static int req_path(const struct mfs_req* q, unsigned char* shm,
                    unsigned int shm_size, const char** path)
{
    const unsigned char* p;
    if (!q->len || q->len > MFS_PATH_MAX + 1u) return -MFS_EINVAL;
    if (q->len <= sizeof(q->inline_buf)) p = q->inline_buf;
    else {
        if (!shm || !shm_range(q->shm_off, q->len, shm_size)) return -MFS_EINVAL;
        p = shm + q->shm_off;
    }
    if (nul_bytes(p, q->len) != q->len) return -MFS_EINVAL;
    *path = (const char*)p;
    return 0;
}

static int fd_op_ok(unsigned short op)
{
    return op == MFS_IPC_READ || op == MFS_IPC_WRITE || op == MFS_IPC_CLOSE ||
           op == MFS_IPC_FSYNC || op == MFS_IPC_READDIR ||
           op == MFS_IPC_TRUNCATE;
}

static void malformed(struct mfs_resp* r)
{
    r->status = -MFS_EINVAL; r->value = 0;
}

int mfs_ipc_handle(const struct mfs_req* req, struct mfs_resp* resp,
                   unsigned char* shm, unsigned int shm_size)
{
    const char* path;
    unsigned char* data;
    int r = 0;
    if (!resp) return -MFS_EINVAL;
    memset(resp, 0, sizeof(*resp));
    if (!req) { malformed(resp); return 0; }
    if (fd_op_ok(req->op) && req->fd >= MFS_MAX_FD) {
        malformed(resp); return 0;
    }
    switch (req->op) {
    case MFS_IPC_OPEN:
        r = req_path(req, shm, shm_size, &path);
        if (r) break;
        r = mfs_open(path, (int)req->arg0);
        if (r >= 0) { resp->value = (unsigned int)r; r = 0; }
        break;
    case MFS_IPC_OPEN_SNAPSHOT:
        r = req_path(req, shm, shm_size, &path);
        if (r) break;
        r = mfs_open_snapshot(req->arg0, path);
        if (r >= 0) { resp->value = (unsigned int)r; r = 0; }
        break;
    case MFS_IPC_READ:
        if (req->len > MFS_MAX_RW ||
            (req->len > 24u && (!shm || !shm_range(req->shm_off, req->len, shm_size)))) {
            r = -MFS_EINVAL; break;
        }
        data = req->len <= 24u ? resp->inline_buf : shm + req->shm_off;
        {
            unsigned int saved = 0;
            int valid = req->fd < MFS_MAX_FD && G.fds[req->fd].used;
            if (valid) { saved = G.fds[req->fd].pos; G.fds[req->fd].pos = req->offset; }
            r = mfs_read((int)req->fd, data, req->len);
            if (valid) G.fds[req->fd].pos = saved;
        }
        if (r >= 0) {
            resp->value = (unsigned int)r;
            if (req->len <= 24u && r < (int)req->len)
                memset(resp->inline_buf + r, 0, req->len - (unsigned int)r);
            r = 0;
        }
        break;
    case MFS_IPC_WRITE:
        if (req->len > MFS_MAX_RW ||
            (req->len > 24u && (!shm || !shm_range(req->shm_off, req->len, shm_size)))) {
            r = -MFS_EINVAL; break;
        }
        data = req->len <= 24u ? (unsigned char*)req->inline_buf : shm + req->shm_off;
        {
            unsigned int saved = 0;
            int valid = req->fd < MFS_MAX_FD && G.fds[req->fd].used;
            if (valid) { saved = G.fds[req->fd].pos; G.fds[req->fd].pos = req->offset; }
            r = mfs_write((int)req->fd, data, req->len);
            if (valid) G.fds[req->fd].pos = saved;
        }
        if (r >= 0) { resp->value = (unsigned int)r; r = 0; }
        break;
    case MFS_IPC_STAT:
        r = req_path(req, shm, shm_size, &path);
        if (!r) r = mfs_stat(path, (struct mfs_stat*)resp->inline_buf);
        break;
    case MFS_IPC_CLOSE:
        r = mfs_close((int)req->fd); break;
    case MFS_IPC_FSYNC:
        r = mfs_sync(); break;
    case MFS_IPC_MKDIR:
        r = req_path(req, shm, shm_size, &path);
        if (!r) r = mfs_mkdir(path);
        break;
    case MFS_IPC_UNLINK:
        r = req_path(req, shm, shm_size, &path);
        if (!r) r = mfs_unlink(path);
        break;
    case MFS_IPC_RMDIR:
        r = req_path(req, shm, shm_size, &path);
        if (!r) r = mfs_rmdir(path);
        break;
    case MFS_IPC_READDIR:
        if (req->len > MFS_MAX_RW || (!shm && req->len) ||
            !shm_range(req->shm_off, req->len, shm_size)) { r = -MFS_EINVAL; break; }
        data = req->len ? shm + req->shm_off : 0;
        r = mfs_readdir((int)req->fd, data, req->len, req->offset);
        if (r >= 0) { resp->value = (unsigned int)r; r = 0; }
        break;
    case MFS_IPC_RENAME:
        {
            unsigned char* base;
            unsigned int new_len;
            if (!req->arg0 || req->arg0 >= req->len || req->len > 2u * (MFS_PATH_MAX + 1u) ||
                !shm || !shm_range(req->shm_off, req->len, shm_size)) {
                r = -MFS_EINVAL; break;
            }
            base = shm + req->shm_off; new_len = req->len - req->arg0;
            if (nul_bytes(base, req->arg0) != req->arg0 ||
                nul_bytes(base + req->arg0, new_len) != new_len) {
                r = -MFS_EINVAL; break;
            }
            r = mfs_rename((const char*)base, (const char*)(base + req->arg0));
        }
        break;
    case MFS_IPC_TRUNCATE:
        r = mfs_truncate((int)req->fd, req->arg0); break;
    case MFS_IPC_SNAP_CREATE:
        {
            unsigned int id = 0;
            r = mfs_create_snapshot(&id);
            if (!r) resp->value = id;
        }
        break;
    case MFS_IPC_SNAP_RESTORE:
        r = mfs_restore_snapshot(req->arg0); break;
    case MFS_IPC_SNAP_DELETE:
        r = mfs_delete_snapshot(req->arg0); break;
    case MFS_IPC_SNAP_LIST:
        {
            unsigned int count = 0;
            if ((req->len & 3u) || (!shm && req->len) ||
                !shm_range(req->shm_off, req->len, shm_size)) { r = -MFS_EINVAL; break; }
            r = mfs_list_snapshots(req->len ?
                                   (unsigned int*)(shm + req->shm_off) : 0,
                                   req->len / 4u, &count);
            if (!r) resp->value = count;
        }
        break;
    case MFS_IPC_MOUNT:
        r = req_path(req, shm, shm_size, &path);
        if (!r) r = mfs_mount(path, req->arg0);
        break;
    case MFS_IPC_UMOUNT:
        r = mfs_umount(); break;
    case MFS_IPC_FSCK:
        r = mfs_fsck(); break;
    case MFS_IPC_STATFS:
        {
            unsigned int total = 0, free_blocks = 0;
            r = mfs_statfs(&total, &free_blocks);
            if (!r) {
                ((unsigned int*)resp->inline_buf)[0] = total;
                ((unsigned int*)resp->inline_buf)[1] = free_blocks;
            }
        }
        break;
    default:
        r = -MFS_EINVAL; break;
    }
    if (r == -MFS_EUCLEAN && G.mounted) G.degraded_ro = 1;
    resp->status = r;
    return 0;
}