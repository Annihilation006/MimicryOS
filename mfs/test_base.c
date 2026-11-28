/* test_base.c - Test 11 (CRC32) 与 Test 12（叶子页布局/内容随机测试） */
#include "mfs_int.h"
#include <stdio.h>
#include <stdint.h>

#define SLOTS 80
#define MAX_BODY 512
static unsigned char model[SLOTS][MAX_BODY];
static unsigned int model_len[SLOTS];
static unsigned int rng_state = 0x12345678u;

static unsigned int rnd(void) {
    unsigned int x = rng_state;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    rng_state = x;
    return x;
}

static int test_crc(void) {
    unsigned int got = mfs_crc32("123456789", 9);
    if (got != 0xCBF43926u) {
        fprintf(stderr, "Test 11 FAIL: got %08x\n", got);
        return 1;
    }
    printf("Test 11 PASS: CRC32=%08x\n", got);
    return 0;
}

static int verify_leaf(const unsigned char* blk) {
    int i;
    if (mfs_leaf_check(blk)) {
        fprintf(stderr, "Test 12 FAIL: invalid leaf layout\n");
        return 1;
    }
    for (i = 0; i < SLOTS; i++) {
        struct mfs_key k;
        unsigned char out[MAX_BODY];
        unsigned int out_len = sizeof(out);
        int r;
        k.ino = (unsigned int)i + 1; k.type = MFS_T_STAT; k.offset = 0;
        r = mfs_leaf_get(blk, &k, out, &out_len);
        if (model_len[i]) {
            if (r || out_len != model_len[i] || memcmp(out, model[i], out_len)) {
                fprintf(stderr, "Test 12 FAIL: body mismatch slot=%d r=%d len=%u/%u\n",
                        i, r, out_len, model_len[i]);
                return 1;
            }
        } else if (r != -MFS_ENOENT) {
            fprintf(stderr, "Test 12 FAIL: unexpected key slot=%d r=%d\n", i, r);
            return 1;
        }
    }
    return 0;
}

static int test_leaf(void) {
    unsigned char blk[MFS_BLOCK_SIZE];
    unsigned char body[MAX_BODY];
    unsigned int step;
    mfs_leaf_init(blk);
    memset(model_len, 0, sizeof(model_len));
    for (step = 0; step < 20000; step++) {
        unsigned int slot = rnd() % SLOTS;
        unsigned int len = 1 + rnd() % MAX_BODY;
        unsigned int j;
        struct mfs_key k;
        int r;
        k.ino = slot + 1; k.type = MFS_T_STAT; k.offset = (rnd() & 1u) ? 0 : 0;
        for (j = 0; j < len; j++) body[j] = (unsigned char)rnd();
        if (!model_len[slot]) {
            r = mfs_leaf_insert(blk, &k, body, len);
            if (r == 0) {
                memcpy(model[slot], body, len); model_len[slot] = len;
            } else if (r != -1) {
                fprintf(stderr, "Test 12 FAIL: insert r=%d step=%u\n", r, step);
                return 1;
            }
        } else if (rnd() & 1u) {
            r = mfs_leaf_delete(blk, &k);
            if (r) { fprintf(stderr, "Test 12 FAIL: delete r=%d\n", r); return 1; }
            model_len[slot] = 0;
        } else {
            /* 缩小改写保证无需分裂，可独立测试叶子层。 */
            len = 1 + rnd() % model_len[slot];
            for (j = 0; j < len; j++) body[j] = (unsigned char)rnd();
            r = mfs_leaf_upsert(blk, &k, body, len);
            if (r) { fprintf(stderr, "Test 12 FAIL: upsert r=%d\n", r); return 1; }
            memcpy(model[slot], body, len); model_len[slot] = len;
        }
        if (verify_leaf(blk)) {
            fprintf(stderr, "  at step %u\n", step);
            return 1;
        }
    }
    printf("Test 12 PASS: 20000 random leaf operations\n");
    return 0;
}

int main(void) {
    int fails = 0;
    fails += test_crc();
    fails += test_leaf();
    if (fails) return 1;
    printf("BASE TESTS PASS\n");
    return 0;
}