/*
 *  linux/fs/inode.c
 *
 *  (C) 1991  Linus Torvalds
 */

#include <string.h>
#include <sys/stat.h>

#include <linux/sched.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <asm/system.h>

struct m_inode inode_table[NR_INODE]={{0,},};

static void read_inode(struct m_inode * inode);
static void write_inode(struct m_inode * inode);

// 等待inode
static inline void wait_on_inode(struct m_inode * inode)
{
    cli();
    while (inode->i_lock)
        sleep_on(&inode->i_wait);
    sti();
}

// 加锁inode
static inline void lock_inode(struct m_inode * inode)
{
    // 关中断
    cli();
    // 等待inode解锁
    while (inode->i_lock)
        sleep_on(&inode->i_wait);
    // 加锁inode
    inode->i_lock=1;
    // 开中断
    sti();
}

// 解锁inode
static inline void unlock_inode(struct m_inode * inode)
{
    // 解锁inode
    inode->i_lock=0;
    // 唤醒等待进程
    wake_up(&inode->i_wait);
}

// 释放dev中所有inode，unmount
void invalidate_inodes(int dev)
{
    int i;
    struct m_inode * inode;

    inode = 0+inode_table;
    for(i=0 ; i<NR_INODE ; i++,inode++) {
        wait_on_inode(inode);
        if (inode->i_dev == dev) {
            if (inode->i_count)
                printk("inode in use on removed disk\n\r");
            // 设置设备号为0，且未修改状态
            inode->i_dev = inode->i_dirt = 0;
        }
    }
}

// 同步inode
void sync_inodes(void)
{
    int i;
    struct m_inode * inode;

    inode = 0+inode_table;
    for(i=0 ; i<NR_INODE ; i++,inode++) {
        // 等待资源
        wait_on_inode(inode);
        // 如果是已修改，且不是管道。管道是内存区域，不需要同步磁盘
        if (inode->i_dirt && !inode->i_pipe)
            // inode写入磁盘
            write_inode(inode);
    }
}

// 文件映射
// 映射磁盘块到内存空间，即对m_inode.i_zone[9]进行赋值
/* i_zone[9] 详解
 * 一个9个short，1个short是2个字节，一个块是1024字节
 * 0-6是直接映射，直接存储磁盘块号，所以能记录7个块，一个块是1k，所以7k内文件可以直接索引到磁盘块号
 * 7，一次间接映射，存储的是另一个磁盘块号，另一个块里存储的是映射块号，1个块号用1个short表示，所以能存512个块号
 * 8，二次间接映射，存储的是一级索引块块号，一级索引块存储的是512个二级索引块块号，二级索引中存储的是要映射的磁盘块号，所以能存储512*512个块
 * 所以当前Linux中，单文件能存储的最大容量是7+512+512*512=262663（块）
 */
static int _bmap(struct m_inode * inode,int block /*块号，不是块数量*/,int create)
{
    struct buffer_head * bh;
    int i;

    // 判断块数的有效性
    if (block<0)
        panic("_bmap: block<0");
    if (block >= 7+512+512*512)
        panic("_bmap: block>big");
    // 如果是直接索引
    if (block<7) {
        if (create && !inode->i_zone[block])
            // 创建块，存储到zone中，并退出
            if (inode->i_zone[block]=new_block(inode->i_dev)) {
                inode->i_ctime=CURRENT_TIME;
                inode->i_dirt=1;
            }
        return inode->i_zone[block];
    }
    // 如果文件大于7块，即7k
    block -= 7;
    // 且文件文件小于(512+7)K
    if (block<512) {
        // 如果索引7没有关联索引块，则新建索引块
        if (create && !inode->i_zone[7])
            // 创建一级索引块，并存放在索引7中
            if (inode->i_zone[7]=new_block(inode->i_dev)) {
                // 标记为已修改
                inode->i_dirt=1;
                inode->i_ctime=CURRENT_TIME;
            }
        // 如果索引块创建失败，则返回
        if (!inode->i_zone[7])
            return 0;
        // 获取索引块表头
        if (!(bh = bread(inode->i_dev,inode->i_zone[7])))
            return 0;
        // 获取第block块的块号,再次注意，block是块号，不是块数量
        i = ((unsigned short *) (bh->b_data))[block];
        if (create && !i)
            // 如果没有就新创建一个块
            if (i=new_block(inode->i_dev)) {
                ((unsigned short *) (bh->b_data))[block]=i;
                bh->b_dirt=1;
            }
        brelse(bh);
        return i;
    }
    // 如果块号到达了二级索引
    block -= 512;
    // 当索引8位空时创建块
    if (create && !inode->i_zone[8])
        // 创建块
        if (inode->i_zone[8]=new_block(inode->i_dev)) {
            inode->i_dirt=1;
            inode->i_ctime=CURRENT_TIME;
        }
    // 如果索引块创建失败，则返回
    if (!inode->i_zone[8])
        return 0;
    // 获取一级索引块表头
    if (!(bh=bread(inode->i_dev,inode->i_zone[8])))
        return 0;
    // block>>9就是block/512，因为现在的块号是512*512级别的
    // 除以512后就是在二级索引中的块号
    i = ((unsigned short *)bh->b_data)[block>>9];
    if (create && !i)
        // 如果没有则创建新块
        if (i=new_block(inode->i_dev)) {
            ((unsigned short *) (bh->b_data))[block>>9]=i;
            bh->b_dirt=1;
        }
    brelse(bh);
    if (!i)
        return 0;
    // 获取二级索引块的表头
    if (!(bh=bread(inode->i_dev,i)))
        return 0;
    // 这也是block/512，因为相当于高位清0,只保留了512位
    // 获取块号
    i = ((unsigned short *)bh->b_data)[block&511];
    if (create && !i)
        // 如果没有，则创建新块
        if (i=new_block(inode->i_dev)) {
            ((unsigned short *) (bh->b_data))[block&511]=i;
            bh->b_dirt=1;
        }
    brelse(bh);
    return i;
}

// 映射盘块，但不创建
int bmap(struct m_inode * inode,int block)
{
    return _bmap(inode,block,0);
}

// 映射盘块，没有时则创建新块
int create_block(struct m_inode * inode, int block)
{
    return _bmap(inode,block,1);
}

// 释放一个inode
void iput(struct m_inode * inode)
{
    if (!inode)
        return;
    wait_on_inode(inode);
    // 如果没有进程在使用该文件，则返回
    if (!inode->i_count)
        panic("iput: trying to free free inode");
    // 如果是管道
    if (inode->i_pipe) {
        // 唤醒等待进程
        wake_up(&inode->i_wait);
        // 如果再没有等待进程，则返回
        if (--inode->i_count)
            return;
        // 释放页
        free_page(inode->i_size);
        // 复位标志位
        inode->i_count=0;
        inode->i_dirt=0;
        inode->i_pipe=0;
        return;
    }
    // 如果设备号为0，说明失效了，返回
    if (!inode->i_dev) {
        inode->i_count--;
        return;
    }
    if (S_ISBLK(inode->i_mode)) {
        // zone[0]存放的是设备号
        sync_dev(inode->i_zone[0]);
        wait_on_inode(inode);
    }
repeat:
    // 有进程在使用，则返回
    if (inode->i_count>1) {
        inode->i_count--;
        return;
    }
    // 硬链接数为0，则返回
    if (!inode->i_nlinks) {
        truncate(inode);
        free_inode(inode);
        return;
    }
    // 有修改内容，则写磁盘
    if (inode->i_dirt) {
        write_inode(inode);    /* we can sleep - so do again */
        wait_on_inode(inode);
        goto repeat;
    }
    // 释放inode，就是减少引用计数
    inode->i_count--;
    return;
}

// 获取一个空inode
struct m_inode * get_empty_inode(void)
{
    struct m_inode * inode;
    static struct m_inode * last_inode = inode_table;
    int i;

    // 找到一个没有进程在用，没有被修改，没有被锁定的inode
    // 为啥不判断硬链接数呢？
    do {
        inode = NULL;
        for (i = NR_INODE; i ; i--) {
            if (++last_inode >= inode_table + NR_INODE)
                last_inode = inode_table;
            if (!last_inode->i_count) {
                inode = last_inode;
                if (!inode->i_dirt && !inode->i_lock)
                    break;
            }
        }
        // 没找到则报错返回
        if (!inode) {
            for (i=0 ; i<NR_INODE ; i++)
                printk("%04x: %6d\t",inode_table[i].i_dev,
                    inode_table[i].i_num);
            panic("No free inodes in mem");
        }
        wait_on_inode(inode);
        while (inode->i_dirt) {
            write_inode(inode);
            wait_on_inode(inode);
        }
    } while (inode->i_count);
    // 找到之后清空其内存
    memset(inode,0,sizeof(*inode));
    // 引用计数+1
    inode->i_count = 1;
    return inode;
}

// 获取管道inode
struct m_inode * get_pipe_inode(void)
{
    struct m_inode * inode;

    // 找一个空的inode
    if (!(inode = get_empty_inode()))
        return NULL;
    // 获取一个空闲内存页
    if (!(inode->i_size=get_free_page())) {
        inode->i_count = 0;
        return NULL;
    }
    // 引用计数设置为2，因为有两个进程要使用它
    inode->i_count = 2;    /* sum of readers/writers */
    // 将zone[0]和zone[1]设为0，why？
    PIPE_HEAD(*inode) = PIPE_TAIL(*inode) = 0;
    // 管道标志位设为1
    inode->i_pipe = 1;
    return inode;
}

// 读取/创建inode节点到内存中
struct m_inode * iget(int dev,int nr)
{
    struct m_inode * inode, * empty;

    if (!dev)
        panic("iget with dev==0");
    // 获取一个空的inode
    empty = get_empty_inode();
    // inode指向inode位图
    inode = inode_table;
    // 遍历inode位图
    while (inode < NR_INODE+inode_table) {
        // 匹配设备号和节点号
        if (inode->i_dev != dev || inode->i_num != nr) {
            inode++;
            continue;
        }
        // 匹配成功，则等待节点
        wait_on_inode(inode);
        // 如果资源变更了，则重新找
        if (inode->i_dev != dev || inode->i_num != nr) {
            inode = inode_table;
            continue;
        }
        // 引用计数+1
        inode->i_count++;
        // 如果是挂载系统
        if (inode->i_mount) {
            int i;

            // 查找挂载系统的盘号
            for (i = 0 ; i<NR_SUPER ; i++)
                // 如果找到了挂载盘，则跳出
                if (super_block[i].s_imount==inode)
                    break;
                // 如果没找到，则报错
                if (i >= NR_SUPER) {
                    printk("Mounted inode hasn't got sb\n");
                // 释放空inode节点
                if (empty)
                    iput(empty);
                return inode;
            }
            iput(inode);
            dev = super_block[i].s_dev;
            nr = ROOT_INO;
            inode = inode_table;
            continue;
        }
        // 找到了，就把空节点释放掉
        if (empty)
            iput(empty);
        return inode;
    }
    if (!empty)
        return (NULL);
    // 如果没找到inode，则使用empty创建inode
    inode=empty;
    inode->i_dev = dev;
    inode->i_num = nr;
    // 将inode加载到内存
    read_inode(inode);
    // 返回inode
    return inode;
}

// 读取inode
static void read_inode(struct m_inode * inode)
{
    struct super_block * sb;
    struct buffer_head * bh;
    int block;

    // 加锁inode
    lock_inode(inode);
    // 获取超级块
    if (!(sb=get_super(inode->i_dev)))
        panic("trying to read inode without dev");
    // 计算inode所在块号
    // 文件系统中前两个块通常用于存储超级块和根 inode。因此，从第三个块开始存储 inode 地图和块地图。
    // sb->s_imap_blocks：inode 地图的块数。inode 地图用于跟踪哪些 inode 已被分配。
    // sb->s_zmap_blocks：块地图的块数。块地图用于跟踪哪些数据块已被分配。
    // (inode->i_num-1)/INODES_PER_BLOCK：计算特定 inode 所在的块号。
    // 由于 inode 编号从 1 开始，所以减 1 以转换为从 0 开始的索引。然后除以每个块中可以存储的 inode 数量，得到该 inode 所在的块号。
    // 比如一个盘块可以存储4个inode，那么如果inode号是5，盘块号就是5/4=1，也就是在第二个盘块上。
    block = 2 + sb->s_imap_blocks + sb->s_zmap_blocks +
        (inode->i_num-1)/INODES_PER_BLOCK;
    // 根据设备号和块号，获取块表头
    if (!(bh=bread(inode->i_dev,block)))
        panic("unable to read i-node block");
    // 根据inode号，获取inode在块上的数据索引
    // 注意，上次是取整，这次是取余，所以inode号的取整表示块号，取余表示块中数据区位置
    // 这里注意，块头是放在块的起始处，但inode不是放在文件的起始处，而是集中放在块头后边，所以才能根据inode数组类型进行索引
    // 最后出参就是inode的内存地址
    // 还有，这里读出的只有硬盘上inode的信息，内存区域信息是空的
    *(struct d_inode *)inode =
        ((struct d_inode *)bh->b_data)
            [(inode->i_num-1)%INODES_PER_BLOCK];
    brelse(bh);
    // 解锁inode
    unlock_inode(inode);
}

// 写入磁盘
static void write_inode(struct m_inode * inode)
{
    struct super_block * sb;
    struct buffer_head * bh;
    int block;

    // 加锁inode
    lock_inode(inode);
    // 如果是无效inode，则解锁inode，返回
    if (!inode->i_dirt || !inode->i_dev) {
        unlock_inode(inode);
        return;
    }
    // 获取超级块
    if (!(sb=get_super(inode->i_dev)))
        panic("trying to write inode without device");
    // 计算当前inode节点的逻辑块号
    block = 2 + sb->s_imap_blocks + sb->s_zmap_blocks +
        (inode->i_num-1)/INODES_PER_BLOCK;
    if (!(bh=bread(inode->i_dev,block)))
        panic("unable to read i-node block");
    ((struct d_inode *)bh->b_data)
        [(inode->i_num-1)%INODES_PER_BLOCK] =
            *(struct d_inode *)inode;
    // 标记为已修改
    bh->b_dirt=1;
    inode->i_dirt=0;
    brelse(bh);
    unlock_inode(inode);
}
