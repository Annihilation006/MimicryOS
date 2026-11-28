/* mfs/mfs_base.c - CRC32(IEEE 802.3)、FNV-1a 名字哈希、块设备访问、
 * 脏块（未提交部分段缓冲）表、DAT 两级映射、段分配与精确标记。
 *
 * 说明：本文件修复了草稿中的占位与重复定义问题（mfs_dat_load_from
 * 曾出现"前向声明 + 重复定义"），并保留草稿中已验证正确的 CRC表生成
 * 与 FNV-1a 取高 22 位算法。
 */
#include "mfs_int.h"

mfs_state G;
unsigned int (*mfs_hash_name_hook)(const char* name, int name_len) = 0;
unsigned long long mfs_stat_read_blocks = 0;

void mfs_stat_reset_read_blocks(void) { mfs_stat_read_blocks = 0; }

/* ---------------- CRC32：多项式 0xEDB88320(反射)，初值 0xFFFFFFFF，结果取反
 * 自检向量 CRC32("123456789") == 0xCBF43926（Test 11） ---------------- */
static unsigned int crc_tab[256];
static int crc_ready = 0;

static void crc_init(void)
{
    unsigned int i;
    for (i = 0; i < 256; i++) {
        unsigned int c = i;
        int k;
        for (k = 0; k < 8; k++)
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        crc_tab[i] = c;
    }
    crc_ready = 1;
}

unsigned int mfs_crc32(const void* data, unsigned int len)
{
    const unsigned char* p = (const unsigned char*)data;
    unsigned int c = 0xFFFFFFFFu;
    unsigned int i;
    if (!crc_ready) crc_init();
    for (i = 0; i < len; i++)
        c = crc_tab[(c ^ p[i]) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

/* ---------------- FNV-1a 32 位，取高 22 位 ---------------- */
unsigned int mfs_hash_name(const char* name, int len)
{
    unsigned int h = 0x811C9DC5u;
    int i;
    if (mfs_hash_name_hook) return mfs_hash_name_hook(name, len) & 0x3FFFFFu;
    for (i = 0; i < len; i++) {
        h ^= (unsigned char)name[i];
        h *= 0x01000193u;
    }
    return h >> 10;
}

/* ---------------- 块设备 ---------------- */
int mfs_bd_read(unsigned int phys, void* buf)
{
    mfs_stat_read_blocks++;
    return G.bd->read(G.bd->ctx, phys, buf);
}

int mfs_bd_write(unsigned int phys, const void* buf)
{
    if (G.degraded_ro) return -MFS_EROFS;   /* 11.2/14.2：降级后不得再写 */
    return G.bd->write(G.bd->ctx, phys, buf);
}

int mfs_bd_flush(void) { return G.bd->flush(G.bd->ctx); }

/* ---------------- 脏块表（未提交的部分段缓冲） ---------------- */
static unsigned int bucket_of(unsigned int l) { return (l * 2654435761u) & 1023u; }

unsigned int mfs_dirty_count(void) { return G.dirty_count; }

unsigned char* mfs_dirty_get(unsigned int l)
{
    dirty_ent* d = G.buckets[bucket_of(l)];
    while (d) {
        if (d->l == l) return d->buf;
        d = d->next;
    }
    return 0;
}

void mfs_dirty_put(unsigned int l, const void* buf)
{
    dirty_ent* d;
    unsigned char* b = mfs_dirty_get(l);
    if (b) { memcpy(b, buf, MFS_BLOCK_SIZE); return; }
    d = (dirty_ent*)malloc(sizeof(dirty_ent));
    if (!d) return;                       /* ENOMEM 由调用方检查 */
    d->l = l;
    memcpy(d->buf, buf, MFS_BLOCK_SIZE);
    d->next = G.buckets[bucket_of(l)];
    G.buckets[bucket_of(l)] = d;
    G.dirty_count++;
    mfs_dat_touch(l);
}

int mfs_dirty_foreach(mfs_dirty_cb cb, void* ctx)
{
    unsigned int i;
    for (i = 0; i < 1024; i++) {
        dirty_ent* d = G.buckets[i];
        while (d) {
            int r = cb(d->l, d->buf, ctx);
            if (r) return r;
            d = d->next;
        }
    }
    return 0;
}

void mfs_dirty_clear(void)
{
    unsigned int i;
    for (i = 0; i < 1024; i++) {
        dirty_ent* d = G.buckets[i];
        while (d) {
            dirty_ent* n = d->next;
            free(d);
            d = n;
        }
        G.buckets[i] = 0;
    }
    G.dirty_count = 0;
}

/* ---------------- 逻辑块：分配 / COW 写入 / 读取 ---------------- */
unsigned int mfs_alloc_logical(void)
{
    if (G.next_logical >= MFS_MAX_LOGICAL) return 0;   /* 调用方查 -ENOSPC */
    return G.next_logical++;
}

unsigned int mfs_node_write_new(const void* blk)
{
    unsigned int l = mfs_alloc_logical();
    if (!l) return 0;
    mfs_dirty_put(l, blk);
    if (!mfs_dirty_get(l)) return 0;
    return l;
}

static int cache_read(unsigned int l, void* buf)
{
    unsigned int i;
    if (!G.block_cache) return 0;
    for (i = 0; i < MFS_BLK_CACHE; i++) if (G.cache_keys[i] == l) {
        memcpy(buf, G.block_cache + i * MFS_BLOCK_SIZE, MFS_BLOCK_SIZE);
        return 1;
    }
    return 0;
}

static void cache_write(unsigned int l, const void* buf)
{
    unsigned int slot;
    if (!G.block_cache) return;
    slot = G.cache_next++ % MFS_BLK_CACHE;
    memcpy(G.block_cache + slot * MFS_BLOCK_SIZE, buf, MFS_BLOCK_SIZE);
    G.cache_keys[slot] = l;
}

int mfs_read_data(unsigned int l, void* buf)
{
    const unsigned char* d;
    unsigned int phys;
    if (l == 0 || l >= MFS_MAX_LOGICAL) return -MFS_EUCLEAN;
    d = mfs_dirty_get(l);
    if (d) { memcpy(buf, d, MFS_BLOCK_SIZE); return 0; }
    if (cache_read(l, buf)) return 0;
    phys = G.dat[l];
    if (!phys) return -MFS_EUCLEAN;
    if (mfs_bd_read(phys, buf)) return -MFS_EIO;
    cache_write(l, buf);
    return 0;
}

int mfs_read_logical(unsigned int l, void* buf)
{
    unsigned int phys;
    const unsigned char* d;
    if (l == 0 || l >= MFS_MAX_LOGICAL) return -MFS_EUCLEAN;
    d = mfs_dirty_get(l);
    if (d) { memcpy(buf, d, MFS_BLOCK_SIZE); return 0; }
    if (cache_read(l, buf)) return 0;
    phys = G.dat[l];
    if (phys == 0) return -MFS_EUCLEAN;
    if (mfs_bd_read(phys, buf)) return -MFS_EIO;
    /* 11.5：主树节点必须具有正确 magic；CRC 校验后恢复原字段。 */
    {
        struct mfs_node_hdr* h = (struct mfs_node_hdr*)buf;
        unsigned int save;
        if (h->magic != MFS_NODE_MAGIC) {
            if (G.mounted) G.degraded_ro = 1;
            return -MFS_EUCLEAN;
        }
        save = h->crc32; h->crc32 = 0;
        if (mfs_crc32(buf, MFS_BLOCK_SIZE) != save) {
            h->crc32 = save;
            if (G.mounted) G.degraded_ro = 1;
            return -MFS_EUCLEAN;
        }
        h->crc32 = save;
    }
    cache_write(l, buf);
    return 0;
}

/* ---------------- DAT ---------------- */
void mfs_dat_touch(unsigned int l)
{
    unsigned int idx = l / MFS_DAT_LEAF;
    if (idx < MFS_DAT_LEAVES) G.leaf_dirty[idx] = 1;
    G.dat_top_dirty = 1;
}

unsigned int mfs_dat_leaf_phys(unsigned int idx)
{
    return (idx < MFS_DAT_LEAVES) ? G.leaf_phys[idx] : 0;
}

int mfs_dat_serialize_leaf(unsigned int idx, void* buf)
{
    unsigned int* e = (unsigned int*)buf;
    unsigned int base = idx * MFS_DAT_LEAF;
    unsigned int j;
    memset(buf, 0, MFS_BLOCK_SIZE);
    for (j = 0; j < MFS_DAT_LEAF; j++)
        if (base + j < MFS_MAX_LOGICAL) e[j + 1] = G.dat[base + j];
    e[0] = 0;
    e[0] = mfs_crc32(buf, MFS_BLOCK_SIZE);
    return 0;
}

int mfs_dat_serialize_top(void* buf)
{
    unsigned int* e = (unsigned int*)buf;
    unsigned int i;
    memset(buf, 0, MFS_BLOCK_SIZE);
    for (i = 0; i < MFS_DAT_LEAVES; i++) e[i + 1] = G.leaf_phys[i];
    e[0] = 0;
    e[0] = mfs_crc32(buf, MFS_BLOCK_SIZE);
    return 0;
}

/* 从顶层块重建内存 DAT。草稿版逻辑保留，删除占位与重复签名。 */
int mfs_dat_load_from(unsigned int top_phys)
{
    unsigned char buf[MFS_BLOCK_SIZE];
    unsigned int i, j;
    memset(G.dat, 0, MFS_MAX_LOGICAL * sizeof(unsigned int));
    memset(G.leaf_phys, 0, sizeof(G.leaf_phys));
    memset(G.leaf_dirty, 0, sizeof(G.leaf_dirty));
    G.dat_top_dirty = 0;
    G.dat_root_phys = 0;
    if (top_phys == 0) return 0;

    if (mfs_bd_read(top_phys, buf)) return -MFS_EIO;
    {
        unsigned int* e = (unsigned int*)buf;
        unsigned int save = e[0];
        e[0] = 0;
        if (mfs_crc32(buf, MFS_BLOCK_SIZE) != save) return -MFS_EUCLEAN;
        G.dat_root_phys = top_phys;
        for (i = 0; i < MFS_DAT_LEAVES; i++) {
            unsigned char lb[MFS_BLOCK_SIZE];
            unsigned int* le;
            unsigned int sc;
            unsigned int base;
            if (e[i + 1] == 0) continue;
            if (mfs_bd_read(e[i + 1], lb)) return -MFS_EIO;
            le = (unsigned int*)lb;
            sc = le[0];
            le[0] = 0;
            if (mfs_crc32(lb, MFS_BLOCK_SIZE) != sc) return -MFS_EUCLEAN;
            G.leaf_phys[i] = e[i + 1];
            base = i * MFS_DAT_LEAF;
            for (j = 0; j < MFS_DAT_LEAF && base + j < MFS_MAX_LOGICAL; j++)
                G.dat[base + j] = le[j + 1];
        }
    }
    return 0;
}

/* ---------------- 段寻址与分配 ---------------- */
unsigned int mfs_seg_of_phys(unsigned int phys)
{
    unsigned int b;
    if (phys < G.sb.seg_start) return 0xFFFFFFFFu;
    b = phys - G.sb.seg_start;
    if (b >= G.sb.seg_count * G.sb.seg_blocks) return 0xFFFFFFFFu;
    return b / G.sb.seg_blocks;
}

int mfs_find_free_seg(void)
{
    unsigned int s;
    for (s = 0; s < G.sb.seg_count; s++)
        if (G.seg_used[s] == 0 && !G.seg_pending[s] && s != G.cur_seg)
            return (int)s;
    return -1;
}

unsigned int mfs_count_free_segs(void)
{
    unsigned int s;
    unsigned int n = 0;
    for (s = 0; s < G.sb.seg_count; s++)
        if (G.seg_used[s] == 0 && !G.seg_pending[s] && s != G.cur_seg) n++;
    return n;
}

/* 为一个部分段分配 need 个连续物理块（含摘要块）。
 * 规范 6 节：部分段至少 2 块，必须整个落在一个段内。
 * 当前段剩余不足时换空闲段；无空闲段返回 -ENOSPC（由调用方先尝试 GC）。 */
int mfs_alloc_phys_cont(unsigned int need, unsigned int* out_phys)
{
    if (G.cur_off + need > G.sb.seg_blocks ||
        G.sb.seg_blocks - G.cur_off < 2u) {
        int s = mfs_find_free_seg();
        if (s < 0) return -MFS_ENOSPC;
        G.cur_seg = (unsigned int)s;
        G.cur_off = 0;
    }
    *out_phys = G.sb.seg_start + G.cur_seg * G.sb.seg_blocks + G.cur_off;
    G.cur_off += need;
    if (G.cur_off > 255) G.seg_used[G.cur_seg] = 255;
    else if (G.seg_used[G.cur_seg] < (unsigned char)G.cur_off)
        G.seg_used[G.cur_seg] = (unsigned char)G.cur_off;
    return 0;
}

/* ---------------- 精确标记（13.1） ---------------- */
void mfs_mark_logical(unsigned int l)
{
    if (l && l < MFS_MAX_LOGICAL) G.lmark[l] = 1;
}
void mfs_mark_phys(unsigned int phys)
{
    if (phys) G.pmark[phys] = 1;
}
int mfs_is_phys_live(unsigned int phys) { return phys ? G.pmark[phys] : 0; }
int mfs_is_logical_live(unsigned int l)
{
    return (l && l < MFS_MAX_LOGICAL) ? G.lmark[l] : 0;
}
void mfs_marks_clear(void)
{
    memset(G.lmark, 0, MFS_MAX_LOGICAL);
    memset(G.pmark, 0, (unsigned int)G.sb.seg_count * G.sb.seg_blocks + 2u);
}
int mfs_marks_alloc(void)
{
    unsigned int n = (unsigned int)G.sb.seg_count * G.sb.seg_blocks + 2u;
    G.lmark = (unsigned char*)malloc(MFS_MAX_LOGICAL);
    G.pmark = (unsigned char*)malloc(n);
    if (!G.lmark || !G.pmark) return -MFS_ENOMEM;
    memset(G.lmark, 0, MFS_MAX_LOGICAL);
    memset(G.pmark, 0, n);
    return 0;
}