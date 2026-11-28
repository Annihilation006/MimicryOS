/* test_log.c - 内存盘端到端：挂载、提交、前滚、快照与超级块。 */
#include "mfs_int.h"
#include <stdio.h>

#define DISK_BLOCKS 2048u
#define CHECK(x) do { if (!(x)) { \
    printf("FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)

struct memdisk {
    unsigned int blocks, writes, flushes;
    unsigned char* data;
};
static struct memdisk md;
static struct mfs_blockdev bd;

static int md_read(void* ctx, unsigned int blk, void* buf)
{
    struct memdisk* d = (struct memdisk*)ctx;
    if (blk >= d->blocks) return -1;
    memcpy(buf, d->data + blk * MFS_BLOCK_SIZE, MFS_BLOCK_SIZE);
    return 0;
}
static int md_write(void* ctx, unsigned int blk, const void* buf)
{
    struct memdisk* d = (struct memdisk*)ctx;
    if (blk >= d->blocks) return -1;
    memcpy(d->data + blk * MFS_BLOCK_SIZE, buf, MFS_BLOCK_SIZE);
    d->writes++;
    return 0;
}
static int md_flush(void* ctx)
{
    ((struct memdisk*)ctx)->flushes++;
    return 0;
}

static int read_all(const char* path, void* buf, unsigned int len)
{
    int fd = mfs_open(path, MFS_O_RDONLY), r;
    if (fd < 0) return fd;
    r = mfs_read(fd, buf, len);
    if (mfs_close(fd) && r >= 0) return -MFS_EIO;
    return r;
}

static int remount_crash(void)
{
    /* 不 umount，保留超级块 MOUNTED；mount 必须从头指针前滚。 */
    return mfs_mount_bd(&bd, DISK_BLOCKS);
}

static int basic_snapshot_test(void)
{
    unsigned char data[1500], changed[1500], got[1500];
    unsigned int id = 0, ids[4], count = 0, flushes;
    int fd, sfd, i;
    for (i = 0; i < 1500; i++) {
        data[i] = (unsigned char)(i * 13u + 7u);
        changed[i] = (unsigned char)(i * 29u + 3u);
    }
    CHECK(mfs_format_bd(&bd, DISK_BLOCKS, 1024) == 0);
    {
        int mr = mfs_mount_bd(&bd, DISK_BLOCKS);
        if (mr) printf("initial mount r=%d sb magic=%x total=%u ckpt=%u degraded=%d root=%u dat1=%u datroot=%u\n", mr,
                       ((struct mfs_super*)md.data)->magic,
                       ((struct mfs_super*)md.data)->total_blocks,
                       ((struct mfs_super*)md.data)->last_ckpt,
                       G.degraded_ro, G.tree_root, G.dat ? G.dat[1] : 0,
                       G.dat_root_phys);
        if (mr) printf("writes=%u flushes=%u state=%u snaps=%u seg0=%u\n",
                       md.writes, md.flushes, G.sb.state, G.snap_count,
                       G.seg_used ? G.seg_used[0] : 999);
        if (mr) {
            unsigned char nb[MFS_BLOCK_SIZE];
            printf("read logical root=%d mark=%d\n", mfs_read_logical(1, nb),
                   mfs_tree_mark(G.tree_root, G.lmark));
        }
        CHECK(mr == 0);
    }
    CHECK(mfs_mkdir("/dir") == 0);
    fd = mfs_open("/dir/file", MFS_O_CREAT | MFS_O_EXCL | MFS_O_RDWR);
    CHECK(fd >= 0);
    CHECK(mfs_write(fd, data, sizeof(data)) == (int)sizeof(data));
    flushes = md.flushes;
    CHECK(mfs_sync() == 0);
    CHECK(md.flushes >= flushes + 2u);
    CHECK(mfs_close(fd) == 0);
    CHECK(mfs_create_snapshot(&id) == 0 && id != 0);
    CHECK(mfs_list_snapshots(ids, 4, &count) == 0 && count == 1 && ids[0] == id);

    CHECK(remount_crash() == 0); /* 前滚应找回文件与快照表。 */
    memset(got, 0, sizeof(got));
    CHECK(read_all("/dir/file", got, sizeof(got)) == (int)sizeof(got));
    CHECK(!memcmp(got, data, sizeof(data)));
    CHECK(mfs_list_snapshots(ids, 4, &count) == 0 && count == 1 && ids[0] == id);
    CHECK(mfs_unlink("/dir/file") == 0);
    fd = mfs_open("/dir/file", MFS_O_RDONLY);
    CHECK(fd == -MFS_ENOENT);
    CHECK(mfs_restore_snapshot(id) == 0);
    memset(got, 0, sizeof(got));
    CHECK(read_all("/dir/file", got, sizeof(got)) == (int)sizeof(got));
    CHECK(!memcmp(got, data, sizeof(data)));
    CHECK(mfs_list_snapshots(ids, 4, &count) == 0 && count == 1); /* restore 不删快照 */

    sfd = mfs_open_snapshot(id, "/dir/file");
    CHECK(sfd >= 0);
    memset(got, 0, sizeof(got));
    CHECK(mfs_read(sfd, got, sizeof(got)) == (int)sizeof(got));
    CHECK(!memcmp(got, data, sizeof(data)));
    CHECK(mfs_write(sfd, changed, sizeof(changed)) == -MFS_EROFS);
    CHECK(mfs_delete_snapshot(id) == -MFS_EBUSY);
    CHECK(mfs_close(sfd) == 0);
    CHECK(mfs_restore_snapshot(id) == 0); /* 再次 restore 合法。 */
    CHECK(mfs_delete_snapshot(id) == 0);
    CHECK(mfs_list_snapshots(ids, 4, &count) == 0 && count == 0);
    CHECK(mfs_sync() == 0);
    CHECK(remount_crash() == 0);
    memset(got, 0, sizeof(got));
    CHECK(read_all("/dir/file", got, sizeof(got)) == (int)sizeof(got));
    CHECK(!memcmp(got, data, sizeof(data)));
    CHECK(mfs_umount() == 0);
    CHECK(mfs_mount_bd(&bd, DISK_BLOCKS) == 0);
    CHECK(mfs_fsck() == 0);
    CHECK(mfs_umount() == 0);
    printf("Test 2 PASS + mount/commit/rollforward/remount PASS\n");
    return 0;
}

static int superblock_error_test(void)
{
    struct mfs_super sb;
    unsigned char* a = md.data;
    unsigned char* b = md.data + (DISK_BLOCKS - 1u) * MFS_BLOCK_SIZE;
    unsigned int saved_a = *(unsigned int*)a;
    CHECK(mfs_mount_bd(&bd, DISK_BLOCKS - 1u) == -MFS_EINVAL);
    *(unsigned int*)a = 0; /* 破坏 A，B 仍可挂载并修复 A。 */
    CHECK(mfs_mount_bd(&bd, DISK_BLOCKS) == 0);
    CHECK(mfs_umount() == 0);
    (void)saved_a;
    memset(a, 0, sizeof(struct mfs_super));
    memset(b, 0, sizeof(struct mfs_super));
    CHECK(mfs_mount_bd(&bd, DISK_BLOCKS) == -MFS_EUCLEAN);

    CHECK(mfs_format_bd(&bd, DISK_BLOCKS, 1024) == 0);
    memcpy(&sb, a, sizeof(sb)); sb.inline_max = 0; sb.crc32 = 0;
    sb.crc32 = mfs_crc32(&sb, sizeof(sb));
    memcpy(a, &sb, sizeof(sb)); memcpy(b, &sb, sizeof(sb));
    CHECK(mfs_mount_bd(&bd, DISK_BLOCKS) == -MFS_EUCLEAN);
    printf("Test 6 superblock cases PASS\n");
    return 0;
}

int main(void)
{
    md.blocks = DISK_BLOCKS;
    md.data = (unsigned char*)calloc(DISK_BLOCKS, MFS_BLOCK_SIZE);
    if (!md.data) return 2;
    bd.read = md_read; bd.write = md_write; bd.flush = md_flush; bd.ctx = &md;
    if (basic_snapshot_test() || superblock_error_test()) return 1;
    printf("LOG TESTS PASS\n");
    free(md.data);
    return 0;
}