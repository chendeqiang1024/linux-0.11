/*
 *  linux/fs/super.c
 *
 *  (C) 1991  Linus Torvalds
 */

/*
 * super.c contains code to handle the super-block tables.
 */
#include <linux/config.h>
#include <linux/sched.h>
#include <linux/kernel.h>
#include <asm/system.h>

#include <errno.h>
#include <sys/stat.h>

int sync_dev(int dev);
void wait_for_keypress(void);

/* set_bit uses setb, as gas doesn't recognize setc */
// 虽然是set_bit，但实际是get_bit，返回当前值
#define set_bit(bitnr,addr) ({ \
register int __res __asm__("ax"); \
__asm__("bt %2,%3;setb %%al":"=a" (__res):"a" (0),"r" (bitnr),"m" (*(addr))); \
__res; })

// 全局变量，文件系统超级块数组，这个版本只能挂载8个文件系统
struct super_block super_block[NR_SUPER];
/* this is initialized in init/main.c */
int ROOT_DEV = 0;

static void lock_super(struct super_block * sb)
{
    cli();
    while (sb->s_lock)
        sleep_on(&(sb->s_wait));
    sb->s_lock = 1;
    sti();
}

static void free_super(struct super_block * sb)
{
    cli();
    sb->s_lock = 0;
    wake_up(&(sb->s_wait));
    sti();
}

static void wait_on_super(struct super_block * sb)
{
    cli();
    while (sb->s_lock)
        sleep_on(&(sb->s_wait));
    sti();
}

// 获取设备所在的超级块
struct super_block * get_super(int dev)
{
    struct super_block * s;

    if (!dev)
        return NULL;
	// s指向第0个超级块
    s = 0+super_block;
	// 遍历8个超级块
    while (s < NR_SUPER+super_block)
        // 找到设备号匹配的超级块
        if (s->s_dev == dev) {
            wait_on_super(s);
            if (s->s_dev == dev)
                // 返回超级块地址
                return s;
            s = 0+super_block;
        } else
            s++;
    return NULL;
}

// 释放内存中设备超级块
void put_super(int dev)
{
    struct super_block * sb;
    struct m_inode * inode;
    int i;

    // 根文件系统不能被释放
	// 根设备的设备号是0
    if (dev == ROOT_DEV) {
        printk("root diskette changed: prepare for armageddon\n\r");
        return;
    }
    // 获取设备的超级块
    if (!(sb = get_super(dev)))
        return;
    // 如果有挂载节点则返回
    if (sb->s_imount) {
        printk("Mounted disk changed - tssk, tssk\n\r");
        return;
    }
    // 加锁
    lock_super(sb);
    // 设备号清0
    sb->s_dev = 0;
    // 释放位图
    for(i=0;i<I_MAP_SLOTS;i++)
        brelse(sb->s_imap[i]);
    // 释放超级块
    for(i=0;i<Z_MAP_SLOTS;i++)
        brelse(sb->s_zmap[i]);
    // 释放内存块
    free_super(sb);
    return;
}

// 获取超级块，返回的是全局超级块中的地址
static struct super_block * read_super(int dev)
{
    struct super_block * s;
    struct buffer_head * bh;
    int i,block;

    if (!dev)
        return NULL;
    // 是否更新过磁盘
    check_disk_change(dev);
    // 查找超级块
    if (s = get_super(dev))
        return s;
	// 如果没找到超级块，则开始加载超级块
	// 首先查找一个空闲的超级块，这里说的是内存级别的
    for (s = 0+super_block ;; s++) {
		// 如果没有空闲的超级块则退出
        if (s >= NR_SUPER+super_block)
            return NULL;
		// 设备号是0，说明这个超级块没有被使用
        if (!s->s_dev)
            break;
    }
    // 初始化超级块部分内容，其余的变量等从设备上加载超级块后再填充
    s->s_dev = dev;
    s->s_isup = NULL;
    s->s_imount = NULL;
    s->s_time = 0;
    s->s_rd_only = 0;
    s->s_dirt = 0;
    // 加锁超级块
    lock_super(s);
	// 获取设备超级块的缓冲区
	// 第二个参数是块号，0是引导块，1是超级块
    if (!(bh = bread(dev,1))) {
        s->s_dev=0;
        free_super(s);
        return NULL;
    }
    // 将超级块信息拷贝到全局超级块表中
    *((struct d_super_block *) s) =
        *((struct d_super_block *) bh->b_data);
    brelse(bh);
    // 如果拷贝错了，则销毁退出
    if (s->s_magic != SUPER_MAGIC) {
        s->s_dev = 0;
        free_super(s);
        return NULL;
    }
    // 复位inode位图和块位图
    for (i=0;i<I_MAP_SLOTS;i++)
        s->s_imap[i] = NULL;
    for (i=0;i<Z_MAP_SLOTS;i++)
        s->s_zmap[i] = NULL;
    // 跳过前2个块，从第3块开始存inode位图和块位图
    block=2;
    // 分配i节点位图
    for (i=0 ; i < s->s_imap_blocks ; i++)
        if (s->s_imap[i]=bread(dev,block))
            block++;
        else
            break;
    // 分配块位图
    for (i=0 ; i < s->s_zmap_blocks ; i++)
        if (s->s_zmap[i]=bread(dev,block))
            block++;
        else
            break;
    // 如果分配错了，就释放并返回
    if (block != 2+s->s_imap_blocks+s->s_zmap_blocks) {
        for(i=0;i<I_MAP_SLOTS;i++)
            brelse(s->s_imap[i]);
        for(i=0;i<Z_MAP_SLOTS;i++)
            brelse(s->s_zmap[i]);
        s->s_dev=0;
        free_super(s);
        return NULL;
    }
    // inode和zone的第0位不用
    // 因为获取inode时成功返回inode号，失败返回0，但是如果成功获取0号也会返回0,
    // 产生了冲突，所以第0号不用
    s->s_imap[0]->b_data[0] |= 1;
    s->s_zmap[0]->b_data[0] |= 1;
    free_super(s);
    return s;
}

// 卸载文件系统
int sys_umount(char * dev_name)
{
    struct m_inode * inode;
    struct super_block * sb;
    int dev;

    // 根据设备名获取inode
    if (!(inode=namei(dev_name)))
        return -ENOENT;
    // 获取第一个逻辑块，第一个逻辑块存储的是设备号
    dev = inode->i_zone[0];
    // 不是块设备，则释放inode并返回错误
    if (!S_ISBLK(inode->i_mode)) {
        iput(inode);
        return -ENOTBLK;
    }
    // 如果是块设备，则释放inode并继续
    iput(inode);
    // 不允许卸载根文件系统
    if (dev==ROOT_DEV)
        return -EBUSY;
    // 获取超级块，如果没有挂载点则报错
    if (!(sb=get_super(dev)) || !(sb->s_imount))
        return -ENOENT;
    // 如果挂载点的挂载标记位为空，则打印警告，重复卸载
    if (!sb->s_imount->i_mount)
        printk("Mounted inode has i_mount=0\n");
    // 如果设备仍被使用，则返回错误
    for (inode=inode_table+0 ; inode<inode_table+NR_INODE ; inode++)
        if (inode->i_dev==dev && inode->i_count)
                return -EBUSY;
    // 挂载标记清零
    sb->s_imount->i_mount=0;
    // 释放挂载点inode，这会清空原文件内容吗？
    iput(sb->s_imount);
    // 清空指针
    sb->s_imount = NULL;
    // 释放根inode 
    iput(sb->s_isup);
    // 清空指针
    sb->s_isup = NULL;
    // 释放超级块
    put_super(dev);
    // 同步设备
    sync_dev(dev);
    return 0;
}

int sys_mount(char * dev_name, char * dir_name, int rw_flag)
{
    struct m_inode * dev_i, * dir_i;
    struct super_block * sb;
    int dev;

    if (!(dev_i=namei(dev_name)))
        return -ENOENT;
    dev = dev_i->i_zone[0];
    if (!S_ISBLK(dev_i->i_mode)) {
        iput(dev_i);
        return -EPERM;
    }
    iput(dev_i);
    if (!(dir_i=namei(dir_name)))
        return -ENOENT;
    if (dir_i->i_count != 1 || dir_i->i_num == ROOT_INO) {
        iput(dir_i);
        return -EBUSY;
    }
    if (!S_ISDIR(dir_i->i_mode)) {
        iput(dir_i);
        return -EPERM;
    }
    if (!(sb=read_super(dev))) {
        iput(dir_i);
        return -EBUSY;
    }
    if (sb->s_imount) {
        iput(dir_i);
        return -EBUSY;
    }
    if (dir_i->i_mount) {
        iput(dir_i);
        return -EPERM;
    }
    sb->s_imount=dir_i;
    dir_i->i_mount=1;
    dir_i->i_dirt=1;        /* NOTE! we don't iput(dir_i) */
    return 0;            /* we do that in umount */
}

// 挂载根文件系统
void mount_root(void)
{
    int i,free;
    struct super_block * p;
read_super    struct m_inode * mi;

    // 只支持32字节的inode类型
    if (32 != sizeof (struct d_inode))
        panic("bad i-node size");
    // 初始化文件表中文件数量为0
    for(i=0;i<NR_FILE;i++)
        file_table[i].f_count=0;
    // 根文件系统是否在软盘上
    if (MAJOR(ROOT_DEV) == 2) {
        printk("Insert root floppy and press ENTER");
        wait_for_keypress();
    }
    // 初始化所有磁盘
    for(p = &super_block[0] ; p < &super_block[NR_SUPER] ; p++) {
        p->s_dev = 0;
        p->s_lock = 0;
        p->s_wait = NULL;
    }
    // 获取根设备的超级块，也就是读取全局块表中的第一个超级块
    if (!(p=read_super(ROOT_DEV)))
        panic("Unable to mount root");
    // 获取第一个inode
    if (!(mi=iget(ROOT_DEV,ROOT_INO)))
        panic("Unable to read root i-node");
	// ??
    mi->i_count += 3 ;    /* NOTE! it is logically used 4 times, not 1 */
    // 设置父目录和挂载点都是自己，这就是根目录的标志，也是chroot的原理
    p->s_isup = p->s_imount = mi;
    // 设置当前进程的工作目录，之前可能是在内存文件系统中吧
    current->pwd = mi;
    // 设置当前进程的根目录，根目录可以不是根节点，这样就能chroot了
    current->root = mi;
    free=0;
    i=p->s_nzones;
    // 检测zmap空闲量并打印
    while (-- i >= 0)
        if (!set_bit(i&8191,p->s_zmap[i>>13]->b_data))
            free++;
    printk("%d/%d free blocks\n\r",free,p->s_nzones);
    free=0;
    i=p->s_ninodes+1;
    // 检测imap空闲量并打印
    while (-- i >= 0)
        if (!set_bit(i&8191,p->s_imap[i>>13]->b_data))
            free++;
    printk("%d/%d free inodes\n\r",free,p->s_ninodes);
}
