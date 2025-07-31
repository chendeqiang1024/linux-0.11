/*
 *  linux/fs/buffer.c
 *
 *  (C) 1991  Linus Torvalds
 */

/*
 *  'buffer.c' implements the buffer-cache functions. Race-conditions have
 * been avoided by NEVER letting a interrupt change a buffer (except for the
 * data, of course), but instead letting the caller do it. NOTE! As interrupts
 * can wake up a caller, some cli-sti sequences are needed to check for
 * sleep-on-calls. These should be extremely quick, though (I hope).
 */

/*
 * NOTE! There is one discordant note here: checking floppies for
 * disk change. This is where it fits best, I think, as it should
 * invalidate changed floppy-disk-caches.
 */

#include <stdarg.h>
 
#include <linux/config.h>
#include <linux/sched.h>
#include <linux/kernel.h>
#include <asm/system.h>
#include <asm/io.h>

extern int end;
struct buffer_head * start_buffer = (struct buffer_head *) &end;
// 这就是缓冲区，所以缓冲区就是内核直接创建的数组
// 这个数组的特性是，存在于内核空间，用户空间无法访问到
struct buffer_head * hash_table[NR_HASH];
static struct buffer_head * free_list;
static struct task_struct * buffer_wait = NULL;
int NR_BUFFERS = 0;

static inline void wait_on_buffer(struct buffer_head * bh)
{
    // 关中断
    cli();
    // 等锁
    while (bh->b_lock)
        sleep_on(&bh->b_wait);
    // 开中断
    sti();
}

// 同步缓冲区
int sys_sync(void)
{
    int i;
    struct buffer_head * bh;

    // 同步inode数据
    sync_inodes();        /* write out inodes into buffers */
    bh = start_buffer;
    for (i=0 ; i<NR_BUFFERS ; i++,bh++) {
        wait_on_buffer(bh);
        if (bh->b_dirt)
            // 写磁盘
            ll_rw_block(WRITE,bh);
    }
    return 0;
}

int sync_dev(int dev)
{
    int i;
    struct buffer_head * bh;

    bh = start_buffer;
    for (i=0 ; i<NR_BUFFERS ; i++,bh++) {
        if (bh->b_dev != dev)
            continue;
        wait_on_buffer(bh);
        if (bh->b_dev == dev && bh->b_dirt)
            ll_rw_block(WRITE,bh); // 发送写指令
    }
    // 同步inode数据
    sync_inodes();
    bh = start_buffer;
    for (i=0 ; i<NR_BUFFERS ; i++,bh++) {
        if (bh->b_dev != dev)
            continue;
        wait_on_buffer(bh);
        if (bh->b_dev == dev && bh->b_dirt)
            ll_rw_block(WRITE,bh);
    }
    return 0;
}

void inline invalidate_buffers(int dev)
{
    int i;
    struct buffer_head * bh;

    bh = start_buffer;
    for (i=0 ; i<NR_BUFFERS ; i++,bh++) {
        if (bh->b_dev != dev)
            continue;
        wait_on_buffer(bh);
        if (bh->b_dev == dev)
            bh->b_uptodate = bh->b_dirt = 0;
    }
}

/*
 * This routine checks whether a floppy has been changed, and
 * invalidates all buffer-cache-entries in that case. This
 * is a relatively slow routine, so we have to try to minimize using
 * it. Thus it is called only upon a 'mount' or 'open'. This
 * is the best way of combining speed and utility, I think.
 * People changing diskettes in the middle of an operation deserve
 * to loose :-)
 *
 * NOTE! Although currently this is only for floppies, the idea is
 * that any additional removable block-device will use this routine,
 * and that mount/open needn't know that floppies/whatever are
 * special.
 */
void check_disk_change(int dev)
{
    int i;

	// 设备号0是根设备
	// 设备号2是软盘
    if (MAJOR(dev) != 2)
        return;
    if (!floppy_change(dev & 0x03))
        return;
    for (i=0 ; i<NR_SUPER ; i++)
        if (super_block[i].s_dev == dev)
            put_super(super_block[i].s_dev);
    invalidate_inodes(dev);
    invalidate_buffers(dev);
}

#define _hashfn(dev,block) (((unsigned)(dev^block))%NR_HASH)
#define hash(dev,block) hash_table[_hashfn(dev,block)]

static inline void remove_from_queues(struct buffer_head * bh)
{
/* remove from hash-queue */
    if (bh->b_next)
        bh->b_next->b_prev = bh->b_prev;
    if (bh->b_prev)
        bh->b_prev->b_next = bh->b_next;
    if (hash(bh->b_dev,bh->b_blocknr) == bh)
        hash(bh->b_dev,bh->b_blocknr) = bh->b_next;
/* remove from free list */
    if (!(bh->b_prev_free) || !(bh->b_next_free))
        panic("Free block list corrupted");
    bh->b_prev_free->b_next_free = bh->b_next_free;
    bh->b_next_free->b_prev_free = bh->b_prev_free;
    if (free_list == bh)
        free_list = bh->b_next_free;
}

static inline void insert_into_queues(struct buffer_head * bh)
{
/* put at end of free list */
    bh->b_next_free = free_list;
    bh->b_prev_free = free_list->b_prev_free;
    free_list->b_prev_free->b_next_free = bh;
    free_list->b_prev_free = bh;
/* put the buffer in new hash-queue if it has a device */
    bh->b_prev = NULL;
    bh->b_next = NULL;
    if (!bh->b_dev)
        return;
    bh->b_next = hash(bh->b_dev,bh->b_blocknr);
    hash(bh->b_dev,bh->b_blocknr) = bh;
    bh->b_next->b_prev = bh;
}

// 获取一个块缓冲区
static struct buffer_head * find_buffer(int dev, int block)
{        
    struct buffer_head * tmp;

    // 遍历哈希表
    for (tmp = hash(dev,block) ; tmp != NULL ; tmp = tmp->b_next)
        // 处理冲突情况，比如桶是1024时，异或结果是1和1025时就会发生冲突，
        // 因此通过再次判断输入条件，解决冲突，确保结果的正确性
        if (tmp->b_dev==dev && tmp->b_blocknr==block)
            return tmp;
    return NULL;
}

/*
 * Why like this, I hear you say... The reason is race-conditions.
 * As we don't lock buffers (unless we are readint them, that is),
 * something might happen to it while we sleep (ie a read-error
 * will force it bad). This shouldn't really happen currently, but
 * the code is ready.
 */
struct buffer_head * get_hash_table(int dev, int block)
{
    struct buffer_head * bh;

    for (;;) {
        // 查找缓冲区指针
        if (!(bh=find_buffer(dev,block)))
            return NULL;
        bh->b_count++;
        // 等待缓冲区空闲
        wait_on_buffer(bh);
        // 唤醒后，确保没有其他进程更改了缓冲区
        if (bh->b_dev == dev && bh->b_blocknr == block)
            return bh;
        bh->b_count--;
    }
}

/*
 * Ok, this is getblk, and it isn't very clear, again to hinder
 * race-conditions. Most of the code is seldom used, (ie repeating),
 * so it should be much more efficient than it looks.
 *
 * The algoritm is changed: hopefully better, and an elusive bug removed.
 */
// 获取设备块的缓冲区头
#define BADNESS(bh) (((bh)->b_dirt<<1)+(bh)->b_lock)
struct buffer_head * getblk(int dev,int block)
{
    struct buffer_head * tmp, * bh;

repeat:
	// 查看超级块对应的的缓冲区
    if (bh = get_hash_table(dev,block))
        return bh;
    // 如果还没有缓冲区，则寻找一个合适的缓冲区
    // free_list全局变量，空闲链表
    tmp = free_list;
    do {
        // 如果在使用中，则跳过
        if (tmp->b_count)
            continue;
        // 找到最小编号的缓冲区，防止重复使用同一个区域？
        if (!bh || BADNESS(tmp)<BADNESS(bh)) {
            bh = tmp;
            if (!BADNESS(tmp))
                break;
        }
/* and repeat until we find something good */
    } while ((tmp = tmp->b_next_free) != free_list);
    // 如果没找到合适的缓冲区，则睡眠，等待有空闲缓冲区
    if (!bh) {
        sleep_on(&buffer_wait);
        goto repeat;
    }
    // 等待使用缓冲区
    wait_on_buffer(bh);
    // 如果唤醒后发现缓冲区又被占用了（抢占失败），则重新查找缓冲区
    if (bh->b_count)
        goto repeat;
    // 如果拿到了缓冲区，且有脏数据
    while (bh->b_dirt) {
        // 同步磁盘数据
        sync_dev(bh->b_dev);
        wait_on_buffer(bh);
        if (bh->b_count)
            goto repeat;
    }
/* NOTE!! While we slept waiting for this block, somebody else might */
/* already have added "this" block to the cache. check it */
    // 当睡眠结束后，如果有进程抢先使用了缓冲区，则重新寻找缓冲区
    if (find_buffer(dev,block))
        goto repeat;
/* OK, FINALLY we know that this buffer is the only one of it's kind, */
/* and that it's unused (b_count=0), unlocked (b_lock=0), and clean */
    // 终于拿到缓冲区了，标记为使用中
    bh->b_count=1;
    // 重置脏标记
    bh->b_dirt=0;
    // 重置更新标记
    bh->b_uptodate=0;
    // 移除旧表头，无论在使用链表还是空闲链表中
    remove_from_queues(bh);
    bh->b_dev=dev;
    bh->b_blocknr=block;
    // 插入新表头到空闲链表的对尾
    insert_into_queues(bh);
    // 返回新缓冲区
    return bh;
}

// 释放块，释放不是清除，表示不使用了
void brelse(struct buffer_head * buf)
{
    if (!buf)
        return;
    wait_on_buffer(buf);
    // 引用计数-1
    if (!(buf->b_count--))
        panic("Trying to free free buffer");
    // 唤醒等待进程
    wake_up(&buffer_wait);
}

/* [读入设备块到缓冲区]
 *
 * 在 Linux 文件系统中，磁盘被划分为固定大小的块（block），通常为 1024 字节（1KB）或更大。
 * 文件系统通过块来读写磁盘数据，而不是直接操作字节。
 * 为了提高性能，Linux 内核会将磁盘块缓存到内存中，这样可以减少磁盘 I/O 操作的次数。
 * buffer_head 就是用来管理这些磁盘块缓存的数据结构。
 *
 * 每个 buffer_head 结构对应一个磁盘块的缓存副本。它保存了磁盘块的内容以及与该块相关的元信息。
 * buffer_head 包含了许多标志（flags），用于跟踪块的状态，例如：
 * - 是否已经被读取到内存中。
 * - 是否有未写入磁盘的脏数据（dirty data）。
 * - 是否正在被读取或写入。
 */
struct buffer_head * bread(int dev,int block)
{
    struct buffer_head * bh;

    // 获取块对应的缓冲区，这个函数会自动新建块缓冲区
    if (!(bh=getblk(dev,block)))
        panic("bread: getblk returned NULL\n");
    // 如果缓冲区已更新数据，说明之前有对应的缓冲区，直接返回
    if (bh->b_uptodate)
        return bh;
    // 如果未更新，说明是新映射的缓冲区，读数据
    ll_rw_block(READ,bh);
    wait_on_buffer(bh);
    if (bh->b_uptodate)
        return bh;
    brelse(bh);
    return NULL;
}

// 拷贝数据
#define COPYBLK(from,to) \
__asm__("cld\n\t" \
    "rep\n\t" \
    "movsl\n\t" \
    ::"c" (BLOCK_SIZE/4),"S" (from),"D" (to) \
    :"cx","di","si")

/*
 * bread_page reads four buffers into memory at the desired address. It's
 * a function of its own, as there is some speed to be got by reading them
 * all at the same time, not waiting for one to be read, and then another
 * etc.
 */
// 读4块，即1页
void bread_page(unsigned long address,int dev,int b[4])
{
    struct buffer_head * bh[4];
    int i;

    for (i=0 ; i<4 ; i++)
        if (b[i]) {
            if (bh[i] = getblk(dev,b[i]))
                if (!bh[i]->b_uptodate)
                    ll_rw_block(READ,bh[i]);
        } else
            bh[i] = NULL;
    for (i=0 ; i<4 ; i++,address += BLOCK_SIZE)
        if (bh[i]) {
            wait_on_buffer(bh[i]);
            if (bh[i]->b_uptodate)
                COPYBLK((unsigned long) bh[i]->b_data,address);
            brelse(bh[i]);
        }
}

/*
 * Ok, breada can be used as bread, but additionally to mark other
 * blocks for reading as well. End the argument list with a negative
 * number.
 */
struct buffer_head * breada(int dev,int first, ...)
{
    va_list args;
    struct buffer_head * bh, *tmp;

    va_start(args,first);
    if (!(bh=getblk(dev,first)))
        panic("bread: getblk returned NULL\n");
    if (!bh->b_uptodate)
        ll_rw_block(READ,bh);
    while ((first=va_arg(args,int))>=0) {
        tmp=getblk(dev,first);
        if (tmp) {
            if (!tmp->b_uptodate)
                ll_rw_block(READA,bh);
            tmp->b_count--;
        }
    }
    va_end(args);
    wait_on_buffer(bh);
    if (bh->b_uptodate)
        return bh;
    brelse(bh);
    return (NULL);
}

// 初始化缓冲区
void buffer_init(long buffer_end)
{
    struct buffer_head * h = start_buffer;
    void * b;
    int i;

	// 如果结束地址是1M，则设置缓冲区大小为640K
    if (buffer_end == 1<<20)
        b = (void *) (640*1024);
    else
        b = (void *) buffer_end;
	// 初始化缓冲区
	// b是缓冲区结束地址，h是缓冲区头，一个缓冲区占用1块大小
	// 缓冲区头集中放在缓冲区起始处，所以缓冲区头h从下往上写，缓冲区块b从上往下初始化
	// 循环结束条件是：下一个初始化块地址小于下一个缓冲区头地址
    while ( (b -= BLOCK_SIZE) >= ((void *) (h+1)) ) {
        h->b_dev = 0;
        h->b_dirt = 0;
        h->b_count = 0;
        h->b_lock = 0;
        h->b_uptodate = 0;
        h->b_wait = NULL;
        h->b_next = NULL;
        h->b_prev = NULL;
        h->b_data = (char *) b;
        h->b_prev_free = h-1;
        h->b_next_free = h+1;
        h++;
        NR_BUFFERS++;
        if (b == (void *) 0x100000)
            b = (void *) 0xA0000;
    }
	// 撤回缓冲区头地址
    h--;
	// 设置空闲链表起始地址
    free_list = start_buffer;
	// 循环链表，标记第一个链表的前一个地址是最后一个链表
    free_list->b_prev_free = h;
	// 标记最后一个链表的下一个链表是第一个链表
    h->b_next_free = free_list;
	// 初始化哈希表
    for (i=0;i<NR_HASH;i++)
        hash_table[i]=NULL;
}    
