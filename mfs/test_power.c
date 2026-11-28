/* test_power.c - 每次写入后掉电与撕裂写：恢复只能是完整旧/新检查点。 */
#include "mfs_int.h"
#include <stdio.h>

#define BLOCKS 514u
#define CHECK(x) do { if (!(x)) { \
    printf("FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)

struct disk {
    unsigned int writes, flushes, crash_after, tear;
    int tripped;
    unsigned char* data;
};
static struct disk d;
static struct mfs_blockdev bd;

static int rd(void* ctx, unsigned int blk, void* buf)
{
    (void)ctx;
    if (blk >= BLOCKS) return -1;
    memcpy(buf, d.data + blk * MFS_BLOCK_SIZE, MFS_BLOCK_SIZE);
    return 0;
}
static int wr(void* ctx, unsigned int blk, const void* buf)
{
    unsigned int n;
    (void)ctx;
    if (blk >= BLOCKS || d.tripped) return -1;
    d.writes++;
    if (d.crash_after && d.writes == d.crash_after) {
        n = d.tear ? d.tear : MFS_BLOCK_SIZE;
        memcpy(d.data + blk * MFS_BLOCK_SIZE, buf, n);
        d.tripped = 1;             /* 本次写已完成（或部分完成）即断电。 */
        return 0;
    }
    memcpy(d.data + blk * MFS_BLOCK_SIZE, buf, MFS_BLOCK_SIZE);
    return 0;
}
static int fl(void* ctx)
{
    (void)ctx;
    if (d.tripped) return -1;
    d.flushes++; return 0;
}

static void arm(unsigned int n, unsigned int tear)
{
    d.writes = 0; d.flushes = 0; d.crash_after = n; d.tear = tear; d.tripped = 0;
}
static void disarm(void)
{
    d.crash_after = 0; d.tear = 0; d.tripped = 0;
}

static int prepare(void)
{
    unsigned char data[128];
    int fd, i;
    for (i = 0; i < 128; i++) data[i] = (unsigned char)(i ^ 0x5A);
    disarm();
    if (mfs_format_bd(&bd, BLOCKS, 1024)) return -MFS_EIO;
    if (mfs_mount_bd(&bd, BLOCKS)) return -MFS_EIO;
    fd = mfs_open("/old", MFS_O_CREAT | MFS_O_EXCL | MFS_O_RDWR);
    if (fd < 0) return fd;
    if (mfs_write(fd, data, sizeof(data)) != (int)sizeof(data)) return -MFS_EIO;
    if (mfs_close(fd) || mfs_sync()) return -MFS_EIO;
    return 0;
}

static int validate_one_name(void)
{
    unsigned char got[128], expect[128];
    int ofd, nfd, r, i;
    for (i = 0; i < 128; i++) expect[i] = (unsigned char)(i ^ 0x5A);
    disarm();
    r = mfs_mount_bd(&bd, BLOCKS);
    if (r) { printf("remount r=%d\n", r); return 1; }
    ofd = mfs_open("/old", MFS_O_RDONLY);
    nfd = mfs_open("/new", MFS_O_RDONLY);
    if ((ofd >= 0) == (nfd >= 0)) {
        printf("name state old=%d new=%d\n", ofd, nfd); return 1;
    }
    if (ofd >= 0) {
        r = mfs_read(ofd, got, sizeof(got));
        if (r != 128 || memcmp(got, expect, sizeof(got))) return 1;
        if (mfs_close(ofd)) return 1;
    } else {
        r = mfs_read(nfd, got, sizeof(got));
        if (r != 128 || memcmp(got, expect, sizeof(got))) return 1;
        if (mfs_close(nfd)) return 1;
    }
    if (mfs_fsck()) { printf("fsck rejected recovered tree\n"); return 1; }
    return 0;
}

static int one_case(unsigned int n, unsigned int tear)
{
    int r;
    if (prepare()) return 1;
    arm(n, tear);
    r = mfs_rename("/old", "/new");
    if (!r) r = mfs_sync();
    (void)r; /* 写错误后服务降级是预期行为，随后直接用镜像重挂载。 */
    return validate_one_name();
}

static int io_degrades_test(void)
{
    unsigned char b = 1;
    int fd;
    CHECK(prepare() == 0);
    arm(1, 0);
    CHECK(mfs_rename("/old", "/new") == 0);
    CHECK(mfs_sync() == -MFS_EIO);
    CHECK(G.degraded_ro == 1);
    fd = mfs_open("/another", MFS_O_CREAT | MFS_O_RDWR);
    CHECK(fd == -MFS_EROFS);
    disarm();
    CHECK(mfs_mount_bd(&bd, BLOCKS) == 0);
    fd = mfs_open("/old", MFS_O_RDWR);
    CHECK(fd >= 0);
    CHECK(mfs_write(fd, &b, 1) == 1);
    CHECK(mfs_close(fd) == 0);
    printf("Test 4 write-error/EROFS path PASS\n");
    return 0;
}

int main(void)
{
    unsigned int tear, n;
    d.data = (unsigned char*)calloc(BLOCKS, MFS_BLOCK_SIZE);
    if (!d.data) return 2;
    bd.read = rd; bd.write = wr; bd.flush = fl; bd.ctx = &d;
    for (tear = 0; tear <= 2048; tear = tear ? tear * 4u : 512u) {
        for (n = 1; n <= 20; n++) {
            if (one_case(n, tear)) {
                printf("power case failed: write=%u tear=%u\n", n, tear);
                return 1;
            }
        }
    }
    printf("Test 5/9 PASS: 60 cut/torn-write rename cases\n");
    if (io_degrades_test()) return 1;
    printf("POWER TESTS PASS\n");
    free(d.data);
    return 0;
}