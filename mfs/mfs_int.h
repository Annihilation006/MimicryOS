/* mfs/mfs_int.h - MFS 内部接口（仅 mfs_*.c 之间使用，非规范原文，
 * 对应规范 7.1/8/11/13/17 节的主机侧实现划分）。
 * 主机侧允许使用 libc：malloc/memcpy/memset 在目标机侧由 SYS_BRK 与
 * 内建循环替代（规范 15 节第 3 条）。
 */
#ifndef MFS_INT_H
#define MFS_INT_H

#include "mfs.h"
#include <stdlib.h>
#include <string.h>

/* ---- 资源上限（规范 16 节） ---- */
#define MFS_MAX_FD          64u
#define MFS_MAX_SNAP        510u
#define MFS_MAX_LOGICAL     1046529u        /* 1023 * 1023 */
#define MFS_DAT_LEAF        1023u           /* 每 DAT 叶子覆盖逻辑块数 */
#define MFS_DAT_LEAVES      1023u           /* 顶层含 crc32 + 1023 个叶子指针 */
#define MFS_SEG_BLOCKS      256u
#define MFS_BLK_CACHE       64u             /* 未提交部分段缓冲上限 */
#define MFS_MAX_RW          65536u
#define MFS_NAME_MAX        255u
#define MFS_PATH_MAX        1024u
#define MFS_GC_LOW          4u
#define MFS_GC_RESERVE      2u
#define MFS_MERGE_MIN       2048u           /* 已用字节低于此值才尝试与兄弟合并 */
#define MFS_SB_INTERVAL     32u             /* 每 32 次提交写一次超级块 */
#define MFS_IDLE_COMMIT     500u

/* 名字哈希键：offset = (h22 << 10) | g */
#define MFS_HASH_SHIFT      10u
#define MFS_HASH_GMAX       1024u

typedef struct dirty_ent {
    struct dirty_ent* next;
    unsigned int l;
    unsigned char buf[MFS_BLOCK_SIZE];
} dirty_ent;

typedef struct {
    unsigned int ino;
    int          used;
    int          flags;          /* MFS_O_* */
    unsigned int pos;            /* 客户端显式偏移的落点 */
    unsigned int snap_root;      /* 0 = 当前主树；否则快照树根（只读） */
    int          ro;
} mfs_fd;

struct mfs_mem;

typedef struct mfs_state {
    struct mfs_blockdev* bd;
    int          mounted;
    int          degraded_ro;    /* 校验失败/写错误后降级只读 */
    struct mfs_super sb;

    unsigned int next_logical;   /* 下一个可分配逻辑块号（0 不用） */
    unsigned int* dat;           /* logical -> physical */
    unsigned int leaf_phys[MFS_DAT_LEAVES];
    unsigned char leaf_dirty[MFS_DAT_LEAVES];
    unsigned int dat_top_dirty;
    unsigned int dat_root_phys;

    dirty_ent* buckets[1024];    /* 未提交逻辑块内容 */
    unsigned int dirty_count;

    unsigned char* block_cache;  /* 64 * 4096；逻辑块不可变，GC 无需清缓存 */
    unsigned int cache_keys[MFS_BLK_CACHE];
    unsigned int cache_next;

    unsigned int cur_seg, cur_off;
    unsigned char* seg_used;       /* 每段存活块数（按 seg_count 分配） */
    unsigned char* seg_pending;    /* 待释放段（13.4） */

    unsigned int next_ino;
    unsigned int tree_root;
    unsigned int snap_tab_phys;
    struct mfs_snap_ent snaps[MFS_MAX_SNAP];
    unsigned int snap_count;
    int          snap_dirty;

    unsigned int cno, last_seq, commit_count;
    int          restore_tree;          /* restore 提交：只更新 tree_root */
    unsigned int restore_root;

    /* 精确标记（GC / 挂载重建段表，13.1） */
    unsigned char* lmark;
    unsigned char* pmark;

    mfs_fd fds[MFS_MAX_FD];
} mfs_state;

extern mfs_state G;

/* ---- mfs_base.c：CRC32 / 哈希 / 块设备 / DAT / 脏块表 / 段分配 ---- */
unsigned int mfs_crc32(const void* data, unsigned int len);
unsigned int mfs_hash_name(const char* name, int name_len);
int  mfs_bd_read(unsigned int phys, void* buf);
int  mfs_bd_write(unsigned int phys, const void* buf);
int  mfs_bd_flush(void);

int  mfs_read_logical(unsigned int l, void* buf);      /* 主树节点，经 DAT */
int  mfs_read_data(unsigned int l, void* buf);         /* 文件数据，不做节点校验 */
unsigned int mfs_alloc_logical(void);
unsigned int mfs_node_write_new(const void* blk);      /* COW：新逻辑块 + 入脏表 */
unsigned int mfs_dirty_count(void);
unsigned char* mfs_dirty_get(unsigned int l);
void mfs_dirty_put(unsigned int l, const void* buf);
typedef int (*mfs_dirty_cb)(unsigned int l, const unsigned char* buf, void* ctx);
int  mfs_dirty_foreach(mfs_dirty_cb cb, void* ctx);
void mfs_dirty_clear(void);

int  mfs_dat_load_from(unsigned int top_phys);
int  mfs_dat_serialize_leaf(unsigned int idx, void* buf);
int  mfs_dat_serialize_top(void* buf);
void mfs_dat_touch(unsigned int l);          /* 标记该逻辑块所在叶子为脏 */
unsigned int mfs_dat_leaf_phys(unsigned int idx);

unsigned int mfs_seg_of_phys(unsigned int phys);
int  mfs_find_free_seg(void);
unsigned int mfs_count_free_segs(void);
int  mfs_alloc_phys_cont(unsigned int need, unsigned int* out_phys);

void mfs_mark_logical(unsigned int l);
void mfs_mark_phys(unsigned int phys);
int  mfs_is_phys_live(unsigned int phys);
int  mfs_is_logical_live(unsigned int l);
void mfs_marks_clear(void);
int  mfs_marks_alloc(void);

/* ---- mfs_tree.c：统一主树 ---- */
void mfs_leaf_init(unsigned char* blk);
int  mfs_leaf_insert(unsigned char* blk, const struct mfs_key* k,
                     const void* body, unsigned int blen);   /* 严格插入 */
int  mfs_leaf_upsert(unsigned char* blk, const struct mfs_key* k,
                     const void* body, unsigned int blen);
int  mfs_leaf_delete(unsigned char* blk, const struct mfs_key* k);
int  mfs_leaf_get(const unsigned char* blk, const struct mfs_key* k,
                  void* body, unsigned int* blen);
int  mfs_leaf_check(const unsigned char* blk);
unsigned int mfs_leaf_used(const unsigned char* blk);

int  mfs_tree_get(unsigned int root, const struct mfs_key* k,
                  void* body, unsigned int* blen);
int  mfs_tree_upsert(unsigned int* root, const struct mfs_key* k,
                     const void* body, unsigned int blen);
int  mfs_tree_delete(unsigned int* root, const struct mfs_key* k);
int  mfs_tree_delete_all(unsigned int* root, unsigned int ino); /* 删该 ino 全部条目 */
typedef int (*mfs_iter_cb)(const struct mfs_key* k, const void* body,
                           unsigned int blen, void* ctx);
int  mfs_tree_range(unsigned int root, unsigned int ino, unsigned int type,
                    unsigned int off_lo, unsigned int off_hi,
                    mfs_iter_cb cb, void* ctx);
int  mfs_tree_root_level(unsigned int root);
int  mfs_tree_mark(unsigned int root, unsigned char* lmark);
int  mfs_tree_validate(unsigned int root);
int  mfs_tree_compact(unsigned int* root); /* GC 稳态索引打包；无收益时不写块 */

/* ---- mfs_ops.c：路径/inode/文件/目录/快照 ---- */
int  mfs_resolve(const char* path, unsigned int* ino, unsigned int root);
int  mfs_resolve_parent(const char* path, unsigned int* parent,
                        char* name_out, unsigned int root);
int  mfs_get_inode(unsigned int ino, struct mfs_inode* out, unsigned int root);
int  mfs_put_inode(unsigned int ino, const struct mfs_inode* in);
int  mfs_read_file(unsigned int ino, unsigned int off, void* buf,
                   unsigned int len, unsigned int root);
int  mfs_write_file(unsigned int ino, unsigned int off, const void* buf,
                    unsigned int len);
int  mfs_delete_all_data(unsigned int ino);
int  mfs_dir_lookup(unsigned int dir, const char* name, int name_len,
                    unsigned int* child, unsigned int root);
int  mfs_dir_insert(unsigned int dir, const char* name, int name_len,
                    unsigned int child, unsigned char ftype);
int  mfs_dir_remove(unsigned int dir, const char* name, int name_len);
int  mfs_dir_count(unsigned int dir, unsigned int* cnt, unsigned int root);
int  mfs_is_open(unsigned int ino);
int  mfs_path_ok(const char* path);        /* 规范 8 节路径合法性 */
int  mfs_new_ino(void);
int  mfs_maybe_commit(void);               /* 脏块满则自动提交 */

/* ---- mfs_log.c：提交/挂载/前滚/超级块/GC ---- */
int  mfs_commit(void);
int  mfs_do_mount(struct mfs_blockdev* bd, unsigned int total_blocks);
int  mfs_rollforward(void);
void mfs_write_super(unsigned int state);
int  mfs_gc(void);
int  mfs_rebuild_seg_used(void);
int  mfs_do_umount(void);
int  mfs_snapshot_tab_read(unsigned int phys, struct mfs_snap_ent* out,
                           unsigned int* count);
int  mfs_snapshot_tab_write(unsigned int* out_phys);

#endif /* MFS_INT_H */