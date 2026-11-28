/* mfs/mfs_mkmfs.c - 初始 MFS 镜像生成；同一核心供 CLI 与内存盘测试使用。 */
#include "mfs_int.h"

static int format_write(struct mfs_blockdev* bd, unsigned int blk, const void* buf)
{
    return bd->write(bd->ctx, blk, buf) ? -MFS_EIO : 0;
}

/* 初始部分段布局（段 0）：
 * 块1 摘要；块2 主树根(逻辑1)；块3 DAT叶；块4 DAT顶；块5 检查点。 */
int mfs_format_bd(struct mfs_blockdev* bd, unsigned int total_blocks,
                  unsigned int inline_max)
{
    unsigned char zero[MFS_BLOCK_SIZE];
    unsigned char root[MFS_BLOCK_SIZE], dat_leaf[MFS_BLOCK_SIZE];
    unsigned char dat_top[MFS_BLOCK_SIZE], payload[4 * MFS_BLOCK_SIZE];
    unsigned char blk[MFS_BLOCK_SIZE];
    struct mfs_inode inode;
    struct mfs_key key;
    struct mfs_checkpoint cp;
    struct mfs_seg_summary sum;
    struct mfs_super sb;
    unsigned int seg_count, i;
    int r;
    if (!bd || !bd->write || !bd->flush || total_blocks < MFS_SEG_BLOCKS + 2u ||
        !inline_max || inline_max > 2048u) return -MFS_EINVAL;
    seg_count = (total_blocks - 2u) / MFS_SEG_BLOCKS;
    if (!seg_count) return -MFS_EINVAL;
    memset(zero, 0, sizeof(zero));
    for (i = 0; i < total_blocks; i++) {
        r = format_write(bd, i, zero);
        if (r) return r;
    }

    mfs_leaf_init(root);
    memset(&inode, 0, sizeof(inode));
    inode.ino = MFS_ROOT_INO; inode.mode = MFS_S_IFDIR | 0755u;
    key.ino = MFS_ROOT_INO; key.type = MFS_T_STAT; key.offset = 0;
    r = mfs_leaf_insert(root, &key, &inode, sizeof(inode));
    if (r) return r;

    memset(dat_leaf, 0, sizeof(dat_leaf));
    ((unsigned int*)dat_leaf)[2] = 2; /* logical 1 -> entry[1] -> physical 2 */
    ((unsigned int*)dat_leaf)[0] = mfs_crc32(dat_leaf, MFS_BLOCK_SIZE);
    memset(dat_top, 0, sizeof(dat_top));
    ((unsigned int*)dat_top)[1] = 3;  /* DAT leaf 0 -> physical 3 */
    ((unsigned int*)dat_top)[0] = mfs_crc32(dat_top, MFS_BLOCK_SIZE);

    memset(blk, 0, sizeof(blk));
    memset(&cp, 0, sizeof(cp));
    cp.cno = 0; cp.seq = 0; cp.tree_root = 1; cp.dat_root = 4;
    cp.next_ino = 2; cp.blocks_used = 6;
    cp.crc32 = mfs_crc32(&cp, sizeof(cp));
    memcpy(blk, &cp, sizeof(cp));

    memcpy(payload, root, MFS_BLOCK_SIZE);
    memcpy(payload + MFS_BLOCK_SIZE, dat_leaf, MFS_BLOCK_SIZE);
    memcpy(payload + 2 * MFS_BLOCK_SIZE, dat_top, MFS_BLOCK_SIZE);
    memcpy(payload + 3 * MFS_BLOCK_SIZE, blk, MFS_BLOCK_SIZE);

    memset(blk, 0, sizeof(blk));
    memset(&sum, 0, sizeof(sum));
    sum.magic = MFS_SUM_MAGIC; sum.seq = 0; sum.nblocks = 4;
    sum.data_crc = mfs_crc32(payload, sizeof(payload));
    sum.next_seg = 0; sum.ckpt_block = 5;
    sum.sum_crc = mfs_crc32(&sum, sizeof(sum));
    memcpy(blk, &sum, sizeof(sum));
    r = format_write(bd, 1, blk);
    if (r) return r;
    for (i = 0; i < 4; i++) {
        r = format_write(bd, 2 + i, payload + i * MFS_BLOCK_SIZE);
        if (r) return r;
    }

    memset(blk, 0, sizeof(blk));
    memset(&sb, 0, sizeof(sb));
    sb.magic = MFS_SB_MAGIC; sb.version = MFS_VERSION;
    sb.block_size = MFS_BLOCK_SIZE; sb.total_blocks = total_blocks;
    sb.seg_blocks = MFS_SEG_BLOCKS; sb.seg_count = seg_count; sb.seg_start = 1;
    sb.inline_max = inline_max; sb.last_ckpt = 5; sb.last_seq = 0;
    sb.head_seg = 0; sb.head_off = 5; sb.state = MFS_STATE_CLEAN; sb.sb_seq = 1;
    sb.crc32 = mfs_crc32(&sb, sizeof(sb));
    memcpy(blk, &sb, sizeof(sb));
    r = format_write(bd, 0, blk);
    if (r) return r;
    if (bd->flush(bd->ctx)) return -MFS_EIO;
    r = format_write(bd, total_blocks - 1u, blk);
    if (r) return r;
    return bd->flush(bd->ctx) ? -MFS_EIO : 0;
}

#ifdef MFS_MKMFS_MAIN
#include <stdio.h>
#include <errno.h>

struct file_dev { FILE* fp; unsigned int blocks; };
static int file_read(void* ctx, unsigned int blk, void* buf)
{
    struct file_dev* d = (struct file_dev*)ctx;
    if (blk >= d->blocks || fseek(d->fp, (long)blk * MFS_BLOCK_SIZE, SEEK_SET))
        return -1;
    return fread(buf, 1, MFS_BLOCK_SIZE, d->fp) == MFS_BLOCK_SIZE ? 0 : -1;
}
static int file_write(void* ctx, unsigned int blk, const void* buf)
{
    struct file_dev* d = (struct file_dev*)ctx;
    if (blk >= d->blocks || fseek(d->fp, (long)blk * MFS_BLOCK_SIZE, SEEK_SET))
        return -1;
    return fwrite(buf, 1, MFS_BLOCK_SIZE, d->fp) == MFS_BLOCK_SIZE ? 0 : -1;
}
static int file_flush(void* ctx)
{
    struct file_dev* d = (struct file_dev*)ctx;
    return fflush(d->fp) ? -1 : 0;
}
int main(int argc, char** argv)
{
    struct file_dev dev;
    struct mfs_blockdev bd;
    unsigned long blocks, inline_max = 1024;
    char* end;
    int r;
    if (argc < 3 || argc > 4) {
        fprintf(stderr, "usage: mkmfs IMAGE TOTAL_BLOCKS [INLINE_MAX]\n");
        return 2;
    }
    blocks = strtoul(argv[2], &end, 10);
    if (*end || blocks > 0x7FFFFFFFUL) return 2;
    if (argc == 4) {
        inline_max = strtoul(argv[3], &end, 10);
        if (*end) return 2;
    }
    dev.fp = fopen(argv[1], "w+b");
    if (!dev.fp) { perror("fopen"); return 1; }
    dev.blocks = (unsigned int)blocks;
    bd.read = file_read; bd.write = file_write; bd.flush = file_flush; bd.ctx = &dev;
    r = mfs_format_bd(&bd, (unsigned int)blocks, (unsigned int)inline_max);
    if (fclose(dev.fp) && !r) r = -MFS_EIO;
    if (r) { fprintf(stderr, "mkmfs: %d\n", r); return 1; }
    printf("mkmfs: %lu blocks, inline_max=%lu\n", blocks, inline_max);
    return 0;
}
#endif