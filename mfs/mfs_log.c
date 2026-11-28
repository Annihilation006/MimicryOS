/* mfs/mfs_log.c - 超级块、检查点、提交、前滚、快照与空间回收。 */
#include "mfs_int.h"

static int phys_valid(unsigned int phys)
{
    return phys >= G.sb.seg_start &&
           phys < G.sb.seg_start + G.sb.seg_count * G.sb.seg_blocks;
}

static int super_check(const struct mfs_super* sb, unsigned int blocks,
                       int* size_mismatch)
{
    struct mfs_super copy = *sb;
    unsigned int saved = copy.crc32;
    copy.crc32 = 0;
    if (mfs_crc32(&copy, sizeof(copy)) != saved ||
        sb->magic != MFS_SB_MAGIC || sb->version != MFS_VERSION ||
        sb->block_size != MFS_BLOCK_SIZE || sb->seg_start != 1 ||
        !sb->seg_blocks || !sb->inline_max || sb->inline_max > 2048)
        return 0;
    if (sb->total_blocks != blocks ||
        sb->seg_count != (blocks - 2u) / sb->seg_blocks) {
        if (size_mismatch) *size_mismatch = 1;
        return 0;
    }
    if (sb->head_seg >= sb->seg_count || sb->head_off > sb->seg_blocks ||
        (sb->state != MFS_STATE_CLEAN && sb->state != MFS_STATE_MOUNTED))
        return 0;
    return 1;
}

static int read_super(struct mfs_blockdev* bd, unsigned int blk,
                      struct mfs_super* out)
{
    unsigned char buf[MFS_BLOCK_SIZE];
    if (bd->read(bd->ctx, blk, buf)) return -MFS_EIO;
    memcpy(out, buf, sizeof(*out));
    return 0;
}

static void state_release(void)
{
    mfs_dirty_clear();
    free(G.dat); free(G.seg_used); free(G.seg_pending);
    free(G.lmark); free(G.pmark); free(G.block_cache);
    G.dat = 0; G.seg_used = 0; G.seg_pending = 0; G.lmark = 0; G.pmark = 0;
    G.block_cache = 0;
}

int mfs_snapshot_tab_read(unsigned int phys, struct mfs_snap_ent* out,
                          unsigned int* count)
{
    unsigned char blk[MFS_BLOCK_SIZE];
    struct mfs_snap_tab_hdr* h = (struct mfs_snap_tab_hdr*)blk;
    unsigned int saved;
    if (!count) return -MFS_EINVAL;
    *count = 0;
    if (!phys) return 0;
    if (!phys_valid(phys)) return -MFS_EUCLEAN;
    if (mfs_bd_read(phys, blk)) return -MFS_EIO;
    if (h->magic != MFS_SNAP_MAGIC || h->count > MFS_MAX_SNAP) return -MFS_EUCLEAN;
    saved = h->crc32; h->crc32 = 0;
    if (mfs_crc32(blk, MFS_BLOCK_SIZE) != saved) return -MFS_EUCLEAN;
    if (out && h->count)
        memcpy(out, blk + sizeof(struct mfs_snap_tab_hdr),
               h->count * sizeof(struct mfs_snap_ent));
    *count = h->count;
    return 0;
}

static void snapshot_tab_serialize(void* vbuf)
{
    unsigned char* blk = (unsigned char*)vbuf;
    struct mfs_snap_tab_hdr* h = (struct mfs_snap_tab_hdr*)blk;
    memset(blk, 0, MFS_BLOCK_SIZE);
    h->magic = MFS_SNAP_MAGIC; h->count = G.snap_count;
    if (G.snap_count)
        memcpy(blk + sizeof(*h), G.snaps, G.snap_count * sizeof(G.snaps[0]));
    h->crc32 = mfs_crc32(blk, MFS_BLOCK_SIZE);
}

int mfs_snapshot_tab_write(unsigned int* out_phys)
{
    unsigned char blk[MFS_BLOCK_SIZE];
    int r;
    if (!out_phys || !phys_valid(*out_phys)) return -MFS_EINVAL;
    snapshot_tab_serialize(blk);
    r = mfs_bd_write(*out_phys, blk);
    return r ? -MFS_EIO : 0;
}

static int checkpoint_read(unsigned int phys, struct mfs_checkpoint* cp)
{
    unsigned char blk[MFS_BLOCK_SIZE];
    struct mfs_checkpoint copy;
    unsigned int saved;
    if (!phys_valid(phys)) return -MFS_EUCLEAN;
    if (mfs_bd_read(phys, blk)) return -MFS_EIO;
    memcpy(&copy, blk, sizeof(copy));
    saved = copy.crc32; copy.crc32 = 0;
    if (mfs_crc32(&copy, sizeof(copy)) != saved || copy.flags ||
        !copy.tree_root || copy.tree_root >= MFS_MAX_LOGICAL ||
        !phys_valid(copy.dat_root) || copy.next_ino < 2 ||
        (copy.snap_tab && !phys_valid(copy.snap_tab))) return -MFS_EUCLEAN;
    *cp = copy;
    return 0;
}

static int checkpoint_adopt(unsigned int phys, const struct mfs_checkpoint* cp)
{
    int r = mfs_dat_load_from(cp->dat_root);
    if (r) return r;
    G.tree_root = cp->tree_root;
    G.cno = cp->cno; G.last_seq = cp->seq; G.next_ino = cp->next_ino;
    G.snap_tab_phys = cp->snap_tab;
    r = mfs_snapshot_tab_read(cp->snap_tab, G.snaps, &G.snap_count);
    if (r) return r;
    G.snap_dirty = 0;
    G.sb.last_ckpt = phys; G.sb.last_seq = cp->seq;
    return 0;
}

int mfs_rollforward(void)
{
    unsigned int seg = G.sb.head_seg, off = G.sb.head_off;
    unsigned int limit = G.sb.seg_count * G.sb.seg_blocks;
    unsigned int steps;
    for (steps = 0; steps < limit; steps++) {
        unsigned int phys = G.sb.seg_start + seg * G.sb.seg_blocks + off;
        unsigned char blk[MFS_BLOCK_SIZE];
        struct mfs_seg_summary sum, sc;
        struct mfs_checkpoint cp;
        unsigned char* payload;
        unsigned int ckpt_phys, next_seg, next_off, i;
        int r;
        if (seg >= G.sb.seg_count || off >= G.sb.seg_blocks) break;
        if (mfs_bd_read(phys, blk)) break;
        memcpy(&sum, blk, sizeof(sum));
        sc = sum; sc.sum_crc = 0;
        if (sum.magic != MFS_SUM_MAGIC || !sum.nblocks || sum.flags ||
            sum.seq != G.last_seq + 1u ||
            mfs_crc32(&sc, sizeof(sc)) != sum.sum_crc ||
            off + 1u + sum.nblocks > G.sb.seg_blocks ||
            sum.next_seg >= G.sb.seg_count) break;
        ckpt_phys = phys + sum.nblocks;
        r = checkpoint_read(ckpt_phys, &cp);
        if (r || cp.cno != G.cno + 1u || cp.seq != sum.seq ||
            sum.ckpt_block != ckpt_phys) break;
        payload = (unsigned char*)malloc(sum.nblocks * MFS_BLOCK_SIZE);
        if (!payload) return -MFS_ENOMEM;
        for (i = 0; i < sum.nblocks; i++) {
            if (mfs_bd_read(phys + 1u + i, payload + i * MFS_BLOCK_SIZE)) {
                free(payload); break;
            }
        }
        if (i != sum.nblocks) break;
        if (mfs_crc32(payload, sum.nblocks * MFS_BLOCK_SIZE) != sum.data_crc) {
            free(payload); break;
        }
        free(payload);
        r = checkpoint_adopt(ckpt_phys, &cp);
        if (r) return r;
        if (sum.next_seg == seg) {
            next_seg = seg; next_off = off + 1u + sum.nblocks;
        } else { next_seg = sum.next_seg; next_off = 0; }
        seg = next_seg; off = next_off;
    }
    G.cur_seg = seg; G.cur_off = off;
    G.sb.head_seg = seg; G.sb.head_off = off;
    return 0;
}

void mfs_write_super(unsigned int state)
{
    unsigned char blk[MFS_BLOCK_SIZE];
    struct mfs_super sb = G.sb;
    sb.state = state; sb.sb_seq = G.sb.sb_seq + 1u;
    sb.last_seq = G.last_seq; sb.head_seg = G.cur_seg; sb.head_off = G.cur_off;
    sb.crc32 = 0; sb.crc32 = mfs_crc32(&sb, sizeof(sb));
    memset(blk, 0, sizeof(blk)); memcpy(blk, &sb, sizeof(sb));
    G.sb = sb;
    if (G.bd->write(G.bd->ctx, 0, blk) || G.bd->flush(G.bd->ctx) ||
        G.bd->write(G.bd->ctx, G.sb.total_blocks - 1u, blk) ||
        G.bd->flush(G.bd->ctx)) G.degraded_ro = 1;
}

int mfs_do_mount(struct mfs_blockdev* bd, unsigned int total_blocks)
{
    struct mfs_super a, b, chosen;
    struct mfs_checkpoint cp;
    int ar, br, va, vb, mismatch = 0, r;
    if (!bd || !bd->read || !bd->write || !bd->flush ||
        total_blocks < MFS_SEG_BLOCKS + 2u) return -MFS_EINVAL;
    state_release();
    memset(&G, 0, sizeof(G));
    G.bd = bd;
    ar = read_super(bd, 0, &a);
    br = read_super(bd, total_blocks - 1u, &b);
    if (ar && br) return -MFS_EIO;
    va = ar ? 0 : super_check(&a, total_blocks, &mismatch);
    vb = br ? 0 : super_check(&b, total_blocks, &mismatch);
    if (!va && !vb) return mismatch ? -MFS_EINVAL : -MFS_EUCLEAN;
    if (va && vb) {
        if (a.sb_seq == b.sb_seq && memcmp(&a, &b, sizeof(a)) &&
            a.state != b.state) chosen = a.state == MFS_STATE_MOUNTED ? a : b;
        else chosen = (int)(a.sb_seq - b.sb_seq) >= 0 ? a : b;
    } else chosen = va ? a : b;
    if (chosen.features & 0xFFFF0000u) return -MFS_EINVAL;
    G.sb = chosen;
    G.cur_seg = chosen.head_seg; G.cur_off = chosen.head_off;
    G.dat = (unsigned int*)calloc(MFS_MAX_LOGICAL, sizeof(unsigned int));
    G.seg_used = (unsigned char*)calloc(G.sb.seg_count, 1);
    G.seg_pending = (unsigned char*)calloc(G.sb.seg_count, 1);
    G.block_cache = (unsigned char*)malloc(MFS_BLK_CACHE * MFS_BLOCK_SIZE);
    if (!G.dat || !G.seg_used || !G.seg_pending || !G.block_cache)
        return -MFS_ENOMEM;
    r = mfs_marks_alloc();
    if (r) return r;
    /* DAT 逻辑块从 1 开始分配；挂载后越过现有映射继续分配。 */
    G.next_logical = 1;
    r = checkpoint_read(G.sb.last_ckpt, &cp);
    if (!r) r = checkpoint_adopt(G.sb.last_ckpt, &cp);
    if (r) return r;
    if (chosen.state == MFS_STATE_MOUNTED) {
        r = mfs_rollforward();
        if (r) return r;
    }
    {
        unsigned int i;
        for (i = 1; i < MFS_MAX_LOGICAL; i++)
            if (G.dat[i]) G.next_logical = i + 1u;
    }
    r = mfs_rebuild_seg_used();
    if (r) return r;
    G.mounted = 1;
    mfs_write_super(MFS_STATE_MOUNTED);
    return G.degraded_ro ? -MFS_EIO : 0;
}

int mfs_mount_bd(struct mfs_blockdev* bd, unsigned int total_blocks)
{
    return mfs_do_mount(bd, total_blocks);
}

/* ---------------- 提交协议（11.1） ---------------- */
static int uint_cmp(const void* a, const void* b)
{
    unsigned int x = *(const unsigned int*)a, y = *(const unsigned int*)b;
    return x < y ? -1 : x > y ? 1 : 0;
}

static int commit_io_error(unsigned char* payload)
{
    free(payload);
    G.degraded_ro = 1;
    return -MFS_EIO;
}

int mfs_commit(void)
{
    unsigned int nlog = G.dirty_count, ndat = 0, top_need, snap_need;
    unsigned int npay, base, pos = 0, i, cp_phys, next_seg;
    unsigned int* ids;
    unsigned char* payload;
    unsigned char blk[MFS_BLOCK_SIZE];
    struct mfs_checkpoint cp;
    struct mfs_seg_summary sum;
    int r;
    if (!G.mounted) return -MFS_EINVAL;
    if (G.degraded_ro) return -MFS_EROFS;
    for (i = 0; i < MFS_DAT_LEAVES; i++) if (G.leaf_dirty[i]) ndat++;
    top_need = G.dat_top_dirty || !G.dat_root_phys;
    snap_need = G.snap_dirty && G.snap_count;
    if (nlog > MFS_MAX_LOGICAL - ndat - 4u) return -MFS_EFBIG;
    npay = nlog + ndat + top_need + snap_need + 1u; /* 末尾检查点 */
    if (!npay || npay + 1u > G.sb.seg_blocks) return -MFS_EFBIG;
    ids = nlog ? (unsigned int*)malloc(nlog * sizeof(unsigned int)) : 0;
    payload = (unsigned char*)malloc(npay * MFS_BLOCK_SIZE);
    if ((nlog && !ids) || !payload) { free(ids); free(payload); return -MFS_ENOMEM; }
    pos = 0;
    for (i = 0; i < 1024; i++) {
        dirty_ent* d = G.buckets[i];
        while (d) { ids[pos++] = d->l; d = d->next; }
    }
    if (pos != nlog) { free(ids); free(payload); return -MFS_EUCLEAN; }
    if (nlog > 1) qsort(ids, nlog, sizeof(unsigned int), uint_cmp);
    r = mfs_alloc_phys_cont(npay + 1u, &base);
    if (r) { free(ids); free(payload); return r; }
    if (G.sb.seg_blocks - G.cur_off >= 2u) next_seg = G.cur_seg;
    else {
        int s = mfs_find_free_seg();
        next_seg = s >= 0 ? (unsigned int)s : G.cur_seg;
    }

    pos = 0;
    for (i = 0; i < nlog; i++, pos++) {
        unsigned char* d = mfs_dirty_get(ids[i]);
        if (!d) { free(ids); free(payload); return -MFS_EUCLEAN; }
        memcpy(payload + pos * MFS_BLOCK_SIZE, d, MFS_BLOCK_SIZE);
        G.dat[ids[i]] = base + 1u + pos;
    }
    free(ids);
    for (i = 0; i < MFS_DAT_LEAVES; i++) if (G.leaf_dirty[i]) {
        G.leaf_phys[i] = base + 1u + pos;
        mfs_dat_serialize_leaf(i, payload + pos * MFS_BLOCK_SIZE);
        pos++;
    }
    if (top_need) {
        G.dat_root_phys = base + 1u + pos;
        mfs_dat_serialize_top(payload + pos * MFS_BLOCK_SIZE);
        pos++;
    }
    if (snap_need) {
        G.snap_tab_phys = base + 1u + pos;
        snapshot_tab_serialize(payload + pos * MFS_BLOCK_SIZE);
        pos++;
    } else if (G.snap_dirty && !G.snap_count) G.snap_tab_phys = 0;

    memset(&cp, 0, sizeof(cp));
    cp.cno = G.cno + 1u; cp.seq = G.last_seq + 1u;
    cp.tree_root = G.tree_root; cp.dat_root = G.dat_root_phys;
    cp.snap_tab = G.snap_tab_phys; cp.next_ino = G.next_ino;
    cp.blocks_used = G.next_logical;
    cp.crc32 = mfs_crc32(&cp, sizeof(cp));
    memset(payload + pos * MFS_BLOCK_SIZE, 0, MFS_BLOCK_SIZE);
    memcpy(payload + pos * MFS_BLOCK_SIZE, &cp, sizeof(cp));
    cp_phys = base + 1u + pos;
    pos++;
    if (pos != npay) { free(payload); return -MFS_EUCLEAN; }

    /* 1. 负载块（检查点在最后）。 */
    for (i = 0; i < npay; i++)
        if (mfs_bd_write(base + 1u + i, payload + i * MFS_BLOCK_SIZE))
            return commit_io_error(payload);
    /* 2. flush。 */
    if (mfs_bd_flush()) return commit_io_error(payload);
    /* 3. 摘要块。 */
    memset(blk, 0, sizeof(blk)); memset(&sum, 0, sizeof(sum));
    sum.magic = MFS_SUM_MAGIC; sum.seq = cp.seq; sum.nblocks = npay;
    sum.data_crc = mfs_crc32(payload, npay * MFS_BLOCK_SIZE);
    sum.next_seg = next_seg; sum.ckpt_block = cp_phys;
    sum.sum_crc = mfs_crc32(&sum, sizeof(sum));
    memcpy(blk, &sum, sizeof(sum));
    /* 4. 写摘要后再次 flush。 */
    if (mfs_bd_write(base, blk) || mfs_bd_flush()) return commit_io_error(payload);
    free(payload);

    G.cno = cp.cno; G.last_seq = cp.seq; G.commit_count++;
    G.sb.last_ckpt = cp_phys; G.sb.last_seq = cp.seq;
    if (next_seg != G.cur_seg) { G.cur_seg = next_seg; G.cur_off = 0; }
    G.sb.head_seg = G.cur_seg; G.sb.head_off = G.cur_off;
    mfs_dirty_clear();
    memset(G.leaf_dirty, 0, sizeof(G.leaf_dirty));
    G.dat_top_dirty = 0; G.snap_dirty = 0;
    if ((G.commit_count % MFS_SB_INTERVAL) == 0) {
        mfs_write_super(MFS_STATE_MOUNTED);
        if (G.degraded_ro) return -MFS_EIO;
    }
    return 0;
}

int mfs_init(void) { return 0; }

int mfs_sync(void)
{
    if (!G.mounted) return -MFS_EINVAL;
    return mfs_commit();
}

static int parse_dec(const char** p, unsigned int* out)
{
    unsigned int n = 0, digits = 0;
    const char* s = *p;
    while (*s >= '0' && *s <= '9') {
        unsigned int d = (unsigned int)(*s - '0');
        if (n > (0xFFFFFFFFu - d) / 10u) return -MFS_EINVAL;
        n = n * 10u + d; s++; digits++;
    }
    if (!digits) return -MFS_EINVAL;
    *p = s; *out = n; return 0;
}

int mfs_mount(const char* source, unsigned int flags)
{
    const char* p = source;
    unsigned int start_lba, sectors;
    struct mfs_blockdev* bd = G.bd;
    (void)flags;
    if (!source || !bd || parse_dec(&p, &start_lba) || *p++ != ':' ||
        parse_dec(&p, &sectors) || *p || (sectors & 7u)) return -MFS_EINVAL;
    (void)start_lba; /* 目标机块设备适配层负责 LBA 偏置。 */
    return mfs_do_mount(bd, sectors / 8u);
}

int mfs_do_umount(void)
{
    unsigned int i;
    int r;
    if (!G.mounted) return -MFS_EINVAL;
    for (i = 0; i < MFS_MAX_FD; i++) if (G.fds[i].used) return -MFS_EBUSY;
    r = mfs_commit();                 /* 卸载总是留下最后一个完整检查点。 */
    if (r) return r;
    mfs_write_super(MFS_STATE_CLEAN);
    if (G.degraded_ro) return -MFS_EIO;
    G.mounted = 0;
    state_release();
    memset(&G, 0, sizeof(G));
    return 0;
}

int mfs_umount(void) { return mfs_do_umount(); }

/* ---------------- 快照 ---------------- */
int mfs_create_snapshot(unsigned int* out_snapshot_id)
{
    unsigned int id, root;
    int r;
    if (!G.mounted || !out_snapshot_id) return -MFS_EINVAL;
    if (G.degraded_ro) return -MFS_EROFS;
    if (G.snap_count >= MFS_MAX_SNAP) return -MFS_ENOSPC;
    r = mfs_commit();
    if (r) return r;
    id = G.cno; root = G.tree_root;
    G.snaps[G.snap_count].cno = id; G.snaps[G.snap_count].tree_root = root;
    G.snap_count++; G.snap_dirty = 1;
    r = mfs_commit();
    if (!r) *out_snapshot_id = id;
    return r;
}

int mfs_restore_snapshot(unsigned int snapshot_id)
{
    unsigned int i;
    if (!G.mounted) return -MFS_EINVAL;
    if (G.degraded_ro) return -MFS_EROFS;
    for (i = 0; i < G.snap_count; i++) if (G.snaps[i].cno == snapshot_id) {
        G.tree_root = G.snaps[i].tree_root;
        return mfs_commit();
    }
    return -MFS_ENOENT;
}

int mfs_delete_snapshot(unsigned int snapshot_id)
{
    unsigned int i, j;
    if (!G.mounted) return -MFS_EINVAL;
    if (G.degraded_ro) return -MFS_EROFS;
    for (i = 0; i < G.snap_count; i++) if (G.snaps[i].cno == snapshot_id) {
        for (j = 0; j < MFS_MAX_FD; j++)
            if (G.fds[j].used && G.fds[j].snap_root == G.snaps[i].tree_root)
                return -MFS_EBUSY;
        memmove(&G.snaps[i], &G.snaps[i + 1],
                (G.snap_count - i - 1u) * sizeof(G.snaps[0]));
        G.snap_count--; G.snap_dirty = 1;
        return mfs_commit();
    }
    return -MFS_ENOENT;
}

int mfs_list_snapshots(unsigned int* ids, unsigned int max, unsigned int* count)
{
    unsigned int i, n;
    if (!G.mounted || !count || (!ids && max)) return -MFS_EINVAL;
    n = G.snap_count < max ? G.snap_count : max;
    for (i = 0; i < n; i++) ids[i] = G.snaps[i].cno;
    *count = G.snap_count;
    return 0;
}

/* ---------------- 存活标记与 GC ---------------- */
int mfs_rebuild_seg_used(void)
{
    unsigned int i, live;
    int r;
    if (!G.dat || !G.lmark || !G.pmark || !G.seg_used) return -MFS_EINVAL;
    mfs_marks_clear();
    r = mfs_tree_mark(G.tree_root, G.lmark);
    if (r) {
        if (r == -MFS_EUCLEAN && G.mounted) G.degraded_ro = 1;
        return r;
    }
    for (i = 0; i < G.snap_count; i++) {
        r = mfs_tree_mark(G.snaps[i].tree_root, G.lmark);
        if (r) {
            if (r == -MFS_EUCLEAN && G.mounted) G.degraded_ro = 1;
            return r;
        }
    }
    for (i = 1; i < MFS_MAX_LOGICAL; i++)
        if (G.lmark[i] && G.dat[i]) mfs_mark_phys(G.dat[i]);
    mfs_mark_phys(G.dat_root_phys); mfs_mark_phys(G.snap_tab_phys);
    mfs_mark_phys(G.sb.last_ckpt);
    for (i = 0; i < MFS_DAT_LEAVES; i++) mfs_mark_phys(G.leaf_phys[i]);
    memset(G.seg_used, 0, G.sb.seg_count);
    live = G.sb.seg_count * G.sb.seg_blocks;
    for (i = 0; i < live; i++) if (G.pmark[G.sb.seg_start + i]) {
        unsigned int s = i / G.sb.seg_blocks;
        if (G.seg_used[s] != 255) G.seg_used[s]++;
    }
    return 0;
}

static int gc_release_dead(void)
{
    unsigned int s, changed = 0;
    for (s = 0; s < G.sb.seg_count; s++)
        if (s != G.cur_seg && !G.seg_used[s] && !G.seg_pending[s]) {
            G.seg_pending[s] = 1; changed = 1;
        }
    if (!changed) return 0;
    mfs_write_super(MFS_STATE_MOUNTED);
    if (G.degraded_ro) return -MFS_EIO;
    for (s = 0; s < G.sb.seg_count; s++) if (G.seg_pending[s]) {
        G.seg_pending[s] = 0; G.seg_used[s] = 0;
    }
    return 1;
}

int mfs_gc(void)
{
    unsigned int rounds, limit;
    int r;
    if (!G.mounted) return -MFS_EINVAL;
    if (G.degraded_ro) return -MFS_EROFS;
    r = mfs_commit();
    if (r) return r;
    r = mfs_tree_compact(&G.tree_root);
    if (r < 0) return r;
    if (r > 0) {                 /* 仅索引根变化；快照根保持原样。 */
        r = mfs_commit();
        if (r) return r;
    }
    limit = G.sb.seg_count * 2u + 8u;
    for (rounds = 0; rounds < limit; rounds++) {
        unsigned int victim = G.sb.seg_count, best = 256, s, l;
        mfs_rebuild_seg_used();
        if (G.degraded_ro) return -MFS_EUCLEAN;
        r = gc_release_dead();
        if (r < 0) return r;
        if (r > 0) return 0;       /* 本轮已释放段；下轮由分配路径继续使用。 */
        for (s = 0; s < G.sb.seg_count; s++)
            if (s != G.cur_seg && G.seg_used[s] && G.seg_used[s] < best) {
                best = G.seg_used[s]; victim = s;
            }
        if (victim == G.sb.seg_count) return 0;
        /* 逻辑块号不变，只把内容重新经提交路径写到日志头并更新 DAT。 */
        for (l = 1; l < G.next_logical; l++) {
            unsigned char buf[MFS_BLOCK_SIZE];
            if (!G.lmark[l] || !G.dat[l] || mfs_seg_of_phys(G.dat[l]) != victim)
                continue;
            r = mfs_read_data(l, buf);
            if (r) return r;
            mfs_dirty_put(l, buf);
            if (!mfs_dirty_get(l)) return -MFS_ENOMEM;
            if (G.dirty_count >= 32u) {
                r = mfs_commit();
                if (r) return r;
            }
        }
        /* 受害段里的物理 DAT/快照表也随下一次提交重写。 */
        for (l = 0; l < MFS_DAT_LEAVES; l++)
            if (G.leaf_phys[l] && mfs_seg_of_phys(G.leaf_phys[l]) == victim) {
                G.leaf_dirty[l] = 1; G.dat_top_dirty = 1;
            }
        if (G.dat_root_phys && mfs_seg_of_phys(G.dat_root_phys) == victim)
            G.dat_top_dirty = 1;
        if (G.snap_tab_phys && mfs_seg_of_phys(G.snap_tab_phys) == victim)
            G.snap_dirty = 1;
        r = mfs_commit();
        if (r) return r;
        mfs_rebuild_seg_used();
        if (G.seg_used[victim]) return -MFS_EUCLEAN;
        G.seg_pending[victim] = 1;
        mfs_write_super(MFS_STATE_MOUNTED); /* 13.4：越过旧检查点后才能重用。 */
        if (G.degraded_ro) return -MFS_EIO;
        G.seg_pending[victim] = 0; G.seg_used[victim] = 0;
        return 0;
    }
    return -MFS_EIO;
}

/* ---------------- 只读 fsck（语义检查随后续测试继续扩展） ---------------- */
int mfs_fsck(void)
{
    struct mfs_inode in;
    unsigned int ino, count, i;
    int r;
    if (!G.mounted) return -MFS_EINVAL;
    r = mfs_tree_validate(G.tree_root);
    if (r) return -MFS_EUCLEAN;
    for (i = 0; i < G.snap_count; i++)
        if (mfs_tree_validate(G.snaps[i].tree_root)) return -MFS_EUCLEAN;
    r = mfs_get_inode(MFS_ROOT_INO, &in, G.tree_root);
    if (r || (in.mode & 0xF000u) != MFS_S_IFDIR) return -MFS_EUCLEAN;
    for (ino = 1; ino < G.next_ino; ino++) {
        r = mfs_get_inode(ino, &in, G.tree_root);
        if (r == -MFS_ENOENT) continue;
        if (r) return -MFS_EUCLEAN;
        if ((in.mode & 0xF000u) == MFS_S_IFDIR) {
            r = mfs_dir_count(ino, &count, G.tree_root);
            if (r || count != in.size) return -MFS_EUCLEAN;
        }
    }
    return 0;
}