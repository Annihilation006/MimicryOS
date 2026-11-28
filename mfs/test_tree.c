/* test_tree.c - 多层统一主树随机回归（主机内存态，不依赖块设备） */
#include "mfs_int.h"
#include <stdio.h>
#include <stdint.h>

#define NKEY 500
#define MAX_BODY 300
static unsigned char bodies[NKEY][MAX_BODY];
static unsigned int lens[NKEY];
static unsigned int seed = 0x9e3779b9u;
static unsigned int rnd(void) {
    seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed;
}
static struct mfs_key key_of(unsigned int i) {
    struct mfs_key k;
    k.ino = i / 4 + 1; k.type = i % 4 + 1; k.offset = (i * 17u) & 1023u;
    return k;
}
static int verify_all(unsigned int root) {
    unsigned int i;
    for (i = 0; i < NKEY; i++) {
        struct mfs_key k = key_of(i);
        unsigned char out[MAX_BODY];
        unsigned int outlen = sizeof(out);
        int r = mfs_tree_get(root, &k, out, &outlen);
        if (lens[i]) {
            if (r || outlen != lens[i] || memcmp(out, bodies[i], outlen)) {
                fprintf(stderr, "TREE FAIL get i=%u r=%d len=%u/%u\n", i, r, outlen, lens[i]);
                return 1;
            }
        } else if (r != -MFS_ENOENT) {
            fprintf(stderr, "TREE FAIL unexpected i=%u r=%d\n", i, r); return 1;
        }
    }
    if (mfs_tree_validate(root)) { fprintf(stderr, "TREE FAIL validate\n"); return 1; }
    return 0;
}
struct range_ctx { unsigned int n; struct mfs_key prev; };
static int range_cb(const struct mfs_key* k, const void* b, unsigned int l, void* v) {
    struct range_ctx* c = (struct range_ctx*)v; (void)b; (void)l;
    if (c->n && (c->prev.ino > k->ino || c->prev.type > k->type || c->prev.offset >= k->offset))
        return -MFS_EUCLEAN;
    c->prev = *k; c->n++; return 0;
}
int main(void) {
    unsigned char rootblk[MFS_BLOCK_SIZE];
    unsigned int root, i, live = 0;
    memset(&G, 0, sizeof(G));
    G.dat = calloc(MFS_MAX_LOGICAL, sizeof(unsigned int));
    if (!G.dat) return 2;
    G.next_logical = 1;
    mfs_leaf_init(rootblk);
    root = mfs_node_write_new(rootblk);
    if (!root) return 2;
    for (i = 0; i < NKEY * 3; i++) {
        unsigned int slot = rnd() % NKEY, j;
        unsigned int len = 1 + rnd() % MAX_BODY;
        struct mfs_key k = key_of(slot);
        unsigned char b[MAX_BODY];
        int r;
        for (j = 0; j < len; j++) b[j] = (unsigned char)rnd();
        r = mfs_tree_upsert(&root, &k, b, len);
        if (r) { fprintf(stderr, "TREE FAIL upsert step=%u r=%d\n", i, r); return 1; }
        if (!lens[slot]) live++;
        memcpy(bodies[slot], b, len); lens[slot] = len;
        if ((i % 100) == 0 && verify_all(root)) return 1;
    }
    printf("tree insert/update: height=%d live=%u\n", mfs_tree_height(root), live);
    {
        struct range_ctx c;
        unsigned int expected = 0;
        int r;
        memset(&c, 0, sizeof(c));
        for (i = 0; i < NKEY; i++)
            if (lens[i] && key_of(i).ino == 50 && key_of(i).type == 2) expected++;
        r = mfs_tree_range(root, 50, 2, 0, 0xFFFFFFFFu, range_cb, &c);
        if (r || c.n != expected) {
            fprintf(stderr, "TREE FAIL range r=%d n=%u expected=%u\n", r, c.n, expected);
            return 1;
        }
    }
    for (i = 0; i < NKEY; i++) {
        unsigned int slot = (i * 197u) % NKEY;
        struct mfs_key k = key_of(slot);
        if (lens[slot]) {
            int r = mfs_tree_delete(&root, &k);
            if (r) { fprintf(stderr, "TREE FAIL delete slot=%u r=%d\n", slot, r); return 1; }
            lens[slot] = 0;
        }
        if ((i % 50) == 0 && verify_all(root)) return 1;
    }
    if (verify_all(root)) return 1;
    printf("TREE TESTS PASS: final height=%d\n", mfs_tree_height(root));
    mfs_dirty_clear(); free(G.dat);
    return 0;
}