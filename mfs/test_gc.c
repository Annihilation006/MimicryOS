/* test_gc.c - Test 8：快照存活引用、GC 搬运与删除快照后的空间回收。 */
#include "mfs_int.h"
#include <stdio.h>

#define BLOCKS 4096u
#define CHECK(x) do { if (!(x)) { \
    printf("FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)
static unsigned char* image;
static struct mfs_blockdev bd;
static int rd(void* c, unsigned int b, void* p)
{ (void)c; if (b >= BLOCKS) return -1; memcpy(p, image + b * 4096u, 4096u); return 0; }
static int wr(void* c, unsigned int b, const void* p)
{ (void)c; if (b >= BLOCKS) return -1; memcpy(image + b * 4096u, p, 4096u); return 0; }
static int fl(void* c) { (void)c; return 0; }

static int verify_snapshot(unsigned int id, const unsigned char* expect)
{
    unsigned char got[1024];
    int fd = mfs_open_snapshot(id, "/keep"), r;
    if (fd < 0) return fd;
    r = mfs_read(fd, got, sizeof(got));
    if (r != 1024 || memcmp(got, expect, sizeof(got))) return -MFS_EUCLEAN;
    return mfs_close(fd);
}

int main(void)
{
    unsigned char data[2048], got[1024], snapshot_data[1024];
    unsigned int id, i, j, before, after, stable = 0;
    int fd, r;
    image = (unsigned char*)calloc(BLOCKS, MFS_BLOCK_SIZE);
    if (!image) return 2;
    bd.read = rd; bd.write = wr; bd.flush = fl; bd.ctx = 0;
    CHECK(mfs_format_bd(&bd, BLOCKS, 1024) == 0);
    CHECK(mfs_mount_bd(&bd, BLOCKS) == 0);
    fd = mfs_open("/keep", MFS_O_CREAT | MFS_O_EXCL | MFS_O_RDWR);
    CHECK(fd >= 0);
    for (i = 0; i < sizeof(data); i++) data[i] = (unsigned char)(i * 19u + 1u);
    CHECK(mfs_write(fd, data, 1024) == 1024);
    memcpy(snapshot_data, data, sizeof(snapshot_data));
    CHECK(mfs_close(fd) == 0);
    CHECK(mfs_sync() == 0);
    CHECK(mfs_create_snapshot(&id) == 0);
    CHECK(mfs_unlink("/keep") == 0);
    CHECK(mfs_sync() == 0);

    for (i = 0; i < 240; i++) {
        fd = mfs_open("/junk", MFS_O_CREAT | MFS_O_EXCL | MFS_O_RDWR);
        if (fd == -MFS_ENOSPC) { CHECK(mfs_gc() == 0); i--; continue; }
        CHECK(fd >= 0);
        for (j = 0; j < sizeof(data); j++) data[j] ^= (unsigned char)i;
        r = mfs_write(fd, data, sizeof(data));
        if (r == -MFS_ENOSPC) {
            CHECK(mfs_close(fd) == 0); CHECK(mfs_gc() == 0); i--; continue;
        }
        CHECK(r == (int)sizeof(data));
        CHECK(mfs_close(fd) == 0);
        CHECK(mfs_sync() == 0);
        CHECK(mfs_unlink("/junk") == 0);
        if ((i % 4u) == 0) CHECK(mfs_gc() == 0);
        if ((i % 40u) == 0) CHECK(verify_snapshot(id, snapshot_data) == 0);
    }
    CHECK(verify_snapshot(id, snapshot_data) == 0);
    CHECK(mfs_restore_snapshot(id) == 0);
    fd = mfs_open("/keep", MFS_O_RDONLY);
    CHECK(fd >= 0);
    memset(got, 0, sizeof(got));
    CHECK(mfs_read(fd, got, sizeof(got)) == 1024);
    CHECK(!memcmp(got, snapshot_data, sizeof(got)));
    CHECK(mfs_close(fd) == 0);
    before = mfs_count_free_segs();
    CHECK(mfs_delete_snapshot(id) == 0);
    for (i = 0; i < 128 && stable < 3; i++) {
        unsigned int old = mfs_count_free_segs();
        CHECK(mfs_gc() == 0);
        if (mfs_count_free_segs() == old) stable++; else stable = 0;
    }
    after = mfs_count_free_segs();
    printf("Test 8 free segments before delete=%u after GC=%u\n", before, after);
    CHECK(after >= before);
    CHECK(mfs_mount_bd(&bd, BLOCKS) == 0); /* 异常重挂载验证 GC 后 DAT/快照表。 */
    fd = mfs_open("/keep", MFS_O_RDONLY); CHECK(fd >= 0); CHECK(mfs_close(fd) == 0);
    CHECK(mfs_umount() == 0);
    printf("Test 8 PASS: snapshot blocks survive GC; space reusable after delete\n");
    free(image);
    return 0;
}