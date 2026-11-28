/* mfs/mfs_ops.c - 路径、inode、文件数据、目录与公开 API。
 * 本文件在既有 mfs_base.c/mfs_tree.c 上续写；所有树修改走 COW，
 * 持久化由 mfs_log.c 的同一次提交负责。 */
#include "mfs_int.h"

#define MFS_TYPE_MODE(m) ((m) & 0xF000u)
#define MFS_RW_FLAGS (MFS_O_CREAT | MFS_O_TRUNC | MFS_O_EXCL)
#define MFS_MAX_U32 0xFFFFFFFFu

static int writable(void)
{
    return (G.mounted && !G.degraded_ro) ? 0 : -MFS_EROFS;
}

static int validate_write_result(void)
{
    return G.degraded_ro ? -MFS_EROFS : 0;
}

static int check_component(const char* s, unsigned int n)
{
    if (n == 0 || n > MFS_NAME_MAX) return -MFS_ENAMETOOLONG;
    if ((n == 1 && s[0] == '.') ||
        (n == 2 && s[0] == '.' && s[1] == '.')) return -MFS_EINVAL;
    return 0;
}

int mfs_path_ok(const char* path)
{
    unsigned int i = 0, start = 1, n;
    if (!path || path[0] != '/') return -MFS_EINVAL;
    while (path[i] && i <= MFS_PATH_MAX) i++;
    if (i > MFS_PATH_MAX || path[i]) return -MFS_ENAMETOOLONG;
    if (i == 1) return 0;
    if (path[i - 1] == '/') return -MFS_EINVAL;
    while (start < i) {
        n = start;
        while (n < i && path[n] != '/') n++;
        if (check_component(path + start, n - start)) return -MFS_ENAMETOOLONG;
        start = n + 1;
    }
    return 0;
}

int mfs_get_inode(unsigned int ino, struct mfs_inode* out, unsigned int root)
{
    struct mfs_key k;
    unsigned int len = sizeof(*out);
    int r;
    if (!ino || !out) return -MFS_EINVAL;
    k.ino = ino; k.type = MFS_T_STAT; k.offset = 0;
    r = mfs_tree_get(root, &k, out, &len);
    if (r) return r;
    if (len != sizeof(*out) || out->ino != ino ||
        (MFS_TYPE_MODE(out->mode) != MFS_S_IFREG &&
         MFS_TYPE_MODE(out->mode) != MFS_S_IFDIR) ||
        (out->flags & ~MFS_F_INLINE)) return -MFS_EUCLEAN;
    return 0;
}

int mfs_put_inode(unsigned int ino, const struct mfs_inode* in)
{
    struct mfs_key k;
    struct mfs_inode copy;
    if (!in || ino != in->ino) return -MFS_EINVAL;
    copy = *in;
    copy.snapshot_id = G.cno + 1u;
    k.ino = ino; k.type = MFS_T_STAT; k.offset = 0;
    return mfs_tree_upsert(&G.tree_root, &k, &copy, sizeof(copy));
}

int mfs_new_ino(void)
{
    if (!G.next_ino || G.next_ino == MFS_MAX_U32) return -MFS_ENOSPC;
    return (int)G.next_ino++;
}

/* 目录项哈希冲突回调。 */
struct dir_scan_ctx {
    const char* name;
    unsigned int name_len;
    unsigned char used[MFS_HASH_GMAX];
    int found;
    unsigned int child;
    unsigned char file_type;
    struct mfs_key key;
};

static int dir_scan_cb(const struct mfs_key* k, const void* body,
                       unsigned int blen, void* vctx)
{
    struct dir_scan_ctx* c = (struct dir_scan_ctx*)vctx;
    const struct mfs_dirent* d = (const struct mfs_dirent*)body;
    unsigned int g = k->offset & (MFS_HASH_GMAX - 1u);
    if (g < MFS_HASH_GMAX) c->used[g] = 1;
    if (blen < 6u || d->name_len == 0 ||
        blen != 6u + (unsigned int)d->name_len ||
        (d->file_type != 1 && d->file_type != 2)) return -MFS_EUCLEAN;
    if (d->name_len == c->name_len && !memcmp(d->name, c->name, c->name_len)) {
        c->found = 1;
        c->child = d->ino;
        c->file_type = d->file_type;
        c->key = *k;
    }
    return 0;
}

static int dir_scan(unsigned int dir, const char* name, unsigned int len,
                    unsigned int root, struct dir_scan_ctx* out)
{
    unsigned int h = mfs_hash_name(name, (int)len);
    unsigned int lo = h << MFS_HASH_SHIFT;
    memset(out, 0, sizeof(*out));
    out->name = name; out->name_len = len;
    return mfs_tree_range(root, dir, MFS_T_DIRENT, lo,
                          lo + MFS_HASH_GMAX - 1u, dir_scan_cb, out);
}

int mfs_dir_lookup(unsigned int dir, const char* name, int name_len,
                   unsigned int* child, unsigned int root)
{
    struct dir_scan_ctx c;
    int r;
    if (!name || name_len <= 0 || name_len > (int)MFS_NAME_MAX || !child)
        return -MFS_EINVAL;
    r = dir_scan(dir, name, (unsigned int)name_len, root, &c);
    if (r) return r;
    if (!c.found) return -MFS_ENOENT;
    *child = c.child;
    return 0;
}

int mfs_dir_insert(unsigned int dir, const char* name, int name_len,
                   unsigned int child, unsigned char ftype)
{
    struct dir_scan_ctx c;
    struct mfs_dirent d;
    struct mfs_inode parent;
    struct mfs_key k;
    unsigned int h, g;
    int r;
    if (!name || name_len <= 0 || name_len > (int)MFS_NAME_MAX ||
        !child || (ftype != 1 && ftype != 2)) return -MFS_EINVAL;
    r = mfs_get_inode(dir, &parent, G.tree_root);
    if (r) return r;
    if (MFS_TYPE_MODE(parent.mode) != MFS_S_IFDIR) return -MFS_ENOTDIR;
    r = dir_scan(dir, name, (unsigned int)name_len, G.tree_root, &c);
    if (r) return r;
    if (c.found) return -MFS_EEXIST;
    for (g = 0; g < MFS_HASH_GMAX && c.used[g]; g++) { }
    if (g == MFS_HASH_GMAX) return -MFS_ENOSPC;
    h = mfs_hash_name(name, name_len);
    memset(&d, 0, sizeof(d));
    d.ino = child; d.file_type = ftype; d.name_len = (unsigned char)name_len;
    memcpy(d.name, name, (unsigned int)name_len);
    k.ino = dir; k.type = MFS_T_DIRENT;
    k.offset = (h << MFS_HASH_SHIFT) | g;
    r = mfs_tree_upsert(&G.tree_root, &k, &d, 6u + (unsigned int)name_len);
    if (r) return r;
    parent.size++;
    return mfs_put_inode(dir, &parent);
}

int mfs_dir_remove(unsigned int dir, const char* name, int name_len)
{
    struct dir_scan_ctx c;
    struct mfs_inode parent;
    struct mfs_key k;
    int r;
    r = mfs_get_inode(dir, &parent, G.tree_root);
    if (r) return r;
    if (MFS_TYPE_MODE(parent.mode) != MFS_S_IFDIR) return -MFS_ENOTDIR;
    r = dir_scan(dir, name, (unsigned int)name_len, G.tree_root, &c);
    if (r) return r;
    if (!c.found) return -MFS_ENOENT;
    k = c.key;
    r = mfs_tree_delete(&G.tree_root, &k);
    if (r) return r;
    if (!parent.size) return -MFS_EUCLEAN;
    parent.size--;
    return mfs_put_inode(dir, &parent);
}



struct count_ctx { unsigned int n; };
static int count_cb(const struct mfs_key* k, const void* body,
                    unsigned int blen, void* vctx)
{
    struct count_ctx* c = (struct count_ctx*)vctx;
    const struct mfs_dirent* d = (const struct mfs_dirent*)body;
    (void)k;
    if (blen < 6u || blen != 6u + d->name_len || !d->name_len)
        return -MFS_EUCLEAN;
    c->n++;
    return 0;
}

int mfs_dir_count(unsigned int dir, unsigned int* cnt, unsigned int root)
{
    struct count_ctx c;
    int r;
    if (!cnt) return -MFS_EINVAL;
    c.n = 0;
    r = mfs_tree_range(root, dir, MFS_T_DIRENT, 0, MFS_MAX_U32, count_cb, &c);
    if (!r) *cnt = c.n;
    return r;
}

static int next_component(const char* path, unsigned int path_len,
                          unsigned int* cursor, const char** name,
                          unsigned int* name_len)
{
    unsigned int start = *cursor, end;
    while (start < path_len && path[start] == '/') start++;
    if (start >= path_len) return 1;
    end = start;
    while (end < path_len && path[end] != '/') end++;
    *name = path + start; *name_len = end - start; *cursor = end + 1;
    return check_component(*name, *name_len);
}

int mfs_resolve(const char* path, unsigned int* ino, unsigned int root)
{
    unsigned int len = 0, cur = 1, ino_now = MFS_ROOT_INO;
    const char* name;
    unsigned int nlen;
    int r;
    if (!ino) return -MFS_EINVAL;
    r = mfs_path_ok(path);
    if (r) return r;
    while (path[len]) len++;
    if (len == 1) { *ino = MFS_ROOT_INO; return 0; }
    for (;;) {
        struct mfs_inode parent;
        r = next_component(path, len, &cur, &name, &nlen);
        if (r == 1) break;
        if (r) return r;
        r = mfs_get_inode(ino_now, &parent, root);
        if (r) return r;
        if (MFS_TYPE_MODE(parent.mode) != MFS_S_IFDIR) return -MFS_ENOTDIR;
        r = mfs_dir_lookup(ino_now, name, (int)nlen, &ino_now, root);
        if (r) return r;
    }
    *ino = ino_now;
    return 0;
}

int mfs_resolve_parent(const char* path, unsigned int* parent,
                       char* name_out, unsigned int root)
{
    unsigned int len = 0, cur = 1, ino_now = MFS_ROOT_INO;
    const char* name = 0;
    unsigned int nlen = 0;
    int r;
    if (!parent || !name_out) return -MFS_EINVAL;
    r = mfs_path_ok(path);
    if (r) return r;
    while (path[len]) len++;
    if (len == 1) return -MFS_EBUSY;
    for (;;) {
        unsigned int saved = cur;
        struct mfs_inode pin;
        unsigned int child;
        r = next_component(path, len, &cur, &name, &nlen);
        if (r == 1) break;
        if (r) return r;
        r = mfs_get_inode(ino_now, &pin, root);
        if (r) return r;
        if (MFS_TYPE_MODE(pin.mode) != MFS_S_IFDIR) return -MFS_ENOTDIR;
        r = mfs_dir_lookup(ino_now, name, (int)nlen, &child, root);
        if (r == -MFS_ENOENT) {
            if (cur <= len) return -MFS_ENOENT;
            *parent = ino_now;
            memcpy(name_out, name, nlen); name_out[nlen] = 0;
            return 0;
        }
        if (r) return r;
        if (cur > len) {
            *parent = ino_now;
            memcpy(name_out, name, nlen); name_out[nlen] = 0;
            return 0;
        }
        ino_now = child;
        (void)saved;
    }
    return -MFS_EINVAL;
}

/* ---------------- 文件数据 ---------------- */
static int ind_get(unsigned int ino, unsigned int group, unsigned int root,
                   unsigned int ptrs[MFS_IND_PTRS])
{
    struct mfs_key k;
    unsigned int len = MFS_IND_PTRS * sizeof(unsigned int);
    int r;
    k.ino = ino; k.type = MFS_T_INDIRECT; k.offset = group;
    r = mfs_tree_get(root, &k, ptrs, &len);
    if (r == -MFS_ENOENT) {
        memset(ptrs, 0, MFS_IND_PTRS * sizeof(unsigned int));
        return 0;
    }
    if (r) return r;
    if (len != MFS_IND_PTRS * sizeof(unsigned int)) return -MFS_EUCLEAN;
    return 0;
}

static int ind_put(unsigned int ino, unsigned int group,
                   const unsigned int ptrs[MFS_IND_PTRS])
{
    struct mfs_key k;
    unsigned int i;
    int nonempty = 0, r;
    k.ino = ino; k.type = MFS_T_INDIRECT; k.offset = group;
    for (i = 0; i < MFS_IND_PTRS; i++) if (ptrs[i]) { nonempty = 1; break; }
    if (nonempty) {
        r = mfs_tree_upsert(&G.tree_root, &k, ptrs,
                            MFS_IND_PTRS * sizeof(unsigned int));
    } else {
        r = mfs_tree_delete(&G.tree_root, &k);
        if (r == -MFS_ENOENT) r = 0;
    }
    return r;
}

int mfs_read_file(unsigned int ino, unsigned int off, void* buf,
                  unsigned int len, unsigned int root)
{
    struct mfs_inode in;
    unsigned char* out = (unsigned char*)buf;
    unsigned int done = 0;
    int r;
    if ((!buf && len) || off > MFS_MAX_U32 - len) return -MFS_EINVAL;
    r = mfs_get_inode(ino, &in, root);
    if (r) return r;
    if (MFS_TYPE_MODE(in.mode) != MFS_S_IFREG) return -MFS_EISDIR;
    if (off >= in.size || !len) return 0;
    if (len > in.size - off) len = in.size - off;
    if (in.flags & MFS_F_INLINE) {
        unsigned char data[2048];
        struct mfs_key k;
        unsigned int got = sizeof(data);
        if (in.size > G.sb.inline_max || in.size > sizeof(data)) return -MFS_EUCLEAN;
        k.ino = ino; k.type = MFS_T_INLINE; k.offset = 0;
        r = mfs_tree_get(root, &k, data, &got);
        if (r) return r;
        if (got != in.size) return -MFS_EUCLEAN;
        memcpy(out, data + off, len);
        return (int)len;
    }
    while (done < len) {
        unsigned int pos = off + done;
        unsigned int bn = pos / MFS_BLOCK_SIZE;
        unsigned int boff = pos % MFS_BLOCK_SIZE;
        unsigned int n = MFS_BLOCK_SIZE - boff;
        unsigned int ptrs[MFS_IND_PTRS];
        unsigned char blk[MFS_BLOCK_SIZE];
        if (n > len - done) n = len - done;
        r = ind_get(ino, bn / MFS_IND_PTRS, root, ptrs);
        if (r) return r;
        if (ptrs[bn % MFS_IND_PTRS]) {
            r = mfs_read_data(ptrs[bn % MFS_IND_PTRS], blk);
            if (r) return r;
            memcpy(out + done, blk + boff, n);
        } else memset(out + done, 0, n);
        done += n;
    }
    return (int)done;
}

static int write_blocks(struct mfs_inode* in, unsigned int off,
                        const void* buf, unsigned int len)
{
    const unsigned char* src = (const unsigned char*)buf;
    unsigned int done = 0;
    int r;
    while (done < len) {
        unsigned int pos = off + done;
        unsigned int bn = pos / MFS_BLOCK_SIZE;
        unsigned int group = bn / MFS_IND_PTRS;
        unsigned int slot = bn % MFS_IND_PTRS;
        unsigned int boff = pos % MFS_BLOCK_SIZE;
        unsigned int n = MFS_BLOCK_SIZE - boff;
        unsigned int ptrs[MFS_IND_PTRS];
        unsigned char blk[MFS_BLOCK_SIZE];
        unsigned int old_l, new_l;
        if (n > len - done) n = len - done;
        r = ind_get(in->ino, group, G.tree_root, ptrs);
        if (r) return r;
        old_l = ptrs[slot];
        if (old_l) {
            r = mfs_read_data(old_l, blk);
            if (r) return r;
            /* 过去 EOF 之后是逻辑空洞，即使旧块含有历史尾部字节也清零。 */
            {
                unsigned int block_start = bn * MFS_BLOCK_SIZE;
                unsigned int valid = in->size > block_start ?
                    in->size - block_start : 0;
                if (valid > MFS_BLOCK_SIZE) valid = MFS_BLOCK_SIZE;
                if (valid < MFS_BLOCK_SIZE) memset(blk + valid, 0, MFS_BLOCK_SIZE - valid);
            }
        } else memset(blk, 0, sizeof(blk));
        memcpy(blk + boff, src + done, n);
        new_l = mfs_node_write_new(blk);
        if (!new_l) return -MFS_ENOSPC;
        ptrs[slot] = new_l;
        r = ind_put(in->ino, group, ptrs);
        if (r) return r;
        if (!old_l) in->nblocks++;
        done += n;
    }
    return 0;
}

static int write_inline(struct mfs_inode* in, unsigned int off,
                        const void* buf, unsigned int len, unsigned int end)
{
    unsigned char data[2048];
    struct mfs_key k;
    int r;
    if (end > G.sb.inline_max || end > sizeof(data)) return -MFS_EFBIG;
    memset(data, 0, end);
    if (in->size) {
        r = mfs_read_file(in->ino, 0, data, in->size, G.tree_root);
        if (r < 0 || (unsigned int)r != in->size) return r < 0 ? r : -MFS_EUCLEAN;
    }
    memcpy(data + off, buf, len);
    k.ino = in->ino; k.type = MFS_T_INLINE; k.offset = 0;
    r = mfs_tree_upsert(&G.tree_root, &k, data, end);
    if (r) return r;
    in->size = end; in->flags |= MFS_F_INLINE; in->nblocks = 0;
    return mfs_put_inode(in->ino, in);
}

int mfs_write_file(unsigned int ino, unsigned int off, const void* buf,
                   unsigned int len)
{
    struct mfs_inode in;
    unsigned int end;
    int r;
    if ((!buf && len) || off > MFS_MAX_U32 - len) return -MFS_EFBIG;
    if (!len) return 0;
    r = writable();
    if (r) return r;
    r = mfs_get_inode(ino, &in, G.tree_root);
    if (r) return r;
    if (MFS_TYPE_MODE(in.mode) != MFS_S_IFREG) return -MFS_EISDIR;
    end = off + len;
    if (end < in.size) end = in.size;
    if (end <= G.sb.inline_max &&
        (!in.size || (in.flags & MFS_F_INLINE)))
        return write_inline(&in, off, buf, len, end);
    /* 内联转块：先保留旧数据，再删除 INLINE，之后应用本次写入。 */
    if (in.flags & MFS_F_INLINE) {
        unsigned char old[2048];
        struct mfs_key k;
        unsigned int old_size = in.size;
        if (old_size > sizeof(old)) return -MFS_EUCLEAN;
        r = mfs_read_file(ino, 0, old, old_size, G.tree_root);
        if (r < 0 || (unsigned int)r != old_size) return r < 0 ? r : -MFS_EUCLEAN;
        k.ino = ino; k.type = MFS_T_INLINE; k.offset = 0;
        r = mfs_tree_delete(&G.tree_root, &k);
        if (r) return r;
        in.flags &= ~MFS_F_INLINE; in.nblocks = 0;
        if (old_size) {
            r = write_blocks(&in, 0, old, old_size);
            if (r) return r;
        }
    }
    r = write_blocks(&in, off, buf, len);
    if (r) return r;
    in.size = end;
    return mfs_put_inode(ino, &in);
}

struct key_list { struct mfs_key* v; unsigned int n, cap; };
static int key_collect_cb(const struct mfs_key* k, const void* body,
                          unsigned int blen, void* vctx)
{
    struct key_list* c = (struct key_list*)vctx;
    struct mfs_key* p;
    unsigned int nc;
    (void)body; (void)blen;
    if (c->n == c->cap) {
        nc = c->cap ? c->cap * 2u : 16u;
        p = (struct mfs_key*)realloc(c->v, nc * sizeof(struct mfs_key));
        if (!p) return -MFS_ENOMEM;
        c->v = p; c->cap = nc;
    }
    c->v[c->n++] = *k;
    return 0;
}

int mfs_delete_all_data(unsigned int ino)
{
    struct key_list c;
    unsigned int i;
    int r = 0;
    memset(&c, 0, sizeof(c));
    r = mfs_tree_range(G.tree_root, ino, MFS_T_INLINE, 0, MFS_MAX_U32,
                       key_collect_cb, &c);
    if (!r) r = mfs_tree_range(G.tree_root, ino, MFS_T_INDIRECT, 0,
                               MFS_MAX_U32, key_collect_cb, &c);
    for (i = 0; i < c.n && !r; i++) r = mfs_tree_delete(&G.tree_root, &c.v[i]);
    free(c.v);
    return r;
}

/* ---------------- inode 创建与截断 ---------------- */
static int create_node(unsigned int parent, const char* name,
                       unsigned int mode, unsigned int* out_ino)
{
    struct mfs_inode in, pin;
    struct mfs_key k;
    int ino, r;
    r = mfs_get_inode(parent, &pin, G.tree_root);
    if (r) return r;
    if (MFS_TYPE_MODE(pin.mode) != MFS_S_IFDIR) return -MFS_ENOTDIR;
    ino = mfs_new_ino();
    if (ino < 0) return ino;
    memset(&in, 0, sizeof(in));
    in.ino = (unsigned int)ino; in.mode = mode;
    k.ino = in.ino; k.type = MFS_T_STAT; k.offset = 0;
    r = mfs_tree_upsert(&G.tree_root, &k, &in, sizeof(in));
    if (r) return r;
    r = mfs_dir_insert(parent, name, (int)strlen(name), in.ino,
                       MFS_TYPE_MODE(mode) == MFS_S_IFDIR ? 2 : 1);
    if (r) {
        int saved = r;
        /* DIRENT 未建立时撤销 STAT；ino 按规范不回收。 */
        if (mfs_tree_delete(&G.tree_root, &k)) return -MFS_EUCLEAN;
        return saved;
    }
    if (out_ino) *out_ino = in.ino;
    return 0;
}

static int truncate_inode(struct mfs_inode* in, unsigned int new_size)
{
    struct mfs_key k;
    int r;
    if (in->size == new_size) return 0;
    if (!new_size) {
        r = mfs_delete_all_data(in->ino);
        if (r) return r;
        in->size = 0; in->flags = 0; in->nblocks = 0;
        return mfs_put_inode(in->ino, in);
    }
    if (in->flags & MFS_F_INLINE) {
        unsigned char data[2048];
        unsigned int old_size = in->size;
        if (new_size > G.sb.inline_max || old_size > sizeof(data)) return -MFS_EUCLEAN;
        memset(data, 0, new_size);
        if (old_size) {
            r = mfs_read_file(in->ino, 0, data, old_size, G.tree_root);
            if (r < 0 || (unsigned int)r != old_size) return r < 0 ? r : -MFS_EUCLEAN;
        }
        k.ino = in->ino; k.type = MFS_T_INLINE; k.offset = 0;
        r = mfs_tree_upsert(&G.tree_root, &k, data, new_size);
        if (r) return r;
        in->size = new_size;
        return mfs_put_inode(in->ino, in);
    }
    if (new_size > in->size) {
        in->size = new_size;             /* 块形式向后扩展只产生空洞。 */
        return mfs_put_inode(in->ino, in);
    }
    /* 块形式缩小：删除越界指针，并保持块形式。 */
    {
        struct key_list groups;
        unsigned int need = (new_size - 1u) / MFS_BLOCK_SIZE + 1u;
        unsigned int i, j, total = 0;
        memset(&groups, 0, sizeof(groups));
        r = mfs_tree_range(G.tree_root, in->ino, MFS_T_INDIRECT, 0,
                           MFS_MAX_U32, key_collect_cb, &groups);
        for (i = 0; i < groups.n && !r; i++) {
            unsigned int ptrs[MFS_IND_PTRS];
            unsigned int group = groups.v[i].offset;
            r = ind_get(in->ino, group, G.tree_root, ptrs);
            if (r) break;
            for (j = 0; j < MFS_IND_PTRS; j++) {
                if (group * MFS_IND_PTRS + j >= need) ptrs[j] = 0;
                if (ptrs[j]) total++;
            }
            r = ind_put(in->ino, group, ptrs);
        }
        free(groups.v);
        if (r) return r;
        /* 截断位于块内时清掉新 EOF 后面的旧字节，保证再次扩展读出 0。 */
        if (new_size % MFS_BLOCK_SIZE) {
            unsigned int bn = (new_size - 1u) / MFS_BLOCK_SIZE;
            unsigned int ptrs[MFS_IND_PTRS];
            unsigned int slot = bn % MFS_IND_PTRS;
            r = ind_get(in->ino, bn / MFS_IND_PTRS, G.tree_root, ptrs);
            if (r) return r;
            if (ptrs[slot]) {
                unsigned char blk[MFS_BLOCK_SIZE];
                unsigned int nl;
                r = mfs_read_data(ptrs[slot], blk);
                if (r) return r;
                memset(blk + new_size % MFS_BLOCK_SIZE, 0,
                       MFS_BLOCK_SIZE - new_size % MFS_BLOCK_SIZE);
                nl = mfs_node_write_new(blk);
                if (!nl) return -MFS_ENOSPC;
                ptrs[slot] = nl;
                r = ind_put(in->ino, bn / MFS_IND_PTRS, ptrs);
                if (r) return r;
            }
        }
        in->size = new_size; in->nblocks = total;
        return mfs_put_inode(in->ino, in);
    }
}

/* ---------------- fd 与公开文件 API ---------------- */
int mfs_is_open(unsigned int ino)
{
    unsigned int i;
    for (i = 0; i < MFS_MAX_FD; i++)
        if (G.fds[i].used && G.fds[i].ino == ino) return 1;
    return 0;
}

static int fd_alloc(void)
{
    unsigned int i;
    for (i = 0; i < MFS_MAX_FD; i++) if (!G.fds[i].used) return (int)i;
    return -MFS_EMFILE;
}

static int open_at_root(const char* path, int flags, unsigned int root, int snapshot)
{
    struct mfs_inode in;
    unsigned int ino = 0;
    int fd, r, access = flags & 3;
    if (access > MFS_O_RDWR ||
        (flags & ~(3 | MFS_O_CREAT | MFS_O_TRUNC | MFS_O_APPEND | MFS_O_EXCL)))
        return -MFS_EINVAL;
    if (snapshot && (access != MFS_O_RDONLY ||
        (flags & (MFS_O_CREAT | MFS_O_TRUNC)))) return -MFS_EROFS;
    r = mfs_resolve(path, &ino, root);
    if (r == -MFS_ENOENT && (flags & MFS_O_CREAT) && !snapshot) {
        unsigned int parent;
        char name[MFS_NAME_MAX + 1];
        r = writable();
        if (r) return r;
        r = mfs_resolve_parent(path, &parent, name, root);
        if (r) return r;
        r = create_node(parent, name, MFS_S_IFREG | 0666u, &ino);
        if (r) return r;
    } else if (r) return r;
    else if ((flags & (MFS_O_CREAT | MFS_O_EXCL)) ==
             (MFS_O_CREAT | MFS_O_EXCL)) return -MFS_EEXIST;
    if (!snapshot) root = G.tree_root; /* 创建或截断会 COW 更新当前根。 */
    r = mfs_get_inode(ino, &in, root);
    if (r) return r;
    if (MFS_TYPE_MODE(in.mode) == MFS_S_IFDIR && access != MFS_O_RDONLY)
        return -MFS_EISDIR;
    if ((flags & MFS_O_TRUNC) && !snapshot) {
        r = writable();
        if (r) return r;
        if (MFS_TYPE_MODE(in.mode) != MFS_S_IFREG) return -MFS_EISDIR;
        r = truncate_inode(&in, 0);
        if (r) return r;
    }
    fd = fd_alloc();
    if (fd < 0) return fd;
    G.fds[fd].used = 1; G.fds[fd].ino = ino; G.fds[fd].flags = flags;
    G.fds[fd].pos = (flags & MFS_O_APPEND) ? in.size : 0;
    G.fds[fd].snap_root = snapshot ? root : 0; G.fds[fd].ro = snapshot;
    if (!snapshot && (flags & (MFS_O_CREAT | MFS_O_TRUNC))) {
        r = mfs_maybe_commit();
        if (r) { mfs_close(fd); return r; }
    }
    return fd;
}

int mfs_open(const char* path, int flags)
{
    if (!G.mounted) return -MFS_EINVAL;
    return open_at_root(path, flags, G.tree_root, 0);
}

int mfs_open_snapshot(unsigned int snapshot_id, const char* path)
{
    unsigned int i;
    if (!G.mounted) return -MFS_EINVAL;
    for (i = 0; i < G.snap_count; i++)
        if (G.snaps[i].cno == snapshot_id)
            return open_at_root(path, MFS_O_RDONLY, G.snaps[i].tree_root, 1);
    return -MFS_ENOENT;
}

int mfs_read(int fd, void* buf, unsigned int count)
{
    mfs_fd* f;
    unsigned int root;
    int r;
    if (fd < 0 || fd >= (int)MFS_MAX_FD || !G.fds[fd].used) return -MFS_EBADF;
    if ((!buf && count) || count > MFS_MAX_RW) return -MFS_EINVAL;
    f = &G.fds[fd];
    if ((f->flags & 3) == MFS_O_WRONLY) return -MFS_EBADF;
    root = f->snap_root ? f->snap_root : G.tree_root;
    r = mfs_read_file(f->ino, f->pos, buf, count, root);
    if (r > 0) f->pos += (unsigned int)r;
    return r;
}

int mfs_write(int fd, const void* buf, unsigned int count)
{
    mfs_fd* f;
    struct mfs_inode in;
    int r;
    if (fd < 0 || fd >= (int)MFS_MAX_FD || !G.fds[fd].used) return -MFS_EBADF;
    if ((!buf && count) || count > MFS_MAX_RW) return -MFS_EINVAL;
    f = &G.fds[fd];
    if (f->ro) return -MFS_EROFS;
    if ((f->flags & 3) == MFS_O_RDONLY) return -MFS_EBADF;
    if (f->flags & MFS_O_APPEND) {
        r = mfs_get_inode(f->ino, &in, G.tree_root);
        if (r) return r;
        f->pos = in.size;
    }
    r = mfs_write_file(f->ino, f->pos, buf, count);
    if (r >= 0) {
        f->pos += count;
        r = mfs_maybe_commit();
        if (r) return r;
    }
    return r < 0 ? r : (int)count;
}

int mfs_close(int fd)
{
    if (fd < 0 || fd >= (int)MFS_MAX_FD || !G.fds[fd].used) return -MFS_EBADF;
    memset(&G.fds[fd], 0, sizeof(G.fds[fd]));
    return 0;
}

int mfs_truncate(int fd, unsigned int size)
{
    struct mfs_inode in;
    int r;
    if (fd < 0 || fd >= (int)MFS_MAX_FD || !G.fds[fd].used) return -MFS_EBADF;
    if (G.fds[fd].ro) return -MFS_EROFS;
    if ((G.fds[fd].flags & 3) == MFS_O_RDONLY) return -MFS_EBADF;
    r = writable();
    if (r) return r;
    r = mfs_get_inode(G.fds[fd].ino, &in, G.tree_root);
    if (r) return r;
    if (MFS_TYPE_MODE(in.mode) != MFS_S_IFREG) return -MFS_EISDIR;
    r = truncate_inode(&in, size);
    return r ? r : mfs_maybe_commit();
}

int mfs_stat(const char* path, struct mfs_stat* out)
{
    struct mfs_inode in;
    unsigned int ino;
    int r;
    if (!G.mounted || !out) return -MFS_EINVAL;
    r = mfs_resolve(path, &ino, G.tree_root);
    if (r) return r;
    r = mfs_get_inode(ino, &in, G.tree_root);
    if (r) return r;
    memset(out, 0, sizeof(*out));
    out->ino = in.ino; out->mode = in.mode; out->size = in.size;
    out->snapshot_id = in.snapshot_id; out->nblocks = in.nblocks;
    return 0;
}

/* ---------------- 目录公开 API ---------------- */
int mfs_mkdir(const char* path)
{
    unsigned int parent, ino;
    char name[MFS_NAME_MAX + 1];
    int r = writable();
    if (r) return r;
    r = mfs_resolve(path, &ino, G.tree_root);
    if (r == 0) return -MFS_EEXIST;
    if (r != -MFS_ENOENT) return r;
    r = mfs_resolve_parent(path, &parent, name, G.tree_root);
    if (r) return r;
    r = create_node(parent, name, MFS_S_IFDIR | 0755u, &ino);
    return r ? r : mfs_maybe_commit();
}

int mfs_unlink(const char* path)
{
    unsigned int ino, parent;
    struct mfs_inode in;
    char name[MFS_NAME_MAX + 1];
    int r = writable();
    if (r) return r;
    r = mfs_resolve(path, &ino, G.tree_root);
    if (r) return r;
    r = mfs_get_inode(ino, &in, G.tree_root);
    if (r) return r;
    if (MFS_TYPE_MODE(in.mode) == MFS_S_IFDIR) return -MFS_EISDIR;
    if (mfs_is_open(ino)) return -MFS_EBUSY;
    r = mfs_resolve_parent(path, &parent, name, G.tree_root);
    if (r) return r;
    r = mfs_dir_remove(parent, name, (int)strlen(name));
    if (r) return r;
    r = mfs_tree_delete_all(&G.tree_root, ino);
    return r ? r : mfs_maybe_commit();
}

int mfs_rmdir(const char* path)
{
    unsigned int ino, parent, count;
    struct mfs_inode in;
    char name[MFS_NAME_MAX + 1];
    int r = writable();
    if (r) return r;
    r = mfs_resolve(path, &ino, G.tree_root);
    if (r) return r;
    if (ino == MFS_ROOT_INO) return -MFS_EBUSY;
    r = mfs_get_inode(ino, &in, G.tree_root);
    if (r) return r;
    if (MFS_TYPE_MODE(in.mode) != MFS_S_IFDIR) return -MFS_ENOTDIR;
    if (mfs_is_open(ino)) return -MFS_EBUSY;
    r = mfs_dir_count(ino, &count, G.tree_root);
    if (r) return r;
    if (count) return -MFS_ENOTEMPTY;
    r = mfs_resolve_parent(path, &parent, name, G.tree_root);
    if (r) return r;
    r = mfs_dir_remove(parent, name, (int)strlen(name));
    if (r) return r;
    r = mfs_tree_delete_all(&G.tree_root, ino);
    return r ? r : mfs_maybe_commit();
}

static int check_dir_move(unsigned int old_dir, const char* new_path)
{
    char prefix[MFS_PATH_MAX + 1];
    unsigned int i, n = 0, ino;
    while (new_path[n]) n++;
    for (i = 1; i < n; i++) {
        if (new_path[i] != '/') continue;
        if (i == 1) continue;
        memcpy(prefix, new_path, i); prefix[i] = 0;
        if (!mfs_resolve(prefix, &ino, G.tree_root) && ino == old_dir)
            return -MFS_EINVAL;
    }
    return 0;
}

int mfs_rename(const char* old_path, const char* new_path)
{
    unsigned int old_parent, new_parent, old_ino, target_ino;
    struct mfs_inode old_in, target_in;
    char old_name[MFS_NAME_MAX + 1], new_name[MFS_NAME_MAX + 1];
    int r = writable();
    if (r) return r;
    r = mfs_resolve_parent(old_path, &old_parent, old_name, G.tree_root);
    if (r) return r;
    r = mfs_resolve(old_path, &old_ino, G.tree_root);
    if (r) return r;
    r = mfs_get_inode(old_ino, &old_in, G.tree_root);
    if (r) return r;
    r = mfs_resolve_parent(new_path, &new_parent, new_name, G.tree_root);
    if (r) return r;
    if (old_parent == new_parent && !strcmp(old_name, new_name)) return 0;
    if (MFS_TYPE_MODE(old_in.mode) == MFS_S_IFDIR) {
        if (new_parent == old_ino) return -MFS_EINVAL;
        r = check_dir_move(old_ino, new_path);
        if (r) return r;
    }
    r = mfs_resolve(new_path, &target_ino, G.tree_root);
    if (r == 0) {
        unsigned int count;
        if (target_ino == old_ino) return 0;
        if (mfs_is_open(target_ino)) return -MFS_EBUSY;
        r = mfs_get_inode(target_ino, &target_in, G.tree_root);
        if (r) return r;
        if (MFS_TYPE_MODE(old_in.mode) == MFS_S_IFDIR &&
            MFS_TYPE_MODE(target_in.mode) != MFS_S_IFDIR) return -MFS_ENOTDIR;
        if (MFS_TYPE_MODE(old_in.mode) != MFS_S_IFDIR &&
            MFS_TYPE_MODE(target_in.mode) == MFS_S_IFDIR) return -MFS_EISDIR;
        if (MFS_TYPE_MODE(target_in.mode) == MFS_S_IFDIR) {
            r = mfs_dir_count(target_ino, &count, G.tree_root);
            if (r) return r;
            if (count) return -MFS_ENOTEMPTY;
        }
        r = mfs_dir_remove(new_parent, new_name, (int)strlen(new_name));
        if (r) return r;
        r = mfs_tree_delete_all(&G.tree_root, target_ino);
        if (r) return r;
    } else if (r != -MFS_ENOENT) return r;
    r = mfs_dir_remove(old_parent, old_name, (int)strlen(old_name));
    if (r) return r;
    r = mfs_dir_insert(new_parent, new_name, (int)strlen(new_name), old_ino,
                       MFS_TYPE_MODE(old_in.mode) == MFS_S_IFDIR ? 2 : 1);
    return r ? r : mfs_maybe_commit();
}

/* ---------------- READDIR：只返回完整记录 ---------------- */
struct readdir_ctx { unsigned char* out; unsigned int cap, used; int full; };
static int readdir_cb(const struct mfs_key* k, const void* body,
                      unsigned int blen, void* vctx)
{
    struct readdir_ctx* c = (struct readdir_ctx*)vctx;
    const struct mfs_dirent* d = (const struct mfs_dirent*)body;
    unsigned char record[268];
    struct mfs_dirent_out* o = (struct mfs_dirent_out*)record;
    unsigned int reclen;
    if (blen < 6u || !d->name_len || blen != 6u + d->name_len ||
        (d->file_type != 1 && d->file_type != 2)) return -MFS_EUCLEAN;
    reclen = (12u + d->name_len + 3u) & ~3u;
    if (reclen > c->cap - c->used) { c->full = 1; return 1; }
    memset(record, 0, reclen);
    o->ino = d->ino; o->cookie = k->offset + 1u;
    o->rec_len = (unsigned short)reclen;
    o->file_type = d->file_type; o->name_len = d->name_len;
    memcpy(o->name, d->name, d->name_len);
    memcpy(c->out + c->used, record, reclen);
    c->used += reclen;
    return 0;
}

int mfs_readdir(int fd, void* buf, unsigned int count, unsigned int cookie)
{
    struct readdir_ctx c;
    struct mfs_inode in;
    unsigned int root;
    int r;
    if (fd < 0 || fd >= (int)MFS_MAX_FD || !G.fds[fd].used) return -MFS_EBADF;
    if ((!buf && count) || count > MFS_MAX_RW) return -MFS_EINVAL;
    root = G.fds[fd].snap_root ? G.fds[fd].snap_root : G.tree_root;
    r = mfs_get_inode(G.fds[fd].ino, &in, root);
    if (r) return r;
    if (MFS_TYPE_MODE(in.mode) != MFS_S_IFDIR) return -MFS_ENOTDIR;
    c.out = (unsigned char*)buf; c.cap = count; c.used = 0; c.full = 0;
    r = mfs_tree_range(root, G.fds[fd].ino, MFS_T_DIRENT, cookie,
                       MFS_MAX_U32, readdir_cb, &c);
    if (r && !(r == 1 && c.full)) return r;
    return (int)c.used;
}

int mfs_statfs(unsigned int* total_blocks, unsigned int* free_blocks)
{
    if (!G.mounted || !total_blocks || !free_blocks) return -MFS_EINVAL;
    *total_blocks = G.sb.total_blocks;
    *free_blocks = mfs_count_free_segs() * G.sb.seg_blocks;
    return 0;
}

/* 自动提交只在公开修改操作完成后调用；主机纯内存测试没有 bd。 */
int mfs_maybe_commit(void)
{
    if (G.bd && G.dirty_count >= MFS_BLK_CACHE) return mfs_commit();
    return validate_write_result();
}