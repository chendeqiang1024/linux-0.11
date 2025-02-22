/*
 *  linux/fs/bitmap.c
 *
 *  (C) 1991  Linus Torvalds
 */

/* bitmap.c contains the code that handles the inode and block bitmaps */
// bitmap.c包含了处理inode位图和块位图的函数
// 磁盘的获取和重置都是操作位图来控制的，而不是清理数据区
// 引导块 + 超级块 + inode位图 + 逻辑块位图
#include <string.h>

#include <linux/sched.h>
#include <linux/kernel.h>

// 清除块内存
#define clear_block(addr) \
__asm__("cld\n\t" \
    "rep\n\t" \
    "stosl" \
    ::"a" (0),"c" (BLOCK_SIZE/4),"D" ((long) (addr)):"cx","di")

// 设置位
#define set_bit(nr,addr) ({\
register int res __asm__("ax"); \
__asm__ __volatile__("btsl %2,%3\n\tsetb %%al": \
"=a" (res):"0" (0),"r" (nr),"m" (*(addr))); \
res;})

// 清除位
#define clear_bit(nr,addr) ({\
register int res __asm__("ax"); \
__asm__ __volatile__("btrl %2,%3\n\tsetnb %%al": \
"=a" (res):"0" (0),"r" (nr),"m" (*(addr))); \
res;})

// 找空闲位
#define find_first_zero(addr) ({ \
int __res; \
__asm__("cld\n" \
    "1:\tlodsl\n\t" \
    "notl %%eax\n\t" \
    "bsfl %%eax,%%edx\n\t" \
    "je 2f\n\t" \
    "addl %%edx,%%ecx\n\t" \
    "jmp 3f\n" \
    "2:\taddl $32,%%ecx\n\t" \
    "cmpl $8192,%%ecx\n\t" \
    "jl 1b\n" \
    "3:" \
    :"=c" (__res):"c" (0),"S" (addr):"ax","dx","si"); \
__res;})

// 释放块
void free_block(int dev, int block)
{
    struct super_block * sb;
    struct buffer_head * bh;

    // 获取超级块
    if (!(sb = get_super(dev)))
        panic("trying to free block on nonexistent device");
    // 判断参数的有效性
    if (block < sb->s_firstdatazone || block >= sb->s_nzones)
        panic("trying to free block not in datazone");
    // 获取高速缓冲区地址
    bh = get_hash_table(dev,block);
    if (bh) {
        if (bh->b_count != 1) {
            printk("trying to free block (%04x:%d), count=%d\n",
                dev,block,bh->b_count);
            return;
        }
        bh->b_dirt=0;
        bh->b_uptodate=0;
        // 释放缓冲区
        brelse(bh);
    }
    // 计算块号
    block -= sb->s_firstdatazone - 1 ;
    // 清除位图中的位
    if (clear_bit(block&8191,sb->s_zmap[block/8192]->b_data)) {
        printk("block (%04x:%d) ",dev,block+sb->s_firstdatazone-1);
        panic("free_block: bit already cleared");
    }
    // 标记为已修改
    sb->s_zmap[block/8192]->b_dirt = 1;
}

// 创建块
int new_block(int dev)
{
    struct buffer_head * bh;
    struct super_block * sb;
    int i,j;

    // 获取超级块
    if (!(sb = get_super(dev)))
        panic("trying to get new block from nonexistant device");
    // 遍历所有位图，最多8个，找到第一个空闲块
    j = 8192;
    for (i=0 ; i<8 ; i++)
        if (bh=sb->s_zmap[i])
            if ((j=find_first_zero(bh->b_data))<8192)
                break;
    if (i>=8 || !bh || j>=8192)
        return 0;
    // 标记为已使用
    if (set_bit(j,bh->b_data))
        panic("new_block: bit already set");
    // 标记为已修改
    bh->b_dirt = 1;
    // 计算块号
    j += i*8192 + sb->s_firstdatazone-1;
    if (j >= sb->s_nzones)
        return 0;
    // 获取缓冲区
    if (!(bh=getblk(dev,j)))
        panic("new_block: cannot get block");
    if (bh->b_count != 1)
        panic("new block: count is != 1");
    // 清除缓冲区内存
    clear_block(bh->b_data);
    // 标记为已同步
    bh->b_uptodate = 1;
    // 标记为已修改
    bh->b_dirt = 1;
    // 解除引用
    brelse(bh);
    return j;
}

// 释放inode
void free_inode(struct m_inode * inode)
{
    struct super_block * sb;
    struct buffer_head * bh;

    // 非空判断
    if (!inode)
        return;
    // 如果设备号为0,代表异常？直接清空内存
    if (!inode->i_dev) {
        memset(inode,0,sizeof(*inode));
        return;
    }
    // 如果引用计数大于1，则退出
    if (inode->i_count>1) {
        printk("trying to free inode with count=%d\n",inode->i_count);
        panic("free_inode");
    }
    // 如果硬链接数大于0，则退出
    if (inode->i_nlinks)
        panic("trying to free inode with links");
    // 获取超级块
    if (!(sb = get_super(inode->i_dev)))
        panic("trying to free inode on nonexistent device");
    // 引用计数为0，或者不存在
    if (inode->i_num < 1 || inode->i_num > sb->s_ninodes)
        panic("trying to free inode 0 or nonexistant inode");
    // 获取inode位图
    if (!(bh=sb->s_imap[inode->i_num>>13]))
        panic("nonexistent imap in superblock");
    // 清除位标记
    if (clear_bit(inode->i_num&8191,bh->b_data))
        printk("free_inode: bit already cleared.\n\r");
    // 标记为已修改
    bh->b_dirt = 1;
    // 初始化内存
    memset(inode,0,sizeof(*inode));
}

// 创建inode
struct m_inode * new_inode(int dev)
{
    struct m_inode * inode;
    struct super_block * sb;
    struct buffer_head * bh;
    int i,j;

    // 获取一个空的inode
    if (!(inode=get_empty_inode()))
        return NULL;
    // 获取超级块
    if (!(sb = get_super(dev)))
        panic("new_inode with unknown device");
    // 找可用的inode号
    j = 8192;
    for (i=0 ; i<8 ; i++)
        if (bh=sb->s_imap[i])
            if ((j=find_first_zero(bh->b_data))<8192)
                break;
    // 如果inode号不合理，就释放inode号
    if (!bh || j >= 8192 || j+i*8192 > sb->s_ninodes) {
        iput(inode);
        return NULL;
    }
    // 设置位图位
    if (set_bit(j,bh->b_data))
        panic("new_inode: bit already set");
    // 设置一系列属性
    bh->b_dirt = 1;
    inode->i_count=1;
    inode->i_nlinks=1;
    inode->i_dev=dev;
    inode->i_uid=current->euid;
    inode->i_gid=current->egid;
    inode->i_dirt=1;
    inode->i_num = j + i*8192;
    inode->i_mtime = inode->i_atime = inode->i_ctime = CURRENT_TIME;
    return inode;
}
