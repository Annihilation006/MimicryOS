/* mfs/mfs.h - MimicryFS (MFS) v3.0 公共头：磁盘格式 + API。
 *
 * 规范 v3.0 草案。所有多字节整数小端，结构体 1 字节对齐。
 * 主机侧（gcc/clang, C99）与目标机侧（MSVC C89）共用本文件：
 * 结构体成员类型全部使用规范原文的 unsigned int / unsigned short /
 * unsigned char，故两侧 ABI 一致；内部代码再使用 mfs_u32 等别名。
 */
#ifndef MFS_H
#define MFS_H

typedef unsigned int   mfs_u32;
typedef unsigned short mfs_u16;
typedef unsigned char  mfs_u8;

#pragma pack(push, 1)

#define MFS_BLOCK_SIZE    4096u
#define MFS_VERSION       1u
#define MFS_SB_MAGIC      0x3153464Du   /* "MFS1" */
#define MFS_SUM_MAGIC     0x53474D53u   /* "SMGS" */
#define MFS_NODE_MAGIC    0x444E464Du   /* "MFND" */
#define MFS_SNAP_MAGIC    0x504E5331u   /* "1SNP" */

#define MFS_STATE_CLEAN   0u            /* 干净卸载 */
#define MFS_STATE_MOUNTED 1u            /* 挂载中 */

#define MFS_ROOT_INO      1u            /* 根目录 ino，0 无效 */

#define MFS_S_IFREG       0x8000u
#define MFS_S_IFDIR       0x4000u

#define MFS_F_INLINE      0x1u          /* inode.flags：数据以内联条目存放 */

/* 主树条目类型 */
#define MFS_T_STAT        1u            /* inode，键 (ino,1,0) */
#define MFS_T_DIRENT      2u            /* 目录项，键 (dir_ino,2,k) */
#define MFS_T_INLINE      3u            /* 内联文件数据，键 (ino,3,0) */
#define MFS_T_INDIRECT    4u            /* 块指针组，键 (ino,4,g) */

#define MFS_IND_PTRS      64u           /* 每组 64 个逻辑块号 */

/* 超级块，64 字节，块 0 与块 total_blocks-1 各一份 */
struct mfs_super {
    unsigned int magic;
    unsigned int version;
    unsigned int features;
    unsigned int block_size;
    unsigned int total_blocks;  /* 整个 MFS 区域块数，含两份超级块 */
    unsigned int seg_blocks;
    unsigned int seg_count;
    unsigned int seg_start;     /* 第一个段起始物理块号 */
    unsigned int inline_max;    /* 1..2048，默认 1024 */
    unsigned int last_ckpt;     /* 最新已知检查点物理块号 */
    unsigned int last_seq;
    unsigned int head_seg;
    unsigned int head_off;
    unsigned int state;
    unsigned int sb_seq;
    unsigned int crc32;
};

/* 部分段摘要，32 字节，占一整块 */
struct mfs_seg_summary {
    unsigned int magic;
    unsigned int seq;
    unsigned int nblocks;       /* 负载块数（含末尾检查点块），>= 1 */
    unsigned int flags;         /* 保留，须为 0 */
    unsigned int data_crc;      /* 全部负载块顺序拼接的 CRC32 */
    unsigned int next_seg;
    unsigned int ckpt_block;    /* 检查点块物理块号 */
    unsigned int sum_crc;
};

/* 检查点，36 字节，占一整块 */
struct mfs_checkpoint {
    unsigned int cno;
    unsigned int seq;
    unsigned int tree_root;     /* 主树根逻辑块号 */
    unsigned int dat_root;      /* DAT 顶层块物理块号 */
    unsigned int snap_tab;      /* 快照表物理块号，0 无快照 */
    unsigned int next_ino;
    unsigned int flags;
    unsigned int blocks_used;
    unsigned int crc32;
};

struct mfs_key { unsigned int ino; unsigned int type; unsigned int offset; };

struct mfs_node_hdr {
    unsigned int   magic;
    unsigned short level;       /* 0 叶子 */
    unsigned short nitems;
    unsigned short free_end;    /* 叶子：条目体区起点，无条目为 4096 */
    unsigned short reserved;
    unsigned int   crc32;
};

struct mfs_item_hdr {
    struct mfs_key key;
    unsigned short body_off;
    unsigned short body_len;
};

struct mfs_internal_ent {
    struct mfs_key key;
    unsigned int   child;       /* 子节点逻辑块号 */
};

/* inode，32 字节，MFS_T_STAT 条目体 */
struct mfs_inode {
    unsigned int ino;
    unsigned int mode;
    unsigned int size;
    unsigned int flags;
    unsigned int snapshot_id;
    unsigned int nblocks;
    unsigned char reserved[8];
};

/* 目录项，长度 6 + name_len */
struct mfs_dirent {
    unsigned int  ino;
    unsigned char file_type;    /* 1 文件，2 目录 */
    unsigned char name_len;
    char          name[255];
};

/* READDIR 客户端记录，rec_len = (12 + name_len + 3) & ~3 */
struct mfs_dirent_out {
    unsigned int   ino;
    unsigned int   cookie;
    unsigned short rec_len;
    unsigned char  file_type;
    unsigned char  name_len;
    char           name[255];
};

struct mfs_snap_ent { unsigned int cno; unsigned int tree_root; };
struct mfs_snap_tab_hdr { unsigned int magic; unsigned int count; unsigned int crc32; };

struct mfs_stat {
    unsigned int ino;
    unsigned int mode;
    unsigned int size;
    unsigned int snapshot_id;
    unsigned int nblocks;
    unsigned int reserved;
};

/* IPC 48 字节内联消息（规范 9.1）。 */
struct mfs_req {
    unsigned short op;
    unsigned short fd;
    unsigned int offset;
    unsigned int len;
    unsigned int arg0;
    unsigned int arg1;
    unsigned int shm_off;
    unsigned char inline_buf[24];
};
struct mfs_resp {
    int status;
    unsigned int value;
    unsigned char inline_buf[40];
};

#pragma pack(pop)

/* ---- 块设备接口（规范 17 节） ---- */
struct mfs_blockdev {
    int  (*read)(void* ctx, unsigned int blk, void* buf);
    int  (*write)(void* ctx, unsigned int blk, const void* buf);
    int  (*flush)(void* ctx);
    void* ctx;
};

/* ---- 错误码（规范 14.1，数值同 POSIX/Linux） ---- */
#define MFS_EPERM         1
#define MFS_ENOENT        2
#define MFS_EIO           5
#define MFS_EBADF         9
#define MFS_ENOMEM        12
#define MFS_EBUSY         16
#define MFS_EEXIST        17
#define MFS_ENOTDIR       20
#define MFS_EISDIR        21
#define MFS_EINVAL        22
#define MFS_EMFILE        24
#define MFS_EFBIG         27
#define MFS_ENOSPC        28
#define MFS_EROFS         30
#define MFS_ENAMETOOLONG  36
#define MFS_ENOTEMPTY     39
#define MFS_EUCLEAN       117

/* ---- open 标志（规范 8 节） ---- */
#define MFS_O_RDONLY      0
#define MFS_O_WRONLY      1
#define MFS_O_RDWR        2
#define MFS_O_CREAT       0x10
#define MFS_O_TRUNC       0x20
#define MFS_O_APPEND      0x40
#define MFS_O_EXCL        0x80

/* ---- IPC 操作码（规范 9.2） ---- */
#define MFS_IPC_OPEN          0x01
#define MFS_IPC_READ          0x02
#define MFS_IPC_WRITE         0x03
#define MFS_IPC_STAT          0x04
#define MFS_IPC_CLOSE         0x05
#define MFS_IPC_FSYNC         0x07
#define MFS_IPC_MKDIR         0x10
#define MFS_IPC_UNLINK        0x11
#define MFS_IPC_RMDIR         0x12
#define MFS_IPC_READDIR       0x13
#define MFS_IPC_RENAME        0x14
#define MFS_IPC_TRUNCATE      0x15
#define MFS_IPC_SNAP_CREATE   0x20
#define MFS_IPC_SNAP_RESTORE  0x21
#define MFS_IPC_SNAP_DELETE   0x22
#define MFS_IPC_SNAP_LIST     0x23
#define MFS_IPC_OPEN_SNAPSHOT 0x24
#define MFS_IPC_MOUNT         0x40
#define MFS_IPC_UMOUNT        0x41
#define MFS_IPC_FSCK          0x42
#define MFS_IPC_STATFS        0x43

/* ---- API（规范第 10 节） ---- */
int mfs_init(void);
int mfs_mount(const char* source, unsigned int flags);
int mfs_umount(void);

int mfs_open(const char* path, int flags);
int mfs_open_snapshot(unsigned int snapshot_id, const char* path);
int mfs_read(int fd, void* buf, unsigned int count);
int mfs_write(int fd, const void* buf, unsigned int count);
int mfs_close(int fd);
int mfs_truncate(int fd, unsigned int size);
int mfs_stat(const char* path, struct mfs_stat* out);

int mfs_mkdir(const char* path);
int mfs_unlink(const char* path);
int mfs_rmdir(const char* path);
int mfs_readdir(int fd, void* buf, unsigned int count, unsigned int cookie);
int mfs_rename(const char* old_path, const char* new_path);

int mfs_sync(void);
int mfs_statfs(unsigned int* total_blocks, unsigned int* free_blocks);

int mfs_create_snapshot(unsigned int* out_snapshot_id);
int mfs_restore_snapshot(unsigned int snapshot_id);
int mfs_delete_snapshot(unsigned int snapshot_id);
int mfs_list_snapshots(unsigned int* ids, unsigned int max, unsigned int* count);

int mfs_fsck(void);

/* ---- 主机侧测试钩子 ---- */
extern unsigned int (*mfs_hash_name_hook)(const char* name, int name_len); /* Test 14 */
extern unsigned long long mfs_stat_read_blocks;   /* Test 1b 磁盘读块计数 */
void mfs_stat_reset_read_blocks(void);
int  mfs_mount_bd(struct mfs_blockdev* bd, unsigned int total_blocks); /* 直接挂块设备 */
int  mfs_format_bd(struct mfs_blockdev* bd, unsigned int total_blocks,
                   unsigned int inline_max); /* mkmfs/内存盘测试共用 */
int  mfs_tree_height(unsigned int root);

/* 主机侧与 Ring 3 事件循环共用的同步请求处理器。 */
int mfs_ipc_handle(const struct mfs_req* req, struct mfs_resp* resp,
                   unsigned char* shm, unsigned int shm_size);

#endif /* MFS_H */