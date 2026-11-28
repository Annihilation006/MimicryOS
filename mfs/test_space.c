/* test_space.c - Test 1：1000 个小文件的空间效率与冷缓存路径读取。 */
#include "mfs_int.h"
#include <stdio.h>

#define BLOCKS 32768u
#define NFILES 1000u
#define CHECK(x) do { if (!(x)) { \
    printf("FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)

static unsigned char* image;
static struct mfs_blockdev bd;
static int rd(void* ctx, unsigned int blk, void* buf)
{
    (void)ctx;
    if (blk >= BLOCKS) return -1;
    memcpy(buf, image + blk * MFS_BLOCK_SIZE, MFS_BLOCK_SIZE); return 0;
}
static int wr(void* ctx, unsigned int blk, const void* buf)
{
    (void)ctx;
    if (blk >= BLOCKS) return -1;
    memcpy(image + blk * MFS_BLOCK_SIZE, buf, MFS_BLOCK_SIZE); return 0;
}
static int fl(void* ctx) { (void)ctx; return 0; }

int main(void)
{
    unsigned char data[1024], got[1024];
    char path[64];
    unsigned int i, j, rounds, stable = 0, previous = 0, live = 0, height;
    int fd, r;
    image = (unsigned char*)calloc(BLOCKS, MFS_BLOCK_SIZE);
    if (!image) return 2;
    bd.read = rd; bd.write = wr; bd.flush = fl; bd.ctx = 0;
    CHECK(mfs_format_bd(&bd, BLOCKS, 1024) == 0);
    CHECK(mfs_mount_bd(&bd, BLOCKS) == 0);
    {
        struct mfs_stat st;
        unsigned int ci;
        int sr = mfs_stat("/", &st);
        struct mfs_inode ri;
        struct mfs_key rk;
        unsigned int rl = sizeof(ri);
        int rr;
        rk.ino = 1; rk.type = MFS_T_STAT; rk.offset = 0;
        memset(&ri, 0, sizeof(ri));
        rr = mfs_tree_get(G.tree_root, &rk, &ri, &rl);
        printf("root stat=%d tree_get=%d len=%u ino=%u mode=%x flags=%x cache_next=%u\n",
               sr, rr, rl, ri.ino, ri.mode, ri.flags, G.cache_next);
        for (ci = 0; ci < MFS_BLK_CACHE; ci++) if (G.cache_keys[ci])
            printf("cache[%u] l=%u leaf_check=%d\n", ci, G.cache_keys[ci],
                   mfs_leaf_check(G.block_cache + ci * MFS_BLOCK_SIZE));
    }
    r = mfs_mkdir("/many");
    if (r) printf("mkdir r=%d degraded=%d root=%u\n", r, G.degraded_ro, G.tree_root);
    CHECK(r == 0);
    for (i = 0; i < NFILES; i++) {
        for (j = 0; j < sizeof(data); j++)
            data[j] = (unsigned char)(i * 17u + j * 31u);
        snprintf(path, sizeof(path), "/many/f%04u", i);
        fd = mfs_open(path, MFS_O_CREAT | MFS_O_EXCL | MFS_O_RDWR);
        if (fd < 0) { printf("create %u failed %d\n", i, fd); return 1; }
        if (mfs_write(fd, data, sizeof(data)) != (int)sizeof(data)) {
            printf("write %u failed\n", i); return 1;
        }
        CHECK(mfs_close(fd) == 0);
    }
    CHECK(mfs_sync() == 0);
    previous = mfs_count_free_segs();
    for (rounds = 0; rounds < 512 && stable < 3; rounds++) {
        unsigned int now;
        CHECK(mfs_gc() == 0);
        now = mfs_count_free_segs();
        if (now == previous) stable++; else { stable = 0; previous = now; }
    }
    printf("GC rounds=%u free_segments=%u\n", rounds, mfs_count_free_segs());
    mfs_rebuild_seg_used();
    CHECK(!G.degraded_ro);
    for (i = 0; i < G.sb.seg_count * G.sb.seg_blocks; i++)
        if (G.pmark[G.sb.seg_start + i]) live++;
    printf("Test 1a live physical blocks=%u\n", live);
    CHECK(live <= 500u);
    CHECK(mfs_umount() == 0);
    CHECK(mfs_mount_bd(&bd, BLOCKS) == 0);
    height = (unsigned int)mfs_tree_height(G.tree_root);
    mfs_stat_reset_read_blocks();
    fd = mfs_open("/many/f0500", MFS_O_RDONLY);
    CHECK(fd >= 0);
    r = mfs_read(fd, got, sizeof(got));
    CHECK(r == (int)sizeof(got));
    for (j = 0; j < sizeof(got); j++) {
        unsigned char want = (unsigned char)(500u * 17u + j * 31u);
        CHECK(got[j] == want);
    }
    CHECK(mfs_close(fd) == 0);
    printf("Test 1b height=%u cold reads=%llu limit=%u\n", height,
           mfs_stat_read_blocks, 2u * height + 4u);
    CHECK(mfs_stat_read_blocks <= 2u * height + 4u);
    CHECK(mfs_umount() == 0);
    printf("SPACE TESTS PASS\n");
    free(image);
    return 0;
}