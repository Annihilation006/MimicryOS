/* test_ops.c - 文件/目录 API 内存态测试：Test 13/14/15 与 rename 基本语义。 */
#include "mfs_int.h"
#include <stdio.h>

#define CHECK(x) do { if (!(x)) { \
    printf("FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)

/* 日志层尚未链接；纯内存测试不到达该桩（G.bd == 0）。 */
int mfs_commit(void) { return 0; }

static int setup_memfs(void)
{
    unsigned char blk[MFS_BLOCK_SIZE];
    struct mfs_inode root;
    struct mfs_key k;
    memset(&G, 0, sizeof(G));
    G.dat = (unsigned int*)calloc(MFS_MAX_LOGICAL, sizeof(unsigned int));
    if (!G.dat) return -MFS_ENOMEM;
    G.mounted = 1; G.sb.inline_max = 1024;
    G.next_logical = 1; G.next_ino = 2;
    mfs_leaf_init(blk);
    G.tree_root = mfs_node_write_new(blk);
    if (!G.tree_root) return -MFS_ENOSPC;
    memset(&root, 0, sizeof(root));
    root.ino = MFS_ROOT_INO; root.mode = MFS_S_IFDIR | 0755u;
    k.ino = MFS_ROOT_INO; k.type = MFS_T_STAT; k.offset = 0;
    return mfs_tree_upsert(&G.tree_root, &k, &root, sizeof(root));
}

static void teardown_memfs(void)
{
    mfs_dirty_clear();
    free(G.dat);
    memset(&G, 0, sizeof(G));
}

static int create_file(const char* path)
{
    int fd = mfs_open(path, MFS_O_CREAT | MFS_O_EXCL | MFS_O_RDWR);
    if (fd < 0) return fd;
    if (mfs_close(fd)) return -MFS_EIO;
    return 0;
}

static int read_path(const char* path, unsigned int off, void* buf, unsigned int len)
{
    unsigned int ino;
    int r = mfs_resolve(path, &ino, G.tree_root);
    if (r) return r;
    return mfs_read_file(ino, off, buf, len, G.tree_root);
}

static int test_inline_blocks(void)
{
    unsigned char expect[9000], got[9000];
    struct mfs_inode in;
    struct mfs_key k;
    unsigned int i, len;
    int fd, r;
    for (i = 0; i < sizeof(expect); i++) expect[i] = (unsigned char)(i * 37u + 11u);
    fd = mfs_open("/f", MFS_O_CREAT | MFS_O_EXCL | MFS_O_RDWR);
    if (fd < 0) {
        unsigned int child = 0;
        printf("open /f returned %d root=%u next_ino=%u stat2=%d lookup=%d\n",
               fd, G.tree_root, G.next_ino,
               mfs_get_inode(2, &in, G.tree_root),
               mfs_dir_lookup(1, "f", 1, &child, G.tree_root));
    }
    CHECK(fd >= 0);
    CHECK(mfs_write(fd, expect, 1024) == 1024);
    CHECK(mfs_get_inode(G.fds[fd].ino, &in, G.tree_root) == 0);
    CHECK(in.size == 1024 && in.nblocks == 0 && (in.flags & MFS_F_INLINE));
    memset(got, 0, sizeof(got));
    CHECK(read_path("/f", 0, got, 1024) == 1024);
    CHECK(!memcmp(got, expect, 1024));

    CHECK(mfs_write(fd, expect + 1024, 1) == 1);
    CHECK(mfs_get_inode(G.fds[fd].ino, &in, G.tree_root) == 0);
    CHECK(in.size == 1025 && in.nblocks == 1 && !(in.flags & MFS_F_INLINE));
    memset(got, 0, sizeof(got));
    CHECK(read_path("/f", 0, got, 1025) == 1025);
    CHECK(!memcmp(got, expect, 1025));

    CHECK(mfs_truncate(fd, 512) == 0);
    CHECK(mfs_get_inode(G.fds[fd].ino, &in, G.tree_root) == 0);
    CHECK(in.size == 512 && !(in.flags & MFS_F_INLINE));
    CHECK(mfs_truncate(fd, 5000) == 0);
    memset(got, 0xA5, sizeof(got));
    CHECK(read_path("/f", 0, got, 5000) == 5000);
    CHECK(!memcmp(got, expect, 512));
    for (i = 512; i < 5000; i++) CHECK(got[i] == 0);

    G.fds[fd].pos = 4500;
    CHECK(mfs_write(fd, expect + 4500, 100) == 100);
    memset(got, 0, sizeof(got));
    CHECK(read_path("/f", 4480, got, 140) == 140);
    for (i = 0; i < 20; i++) CHECK(got[i] == 0);
    CHECK(!memcmp(got + 20, expect + 4500, 100));

    CHECK(mfs_truncate(fd, 0) == 0);
    CHECK(mfs_get_inode(G.fds[fd].ino, &in, G.tree_root) == 0);
    CHECK(in.size == 0 && in.flags == 0 && in.nblocks == 0);
    k.ino = in.ino; k.type = MFS_T_INLINE; k.offset = 0; len = 1;
    r = mfs_tree_get(G.tree_root, &k, got, &len);
    CHECK(r == -MFS_ENOENT);
    k.type = MFS_T_INDIRECT; len = 256;
    r = mfs_tree_get(G.tree_root, &k, got, &len);
    CHECK(r == -MFS_ENOENT);
    G.fds[fd].pos = 0;
    CHECK(mfs_write(fd, expect, 64) == 64);
    CHECK(mfs_get_inode(G.fds[fd].ino, &in, G.tree_root) == 0);
    CHECK(in.size == 64 && (in.flags & MFS_F_INLINE));
    CHECK(mfs_close(fd) == 0);
    printf("Test 13 PASS: inline/block conversion, holes and truncate\n");
    return 0;
}

static unsigned int constant_hash(const char* name, int len)
{
    (void)name; (void)len; return 0;
}

static int test_hash_collisions(void)
{
    char path[64];
    unsigned int i, count, ino, dir_ino;
    int fd;
    mfs_hash_name_hook = constant_hash;
    CHECK(mfs_mkdir("/hash") == 0);
    CHECK(mfs_resolve("/hash", &dir_ino, G.tree_root) == 0);
    for (i = 0; i < 1024; i++) {
        snprintf(path, sizeof(path), "/hash/h%04u", i);
        {
            int cr = create_file(path);
            if (cr) {
                unsigned int hino = 0, cino = 0;
                struct mfs_inode hin;
                int hr = mfs_resolve("/hash", &hino, G.tree_root);
                printf("collision create failed at %u path=%s r=%d root=%u next=%u hash=%d/%u stat3=%d dir=%d child=%d\n",
                       i, path, cr, G.tree_root, G.next_ino, hr, hino,
                       mfs_get_inode(3, &hin, G.tree_root),
                       mfs_dir_lookup(1, "hash", 4, &cino, G.tree_root),
                       mfs_dir_lookup(2, "h0000", 5, &cino, G.tree_root));
                mfs_hash_name_hook = 0; return 1;
            }
        }
    }
    CHECK(create_file("/hash/overflow") == -MFS_ENOSPC);
    for (i = 0; i < 8; i++) {
        snprintf(path, sizeof(path), "/hash/h%04u", i * 127u);
        CHECK(mfs_unlink(path) == 0);
        CHECK(mfs_resolve(path, &ino, G.tree_root) == -MFS_ENOENT);
    }
    for (i = 0; i < 8; i++) {
        snprintf(path, sizeof(path), "/hash/r%u", i);
        CHECK(create_file(path) == 0);
        CHECK(mfs_resolve(path, &ino, G.tree_root) == 0);
    }
    CHECK(mfs_dir_count(dir_ino, &count, G.tree_root) == 0);
    CHECK(count == 1024);
    fd = mfs_open("/hash/h0001", MFS_O_RDONLY);
    CHECK(fd >= 0); CHECK(mfs_close(fd) == 0);
    mfs_hash_name_hook = 0;
    printf("Test 14 PASS: 1024 collisions, ENOSPC and slot reuse\n");
    return 0;
}

static int original_index(const char* name, unsigned int len)
{
    unsigned int i;
    char n[16];
    for (i = 0; i < 20; i++) {
        snprintf(n, sizeof(n), "f%02u", i);
        if (strlen(n) == len && !memcmp(n, name, len)) return (int)i;
    }
    return -1;
}

static int test_readdir_cursor(void)
{
    unsigned char buf[53];
    unsigned int seen = 0, cookie = 0, rounds = 0;
    char path[64], temp[64];
    int dfd, r, i;
    temp[0] = 0;
    CHECK(mfs_mkdir("/d") == 0);
    for (i = 0; i < 20; i++) {
        snprintf(path, sizeof(path), "/d/f%02d", i);
        CHECK(create_file(path) == 0);
    }
    dfd = mfs_open("/d", MFS_O_RDONLY);
    CHECK(dfd >= 0);
    while (rounds++ < 100) {
        unsigned int off = 0, last_cookie = cookie;
        r = mfs_readdir(dfd, buf, sizeof(buf), cookie);
        CHECK(r >= 0);
        if (!r) break;
        while (off < (unsigned int)r) {
            struct mfs_dirent_out* o = (struct mfs_dirent_out*)(buf + off);
            int idx;
            CHECK(o->rec_len >= 12 && off + o->rec_len <= (unsigned int)r);
            CHECK(o->rec_len == ((12u + o->name_len + 3u) & ~3u));
            idx = original_index(o->name, o->name_len);
            if (idx >= 0) {
                CHECK(!(seen & (1u << idx)));
                seen |= 1u << idx;
            }
            cookie = o->cookie;
            off += o->rec_len;
        }
        CHECK(off == (unsigned int)r && cookie != last_cookie);
        if (temp[0]) CHECK(mfs_unlink(temp) == 0);
        snprintf(temp, sizeof(temp), "/d/temp%02u", rounds);
        CHECK(create_file(temp) == 0);
    }
    CHECK(rounds < 100 && seen == 0xFFFFFu);
    if (temp[0]) CHECK(mfs_unlink(temp) == 0);
    CHECK(mfs_readdir(dfd, buf, sizeof(buf), cookie) == 0);
    CHECK(mfs_close(dfd) == 0);
    printf("Test 15 PASS: chunked readdir with concurrent insert/delete\n");
    return 0;
}

static int test_rename_and_errors(void)
{
    int fd;
    unsigned int ino;
    CHECK(mfs_mkdir("/a") == 0);
    CHECK(mfs_mkdir("/a/sub") == 0);
    CHECK(create_file("/a/sub/file") == 0);
    CHECK(mfs_rename("/a/sub/file", "/a/file") == 0);
    CHECK(mfs_resolve("/a/sub/file", &ino, G.tree_root) == -MFS_ENOENT);
    CHECK(mfs_resolve("/a/file", &ino, G.tree_root) == 0);
    CHECK(mfs_rename("/a", "/a/sub/moved") == -MFS_EINVAL);
    CHECK(mfs_rmdir("/a/sub") == 0);
    fd = mfs_open("/a/file", MFS_O_RDWR);
    CHECK(fd >= 0);
    CHECK(mfs_unlink("/a/file") == -MFS_EBUSY);
    CHECK(mfs_close(fd) == 0);
    CHECK(mfs_unlink("/a/file") == 0);
    CHECK(mfs_rmdir("/a") == 0);
    printf("rename/directory error tests PASS\n");
    return 0;
}

int main(void)
{
    CHECK(setup_memfs() == 0);
    if (test_inline_blocks() || test_hash_collisions() ||
        test_readdir_cursor() || test_rename_and_errors()) return 1;
    printf("OPS TESTS PASS\n");
    teardown_memfs();
    return 0;
}