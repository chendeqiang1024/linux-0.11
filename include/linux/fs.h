/*
 * This file has definitions for some important file table
 * structures etc.
 */

#ifndef _FS_H
#define _FS_H

#include <sys/types.h>

/* devices are as follows: (same as minix, so we can use the minix
 * file system. These are major numbers.)
 *
 * 0 - unused (nodev)
 * 1 - /dev/mem
 * 2 - /dev/fd
 * 3 - /dev/hd
 * 4 - /dev/ttyx
 * 5 - /dev/tty
 * 6 - /dev/lp
 * 7 - unnamed pipes
 */

#define IS_SEEKABLE(x) ((x)>=1 && (x)<=3)

#define READ 0
#define WRITE 1
#define READA 2        /* read-ahead - don't pause */
#define WRITEA 3    /* "write-ahead" - silly, but somewhat useful */

void buffer_init(long buffer_end);

#define MAJOR(a) (((unsigned)(a))>>8)
#define MINOR(a) ((a)&0xff)

#define NAME_LEN 14
#define ROOT_INO 1

#define I_MAP_SLOTS 8
#define Z_MAP_SLOTS 8
#define SUPER_MAGIC 0x137F

#define NR_OPEN 20
#define NR_INODE 32
#define NR_FILE 64
#define NR_SUPER 8
#define NR_HASH 307
#define NR_BUFFERS nr_buffers
#define BLOCK_SIZE 1024
#define BLOCK_SIZE_BITS 10
#ifndef NULL
#define NULL ((void *) 0)
#endif

#define INODES_PER_BLOCK ((BLOCK_SIZE)/(sizeof (struct d_inode)))
#define DIR_ENTRIES_PER_BLOCK ((BLOCK_SIZE)/(sizeof (struct dir_entry)))

#define PIPE_HEAD(inode) ((inode).i_zone[0])
#define PIPE_TAIL(inode) ((inode).i_zone[1])
#define PIPE_SIZE(inode) ((PIPE_HEAD(inode)-PIPE_TAIL(inode))&(PAGE_SIZE-1))
#define PIPE_EMPTY(inode) (PIPE_HEAD(inode)==PIPE_TAIL(inode))
#define PIPE_FULL(inode) (PIPE_SIZE(inode)==(PAGE_SIZE-1))
#define INC_PIPE(head) \
__asm__("incl %0\n\tandl $4095,%0"::"m" (head))

typedef char buffer_block[BLOCK_SIZE];

/* 高速缓冲区按1k大小划分为块，每块缓冲区的开始都是缓冲区头，用于描述块属性 */
// 文件系统按块分大小，内存按页分大小
struct buffer_head {
    char * b_data;            /* 数据块地址，大小为1024字节，pointer to data block (1024 bytes) */
    unsigned long b_blocknr;    /* 数据块编号，block number */
    unsigned short b_dev;        /* 设备号，device (0 = free) */
    unsigned char b_uptodate;   /* 标记缓冲区数据是否有效，如果无效则需要重新从磁盘加载数据 */
    unsigned char b_dirt;        /* 标记缓冲区数据是否比磁盘新 */
    unsigned char b_count;        /* 使用该缓冲区的进程数，users using this block */
    unsigned char b_lock;        /* 是否为独占锁定状态，0 - ok, 1 -locked */
    struct task_struct * b_wait; /* 等待该缓冲区的进程队列 */
    struct buffer_head * b_prev; /* 前一个缓冲区指针 */
    struct buffer_head * b_next; /* 后一个缓冲区指针*/
    struct buffer_head * b_prev_free; /* 前一个空闲缓冲区指针 */
    struct buffer_head * b_next_free; /* 后一个空闲缓冲区指针 */
};

struct d_inode {
    unsigned short i_mode;
    unsigned short i_uid;
    unsigned long i_size;
    unsigned long i_time;
    unsigned char i_gid;
    unsigned char i_nlinks;
    unsigned short i_zone[9];
};

// inode节点
// 文件和目录都是inode，文件类型是FILE，目录类型是entry
struct m_inode {
    unsigned short i_mode;             // 文件类型和属性, crwxrwxrwx
    unsigned short i_uid;            // 用户id
    unsigned long i_size;            // 文件大小
    unsigned long i_mtime;            // 文件修改时间
    unsigned char i_gid;            // 组id
    unsigned char i_nlinks;            // 硬链接数
    unsigned short i_zone[9];         // 数据区域（块映射区域），表明文件数据在哪些块中，0-7是直接索引，8是一级间接索引，9是二级间接索引，共可索引256M
/* these are in memory also */ 
    struct task_struct * i_wait;    // 等待进程的指针，每次只能保存一个等待进程
    unsigned long i_atime;          // 最后访问时间
    unsigned long i_ctime;          // 最后更改时间
    unsigned short i_dev;           // 设备号
    unsigned short i_num;           // inode号，用inode号计算在块中的位置？
    unsigned short i_count;         // 引用计数
    unsigned char i_lock;           // 同步锁
    unsigned char i_dirt;           // 是否已修改
    unsigned char i_pipe;           // 是否是管道
    unsigned char i_mount;          // 是否是挂载点
    unsigned char i_seek;           // 当前读写位置
    unsigned char i_update;         // 是否更新
};

// 文件指针
struct file {
    unsigned short f_mode;			// 操作权限
    unsigned short f_flags;			// 打开标志位
    unsigned short f_count;			// 引用计数
    struct m_inode * f_inode;		// inode指针
    off_t f_pos;					// 当前位置
};

// 超级块
// 一个文件系统有一个超级块
// 在原始模式下，一个文件系统对应一个设备；在LVM下，一个文件系统可以对应多个设备
struct super_block {
    unsigned short s_ninodes;				// inode数量，inode用于划分文件
    unsigned short s_nzones;				// 块数量，块用于划分磁盘
    unsigned short s_imap_blocks;			// inode位图使用的盘块数
    unsigned short s_zmap_blocks;			// 块位图使用的盘块数
    unsigned short s_firstdatazone;			// 第一个数据块的编号
    unsigned short s_log_zone_size;			// 块大小的对数，以2为底
    unsigned long s_max_size;				// 文件系统允许的最大文件尺寸
    unsigned short s_magic;					// 文件系统的魔数
/* These are only in memory */
// 这些是内存中的临时数据，有的在将来同步到设备，有的和设备无关
    struct buffer_head * s_imap[8];			// 内存中的inode位图，inode
    struct buffer_head * s_zmap[8];			// 内存中块位图地址，zone
    unsigned short s_dev;					// 设备号
    struct m_inode * s_isup;
    struct m_inode * s_imount;
    unsigned long s_time;
    struct task_struct * s_wait;			// 等待队列
    unsigned char s_lock;					// 锁
    unsigned char s_rd_only;
    unsigned char s_dirt;					// 是否是脏数据，是否已改写
};

struct d_super_block {
    unsigned short s_ninodes;
    unsigned short s_nzones;
    unsigned short s_imap_blocks;
    unsigned short s_zmap_blocks;
    unsigned short s_firstdatazone;
    unsigned short s_log_zone_size;
    unsigned long s_max_size;
    unsigned short s_magic;
};

// 目录项
struct dir_entry {
    // inode
    unsigned short inode;
    // 文件名
    char name[NAME_LEN];
};

extern struct m_inode inode_table[NR_INODE];
extern struct file file_table[NR_FILE];
extern struct super_block super_block[NR_SUPER];
extern struct buffer_head * start_buffer;
extern int nr_buffers;

extern void check_disk_change(int dev);
extern int floppy_change(unsigned int nr);
extern int ticks_to_floppy_on(unsigned int dev);
extern void floppy_on(unsigned int dev);
extern void floppy_off(unsigned int dev);
extern void truncate(struct m_inode * inode);
extern void sync_inodes(void);
extern void wait_on(struct m_inode * inode);
extern int bmap(struct m_inode * inode,int block);
extern int create_block(struct m_inode * inode,int block);
extern struct m_inode * namei(const char * pathname);
extern int open_namei(const char * pathname, int flag, int mode,
    struct m_inode ** res_inode);
extern void iput(struct m_inode * inode);
extern struct m_inode * iget(int dev,int nr);
extern struct m_inode * get_empty_inode(void);
extern struct m_inode * get_pipe_inode(void);
extern struct buffer_head * get_hash_table(int dev, int block);
extern struct buffer_head * getblk(int dev, int block);
extern void ll_rw_block(int rw, struct buffer_head * bh);
extern void brelse(struct buffer_head * buf);
extern struct buffer_head * bread(int dev,int block);
extern void bread_page(unsigned long addr,int dev,int b[4]);
extern struct buffer_head * breada(int dev,int block,...);
extern int new_block(int dev);
extern void free_block(int dev, int block);
extern struct m_inode * new_inode(int dev);
extern void free_inode(struct m_inode * inode);
extern int sync_dev(int dev);
extern struct super_block * get_super(int dev);
extern int ROOT_DEV;

extern void mount_root(void);

#endif
