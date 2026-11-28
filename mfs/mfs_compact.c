/* mfs/mfs_compact.c - GC 稳态主树打包；不改变文件数据逻辑块号。 */
#include "mfs_int.h"

struct cent {
    struct mfs_key key;
    unsigned char* body;
    unsigned int len;
};
struct cvec {
    struct cent* v;
    unsigned int n, cap, old_nodes;
};

static void cvec_free(struct cvec* c)
{
    unsigned int i;
    for (i = 0; i < c->n; i++) free(c->v[i].body);
    free(c->v);
    memset(c, 0, sizeof(*c));
}

static int collect_rec(struct cvec* c, unsigned int l, unsigned int depth)
{
    unsigned char blk[MFS_BLOCK_SIZE];
    struct mfs_node_hdr* h;
    unsigned int i;
    int r;
    if (depth >= 64) return -MFS_EUCLEAN;
    r = mfs_read_logical(l, blk);
    if (r) return r;
    c->old_nodes++;
    h = (struct mfs_node_hdr*)blk;
    if (h->level == 0) {
        struct mfs_item_hdr* items = (struct mfs_item_hdr*)(blk + 16);
        r = mfs_leaf_check(blk);
        if (r) return r;
        for (i = 0; i < h->nitems; i++) {
            struct cent* e;
            if (c->n == c->cap) {
                unsigned int nc = c->cap ? c->cap * 2u : 1024u;
                struct cent* p = (struct cent*)realloc(c->v, nc * sizeof(struct cent));
                if (!p) return -MFS_ENOMEM;
                c->v = p; c->cap = nc;
            }
            e = &c->v[c->n];
            e->key = items[i].key; e->len = items[i].body_len;
            e->body = e->len ? (unsigned char*)malloc(e->len) : 0;
            if (e->len && !e->body) return -MFS_ENOMEM;
            if (e->len) memcpy(e->body, blk + items[i].body_off, e->len);
            c->n++;
        }
        return 0;
    }
    if (h->level > 64 || !h->nitems || h->nitems > 255) return -MFS_EUCLEAN;
    {
        struct mfs_internal_ent* ents = (struct mfs_internal_ent*)(blk + 16);
        for (i = 0; i < h->nitems; i++) {
            r = collect_rec(c, ents[i].child, depth + 1u);
            if (r) return r;
        }
    }
    return 0;
}

static unsigned int estimated_nodes(const struct cvec* c)
{
    unsigned int i, leaves = 0, used = 16, nodes, level_count;
    for (i = 0; i < c->n; i++) {
        if (used + 16u + c->v[i].len > MFS_BLOCK_SIZE && used != 16) {
            leaves++; used = 16;
        }
        used += 16u + c->v[i].len;
    }
    if (used != 16 || !leaves) leaves++;
    nodes = leaves; level_count = leaves;
    while (level_count > 1) {
        level_count = (level_count + 254u) / 255u;
        nodes += level_count;
    }
    return nodes;
}

static unsigned int compact_write(const void* blk)
{
    unsigned int l = mfs_node_write_new(blk);
    if (l && G.bd && G.dirty_count >= 32u) {
        /* 新节点尚不可达；中途检查点仍引用旧根，掉电不会引用半成品。 */
        if (mfs_commit()) return 0;
    }
    return l;
}

static void fix_crc(unsigned char* blk)
{
    struct mfs_node_hdr* h = (struct mfs_node_hdr*)blk;
    h->crc32 = 0; h->crc32 = mfs_crc32(blk, MFS_BLOCK_SIZE);
}

int mfs_tree_compact(unsigned int* root)
{
    struct cvec c;
    unsigned int estimate, i, count = 0, cap, level = 1;
    unsigned int* ids = 0;
    struct mfs_key* mins = 0;
    unsigned char blk[MFS_BLOCK_SIZE];
    int r = 0;
    if (!root) return -MFS_EINVAL;
    memset(&c, 0, sizeof(c));
    r = collect_rec(&c, *root, 0);
    if (r) { cvec_free(&c); return r; }
    estimate = estimated_nodes(&c);
    if (c.old_nodes <= estimate) { cvec_free(&c); return 0; }
    cap = estimate + 1u;
    ids = (unsigned int*)malloc(cap * sizeof(unsigned int));
    mins = (struct mfs_key*)malloc(cap * sizeof(struct mfs_key));
    if (!ids || !mins) { r = -MFS_ENOMEM; goto out; }

    /* 叶子按原键序贪心填满。 */
    mfs_leaf_init(blk);
    for (i = 0; i < c.n; i++) {
        r = mfs_leaf_insert(blk, &c.v[i].key, c.v[i].body, c.v[i].len);
        if (r == -1) {
            struct mfs_item_hdr* first = (struct mfs_item_hdr*)(blk + 16);
            unsigned int l;
            if (!((struct mfs_node_hdr*)blk)->nitems) { r = -MFS_EFBIG; goto out; }
            l = compact_write(blk);
            if (!l) { r = -MFS_ENOSPC; goto out; }
            ids[count] = l; mins[count] = first[0].key; count++;
            mfs_leaf_init(blk);
            r = mfs_leaf_insert(blk, &c.v[i].key, c.v[i].body, c.v[i].len);
        }
        if (r) goto out;
    }
    if (((struct mfs_node_hdr*)blk)->nitems || !count) {
        struct mfs_item_hdr* first = (struct mfs_item_hdr*)(blk + 16);
        unsigned int l = compact_write(blk);
        if (!l) { r = -MFS_ENOSPC; goto out; }
        ids[count] = l;
        mins[count] = ((struct mfs_node_hdr*)blk)->nitems ? first[0].key : c.v[0].key;
        count++;
    }

    /* 逐层构造内部节点，每层最多 255 个子节点。 */
    while (count > 1) {
        unsigned int* next_ids;
        struct mfs_key* next_mins;
        unsigned int start, next_count = 0;
        next_ids = (unsigned int*)malloc(cap * sizeof(unsigned int));
        next_mins = (struct mfs_key*)malloc(cap * sizeof(struct mfs_key));
        if (!next_ids || !next_mins) {
            free(next_ids); free(next_mins); r = -MFS_ENOMEM; goto out;
        }
        for (start = 0; start < count; start += 255u) {
            unsigned int n = count - start;
            unsigned int j, l;
            struct mfs_node_hdr* h;
            struct mfs_internal_ent* ents;
            if (n > 255u) n = 255u;
            memset(blk, 0, sizeof(blk));
            h = (struct mfs_node_hdr*)blk;
            h->magic = MFS_NODE_MAGIC; h->level = (unsigned short)level;
            h->nitems = (unsigned short)n;
            ents = (struct mfs_internal_ent*)(blk + 16);
            for (j = 0; j < n; j++) {
                ents[j].key = mins[start + j]; ents[j].child = ids[start + j];
            }
            fix_crc(blk);
            l = compact_write(blk);
            if (!l) { free(next_ids); free(next_mins); r = -MFS_ENOSPC; goto out; }
            next_ids[next_count] = l; next_mins[next_count] = mins[start];
            next_count++;
        }
        free(ids); free(mins);
        ids = next_ids; mins = next_mins; count = next_count; level++;
    }
    *root = ids[0];
    r = 1;                         /* 根已变化，调用方需要提交。 */
out:
    free(ids); free(mins); cvec_free(&c);
    return r;
}