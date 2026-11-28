/* test_ipc.c - Test 10：IPC 正常路径、边界校验与随机畸形请求。 */
#include "mfs_int.h"
#include <stdio.h>
#define BLOCKS 514u
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)
static unsigned char image[BLOCKS * MFS_BLOCK_SIZE];
static struct mfs_blockdev bd;
static int rd(void* c, unsigned int b, void* p)
{ (void)c; if (b >= BLOCKS) return -1; memcpy(p, image + b * 4096u, 4096u); return 0; }
static int wr(void* c, unsigned int b, const void* p)
{ (void)c; if (b >= BLOCKS) return -1; memcpy(image + b * 4096u, p, 4096u); return 0; }
static int fl(void* c) { (void)c; return 0; }
static unsigned int seed = 0x12345678u;
static unsigned int rnd(void)
{ seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; }

static int valid_cases(void)
{
    struct mfs_req q;
    struct mfs_resp r;
    unsigned char shm[2048], data[24];
    unsigned int i, fd;
    memset(&q, 0, sizeof(q));
    q.op = MFS_IPC_OPEN; q.arg0 = MFS_O_CREAT | MFS_O_EXCL | MFS_O_RDWR;
    memcpy(q.inline_buf, "/ipc", 5); q.len = 5;
    CHECK(mfs_ipc_handle(&q, &r, shm, sizeof(shm)) == 0);
    CHECK(r.status == 0); fd = r.value;
    for (i = 0; i < sizeof(data); i++) data[i] = (unsigned char)(i + 1u);
    memset(&q, 0, sizeof(q)); q.op = MFS_IPC_WRITE; q.fd = (unsigned short)fd;
    q.len = 24; memcpy(q.inline_buf, data, sizeof(data));
    CHECK(mfs_ipc_handle(&q, &r, shm, sizeof(shm)) == 0);
    CHECK(r.status == 0 && r.value == 24);
    memset(&q, 0, sizeof(q)); q.op = MFS_IPC_READ; q.fd = (unsigned short)fd; q.len = 24;
    CHECK(mfs_ipc_handle(&q, &r, shm, sizeof(shm)) == 0);
    CHECK(r.status == 0 && r.value == 24 && !memcmp(r.inline_buf, data, sizeof(data)));
    memset(&q, 0, sizeof(q)); q.op = MFS_IPC_CLOSE; q.fd = (unsigned short)fd;
    CHECK(mfs_ipc_handle(&q, &r, shm, sizeof(shm)) == 0 && r.status == 0);

    memset(shm, 0, sizeof(shm));
    strcpy((char*)shm, "/a-path-longer-than-twenty-four-bytes");
    memset(&q, 0, sizeof(q)); q.op = MFS_IPC_OPEN;
    q.arg0 = MFS_O_CREAT | MFS_O_EXCL | MFS_O_RDWR; q.len = strlen((char*)shm) + 1u;
    CHECK(mfs_ipc_handle(&q, &r, shm, sizeof(shm)) == 0 && r.status == 0);
    fd = r.value;
    memset(&q, 0, sizeof(q)); q.op = MFS_IPC_CLOSE; q.fd = (unsigned short)fd;
    CHECK(mfs_ipc_handle(&q, &r, shm, sizeof(shm)) == 0 && r.status == 0);
    return 0;
}

static int malformed_cases(void)
{
    struct mfs_req q;
    struct mfs_resp r;
    unsigned char shm[256];
    memset(shm, 0, sizeof(shm));
    memset(&q, 0, sizeof(q)); q.op = 0xFFFF;
    CHECK(mfs_ipc_handle(&q, &r, shm, sizeof(shm)) == 0 && r.status == -MFS_EINVAL);
    q.op = MFS_IPC_READ; q.fd = 65535;
    CHECK(mfs_ipc_handle(&q, &r, shm, sizeof(shm)) == 0 && r.status == -MFS_EINVAL);
    memset(&q, 0, sizeof(q)); q.op = MFS_IPC_WRITE; q.len = 64; q.shm_off = 0xFFFFFFF0u;
    CHECK(mfs_ipc_handle(&q, &r, shm, sizeof(shm)) == 0 && r.status == -MFS_EINVAL);
    memset(&q, 0, sizeof(q)); q.op = MFS_IPC_OPEN; q.len = 24;
    memset(q.inline_buf, 'x', sizeof(q.inline_buf));
    CHECK(mfs_ipc_handle(&q, &r, shm, sizeof(shm)) == 0 && r.status == -MFS_EINVAL);
    memset(&q, 0, sizeof(q)); q.op = MFS_IPC_RENAME; q.len = 32; q.arg0 = 31;
    CHECK(mfs_ipc_handle(&q, &r, shm, sizeof(shm)) == 0 && r.status == -MFS_EINVAL);
    memset(&q, 0, sizeof(q)); q.op = MFS_IPC_READDIR; q.len = 32; q.shm_off = 250;
    CHECK(mfs_ipc_handle(&q, &r, shm, sizeof(shm)) == 0 && r.status == -MFS_EINVAL);
    printf("Test 10 deterministic malformed requests PASS\n");
    return 0;
}

static int fuzz_cases(void)
{
    unsigned char shm[256];
    unsigned int i, j;
    for (i = 0; i < 5000; i++) {
        struct mfs_req q;
        struct mfs_resp r;
        unsigned char* p = (unsigned char*)&q;
        for (j = 0; j < sizeof(q); j++) p[j] = (unsigned char)rnd();
        for (j = 0; j < sizeof(shm); j++) shm[j] = (unsigned char)rnd();
        memset(&r, 0xA5, sizeof(r));
        CHECK(mfs_ipc_handle(&q, &r, shm, sizeof(shm)) == 0);
        CHECK(r.status <= 0);
    }
    printf("Test 10 PASS: 5000 random requests without crash\n");
    return 0;
}

int main(void)
{
    CHECK(sizeof(struct mfs_req) == 48 && sizeof(struct mfs_resp) == 48);
    bd.read = rd; bd.write = wr; bd.flush = fl; bd.ctx = 0;
    CHECK(mfs_format_bd(&bd, BLOCKS, 1024) == 0);
    CHECK(mfs_mount_bd(&bd, BLOCKS) == 0);
    if (valid_cases() || malformed_cases() || fuzz_cases()) return 1;
    printf("IPC TESTS PASS\n");
    return 0;
}