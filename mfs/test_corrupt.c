/* test_corrupt.c - Test 7：CRC/叶子边界损坏与运行期只读降级。 */
#include "mfs_int.h"
#include <stdio.h>
#define BLOCKS 514u
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)
static unsigned char image[BLOCKS * MFS_BLOCK_SIZE];
static struct mfs_blockdev bd;
static int fail_read_once;
static int rd(void* c, unsigned int b, void* p)
{
    (void)c;
    if (fail_read_once) { fail_read_once = 0; return -1; }
    if (b >= BLOCKS) return -1;
    memcpy(p, image + b * MFS_BLOCK_SIZE, MFS_BLOCK_SIZE); return 0;
}
static int wr(void* c, unsigned int b, const void* p)
{ (void)c; if (b >= BLOCKS) return -1; memcpy(image + b * MFS_BLOCK_SIZE, p, MFS_BLOCK_SIZE); return 0; }
static int fl(void* c) { (void)c; return 0; }

static int prepare(void)
{
    unsigned char data[64];
    int fd;
    memset(data, 0x3C, sizeof(data));
    fail_read_once = 0;
    if (mfs_format_bd(&bd, BLOCKS, 1024)) return -MFS_EIO;
    if (mfs_mount_bd(&bd, BLOCKS)) return -MFS_EIO;
    fd = mfs_open("/f", MFS_O_CREAT | MFS_O_EXCL | MFS_O_RDWR);
    if (fd < 0) return fd;
    if (mfs_write(fd, data, sizeof(data)) != 64 || mfs_sync()) return -MFS_EIO;
    return fd; /* 保持 fd 打开，用于损坏后的读/写请求。 */
}
static void cold(void) { memset(G.cache_keys, 0, sizeof(G.cache_keys)); }

static int crc_case(void)
{
    unsigned char b = 9;
    unsigned int phys;
    int fd = prepare(), r;
    CHECK(fd >= 0);
    phys = G.dat[G.tree_root];
    image[phys * MFS_BLOCK_SIZE + 23] ^= 1u;
    cold();
    r = mfs_read(fd, &b, 1);
    CHECK(r == -MFS_EUCLEAN);
    CHECK(G.degraded_ro == 1);
    CHECK(mfs_write(fd, &b, 1) == -MFS_EROFS);
    CHECK(mfs_close(fd) == 0);
    /* 若此处重挂载，data_crc 也可合法地将受损部分段整体回滚。 */
    printf("Test 7 CRC corruption PASS\n");
    return 0;
}

static int layout_case(void)
{
    unsigned char b = 9;
    unsigned int phys;
    struct mfs_node_hdr* h;
    struct mfs_item_hdr* items;
    int fd = prepare(), r;
    CHECK(fd >= 0);
    phys = G.dat[G.tree_root];
    h = (struct mfs_node_hdr*)(image + phys * MFS_BLOCK_SIZE);
    CHECK(h->magic == MFS_NODE_MAGIC && h->level == 0 && h->nitems);
    items = (struct mfs_item_hdr*)(image + phys * MFS_BLOCK_SIZE + 16);
    items[0].body_off = 1; /* 越界，但重新计算 CRC，专门测试布局校验。 */
    h->crc32 = 0; h->crc32 = mfs_crc32(h, MFS_BLOCK_SIZE);
    cold();
    r = mfs_read(fd, &b, 1);
    CHECK(r == -MFS_EUCLEAN);
    CHECK(G.degraded_ro == 1);
    CHECK(mfs_write(fd, &b, 1) == -MFS_EROFS);
    CHECK(mfs_close(fd) == 0);
    printf("Test 7 leaf body_off/body_len bounds PASS\n");
    return 0;
}

static int read_io_case(void)
{
    unsigned char b = 0;
    int fd = prepare();
    CHECK(fd >= 0);
    cold(); fail_read_once = 1;
    CHECK(mfs_read(fd, &b, 1) == -MFS_EIO);
    CHECK(G.degraded_ro == 0);
    CHECK(mfs_write(fd, &b, 1) == 1);
    CHECK(mfs_close(fd) == 0);
    CHECK(mfs_umount() == 0);
    printf("read-only device error does not degrade PASS\n");
    return 0;
}

int main(void)
{
    bd.read = rd; bd.write = wr; bd.flush = fl; bd.ctx = 0;
    if (crc_case() || layout_case() || read_io_case()) return 1;
    printf("CORRUPTION TESTS PASS\n");
    return 0;
}