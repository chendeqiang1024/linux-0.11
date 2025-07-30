/*
 *  linux/mm/memory.c
 *
 *  (C) 1991  Linus Torvalds
 */

/*
 * demand-loading started 01.12.91 - seems it is high on the list of
 * things wanted, and it should be easy to implement. - Linus
 */

/*
 * Ok, demand-loading was easy, shared pages a little bit tricker. Shared
 * pages started 02.12.91, seems to work. - Linus.
 *
 * Tested sharing by executing about 30 /bin/sh: under the old kernel it
 * would have taken more than the 6M I have free, but it worked well as
 * far as I could see.
 *
 * Also corrected some "invalidate()"s - I wasn't doing enough of them.
 */

/* 逻辑地址：
 *   相对于段的偏移地址
 * 线性地址：
 *   虚拟内存空间的绝对地址
 * 物理地址：
 *   物理内存空间的绝对地址
 */

#include <signal.h>

#include <asm/system.h>

#include <linux/sched.h>
#include <linux/head.h>
#include <linux/kernel.h>

volatile void do_exit(long code);

// 内存溢出，退出程序
static inline volatile void oom(void)
{
    printk("out of memory\n\r");
    do_exit(SIGSEGV);
}

/* 刷新页表TLB，更改CR3寄存器的页表
 * 这条指令将 eax 寄存器的值（0）移动到 CR3 寄存器，从而清空 CR3 寄存器的内容。
 * 清空 CR3 寄存器会导致 TLB 被刷新，因为 TLB 中的条目与 CR3 寄存器的值相关联。
 * 当 CR3 被清空时，TLB 中的所有条目都会失效。
 *
 * 刷新 TLB：
 *      当修改了页表或切换了进程的页目录时，需要刷新 TLB 以确保新的页表生效。
 *      清空 CR3 寄存器是一种简单且有效的刷新 TLB 的方法。
 */

#define invalidate() \
__asm__("movl %%eax,%%cr3"::"a" (0))

/* these are not to be changed without changing head.s etc */
// 这些改变时也要改变head.s
// 主内存（用户内存）的起始位置
#define LOW_MEM 0x100000
// 主内存大小15M，因为当前版本最大内存16M，前1M用于设备信息等
#define PAGING_MEMORY (15*1024*1024)
// 计算页数量，除以4K
#define PAGING_PAGES (PAGING_MEMORY>>12)
// 计算addr处的页数量
#define MAP_NR(addr) (((addr)-LOW_MEM)>>12)
// 标记为被使用
#define USED 100

// 计算addr是否在代码段
// (((addr)+4095)&~4095)是向上取整4k边界
// start_code表示代码段的起始地址，是绝对地址
// end_code表示代码段的结束地址，是相对地址
#define CODE_SPACE(addr) ((((addr)+4095)&~4095) < \
current->start_code + current->end_code)

static long HIGH_MEMORY = 0;

// 内存页拷贝
#define copy_page(from,to) \
__asm__("cld ; rep ; movsl"::"S" (from),"D" (to),"c" (1024):"cx","di","si")

// 页位图，大小为页数量
static unsigned char mem_map [ PAGING_PAGES ] = {0,};

/*
 * Get physical address of first (actually last :-) free page, and mark it
 * used. If no free pages left, return 0.
 */
// 获取空闲页
// 该函数仅是在mem_map寻找为0的位置，还没有建立线性地址和物理地址的映射关系。
// 返回值是物理地址
unsigned long get_free_page(void)
{
register unsigned long __res asm("ax");

__asm__("std ; repne ; scasb\n\t"
    "jne 1f\n\t"
    "movb $1,1(%%edi)\n\t"
    "sall $12,%%ecx\n\t"
    "addl %2,%%ecx\n\t"
    "movl %%ecx,%%edx\n\t"
    "movl $1024,%%ecx\n\t"
    "leal 4092(%%edx),%%edi\n\t"
    "rep ; stosl\n\t"
    "movl %%edx,%%eax\n"
    "1:"
    :"=a" (__res)
    :"0" (0),"i" (LOW_MEM),"c" (PAGING_PAGES),
    "D" (mem_map+PAGING_PAGES-1)
    :"di","cx","dx");
return __res;
}

/*
 * Free a page of memory at physical address 'addr'. Used by
 * 'free_page_tables()'
 */
// 释放内存页
void free_page(unsigned long addr)
{
    // 内核边界检测
    if (addr < LOW_MEM) return;
    // 溢出边界检测
    if (addr >= HIGH_MEMORY)
        panic("trying to free nonexistent page");
    // 计算相对用户空间的偏移量
    addr -= LOW_MEM;
    // 计算用户空间的页号
    addr >>= 12;
    // 如果引用计数大于0，则引用计数减一
    if (mem_map[addr]--) return;
    // 如果引用计数为0，则将引用计数置为0，因为刚才-1了
    mem_map[addr]=0;
    // 报错，释放空闲页
    panic("trying to free free page");
}

/*
 * This function frees a continuos block of page tables, as needed
 * by 'exit()'. As does copy_page_tables(), this handles only 4Mb blocks.
 */
// 释放连续的内存页，被exit()函数调用，只能处理4M块。
// 整体逻辑如下：
//
// 线性地址取高10位，是页目录索引
// 页目录项索引*4是页目录项偏移，即页目录项地址
// 页目录地址取值是页目录项
// 页目录项的高20位是页表地址的高20位，页目录项的低12位是控制位，
// 所以页目录项的低12位清0可获得页表的地址，
// 页表的地址取值可获得页表项，
// 页表项的高20位是页地址的高20位，页表项的低12位是控制位，
// 所以页表项的低12位清0可获得页地址
int free_page_tables(unsigned long from,unsigned long size)
{
    unsigned long *pg_table;
    unsigned long * dir, nr;

    // from是线性地址，因为函数用来释放页表的，一个页表能存储4M空间，
    // 所以释放的内存地址必须是4M对齐的
    // 检查from是否是4M地址对齐，如果是4M对齐则计算结果为0
    // 如果计算结果不为0，则报错
    if (from & 0x3fffff)
        panic("free_page_tables called with wrong alignment");
    // 如果地址为0，则报错
    if (!from)
        panic("Trying to free up swapper memory space");
    // size的单位是字节，向上取整4M倍数，就是最少释放4M，
    // 然后除以2^22=4^10^10=4M，得到页表数
    // 所以size从字节数被转化为页表数
    size = (size + 0x3fffff) >> 22;
    /* 
     * 计算from所在的页目录项地址
     *
     * from是线性地址，取高10位获得页目录项索引，
     * 页目录项索引*4获得页目录项偏移，因为页目录地址是_pg_dir = 0，
     * 所以页目录项偏移就是页目录项地址，
     *
     * (from>>20) & 0xffc 是获取高12位，然后将低2位清0，这相当于右移22位获得高10位，
     * 然后左移2位即乘以4,
     * 即等同于 (from >> 22) << 2，等同于(from >> 22) * 4，
     *
     * 所以最后的计算结果是dir=页目录项地址
     */
    dir = (unsigned long *) ((from>>20) & 0xffc); /* _pg_dir = 0 */
    // 遍历size个页表，1个页目录项=1个页表
    for ( ; size-->0 ; dir++) {
        // 页目录项地址取值*dir是页目录项
        // 如果页目录项的第0位不是1，表示页目录项失效，
        // 失效就不用释放了，继续释放下一个页表
        if (!(1 & *dir))
            continue;
        // 页目录项地址取值*dir是页目录项，
        // 页目录项的高20位是页表地址的高20位，页目录项的低12位是控制位，
        // 所以清除低12位，得到页表地址
        pg_table = (unsigned long *) (0xfffff000 & *dir);
        // 1个页表=1024个页
        for (nr=0 ; nr<1024 ; nr++) {
            // 页表地址取值是页表项，
            // 如果页表项0位是1，表示页表项有效
            if (1 & *pg_table)
                // 页表地址取值是页表项，
                // 页表项的高20位是页地址的高20位，页表项的低12位是控制位，
                // 所以清除低12位，得到页地址
                // 然后用free_page释放页地址
                free_page(0xfffff000 & *pg_table);
            // 页表项置0
            *pg_table = 0;
            // 换到下一个页表项地址
            pg_table++;
        }
        // 释放页目录项
        free_page(0xfffff000 & *dir);
        // 页目录项清0
        *dir = 0;
    }
    // 更新tlb中的页内存
    invalidate();
    return 0;
}

/*
 *  Well, here is one of the most complicated functions in mm. It
 * copies a range of linerar addresses by copying only the pages.
 * Let's hope this is bug-free, 'cause this one I don't want to debug :-)
 *
 * Note! We don't copy just any chunks of memory - addresses have to
 * be divisible by 4Mb (one page-directory entry), as this makes the
 * function easier. It's used only by fork anyway.
 *
 * NOTE 2!! When from==0 we are copying kernel space for the first
 * fork(). Then we DONT want to copy a full page-directory entry, as
 * that would lead to some serious memory waste - we just copy the
 * first 160 pages - 640kB. Even that is more than we need, but it
 * doesn't take any more memory - we don't copy-on-write in the low
 * 1 Mb-range, so the pages can be shared with the kernel. Thus the
 * special case for nr=xxxx.
 */
// 拷贝线性地址
int copy_page_tables(unsigned long from,unsigned long to,long size)
{
    unsigned long * from_page_table;
    unsigned long * to_page_table;
    unsigned long this_page;
    unsigned long * from_dir, * to_dir;
    unsigned long nr;

    // 检验地址是否4M对齐
    // 一次拷贝一个页表
    if ((from&0x3fffff) || (to&0x3fffff))
        panic("copy_page_tables called with wrong alignment");
    // 获取页目录项地址
    from_dir = (unsigned long *) ((from>>20) & 0xffc); /* _pg_dir = 0 */
    to_dir = (unsigned long *) ((to>>20) & 0xffc);
    // 计算页表数量
    size = ((unsigned) (size+0x3fffff)) >> 22;
    // 处理所有页表
    for( ; size-->0 ; from_dir++,to_dir++) {
        // 如果目标页目录项有效，表示页表已使用，则报错
        if (1 & *to_dir)
            panic("copy_page_tables: already exist");
        // 如果源页目录项无效，则继续
        if (!(1 & *from_dir))
            continue;
        // 获取源页表项地址
        from_page_table = (unsigned long *) (0xfffff000 & *from_dir);
        // 分配一个新页，返回值是物理地址
        if (!(to_page_table = (unsigned long *) get_free_page()))
            return -1;    /* Out of memory, see freeing */
        // 这里to_page_table是新页的物理地址
        // 然后将低3位置1，设置有效权限
        // 然后将新页地址存储到目标目录项中
        // 所以这一步是为目标页目录创建新目录项
        *to_dir = ((unsigned long) to_page_table) | 7;
        // 如果源地址是0，则复制0xA0个，why；否则复制1024个
        nr = (from==0)?0xA0:1024;
        // 拷贝一个页表，即1024个页
        for ( ; nr-- > 0 ; from_page_table++,to_page_table++) {
            // 将当前页表项记录为源页表项
            this_page = *from_page_table;
           // 如果第0位是0，则表示页表无效，退出
            if (!(1 & this_page))
                continue;
            // 清除写位，即设为只读权限
            this_page &= ~2;
            // 将当前页地址存入目标页表中
            // 这里就是共享内存了，也是用于写时复制的基础
            *to_page_table = this_page;
            // 如果当前页在用户空间
            if (this_page > LOW_MEM) {
                // 那么将只读权限的页再存入源页表中
                *from_page_table = this_page;
                // 计算用户空间地址
                this_page -= LOW_MEM;
                // 计算页号
                this_page >>= 12;
                // 设置页引用计数
                mem_map[this_page]++;
            }
        }
    }
    // 更新tlb
    invalidate();
    return 0;
}

/*
 * This function puts a page in memory at the wanted address.
 * It returns the physical address of the page gotten, 0 if
 * out of memory (either when trying to access page-table or
 * page.)
 */
// 将物理页映射到内存空间中
// page是页的物理地址
// address是线性地址
unsigned long put_page(unsigned long page,unsigned long address)
{
    unsigned long tmp, *page_table;

/* NOTE !!! This uses the fact that _pg_dir=0 */

    // 页地址边界检测
    if (page < LOW_MEM || page >= HIGH_MEMORY)
        printk("Trying to put page %p at %p\n",page,address);
    // 计算页号，查看引用计数是否为0
    if (mem_map[(page-LOW_MEM)>>12] != 1)
        printk("mem_map disagrees with %p at %p\n",page,address);
    // 获取页目录项指针
    page_table = (unsigned long *) ((address>>20) & 0xffc);
    // 如果页目录项有效
    if ((*page_table)&1)
        // 获取页表项指针
        page_table = (unsigned long *) (0xfffff000 & *page_table);
    else {
        // 如果页目录项无效，说明页表无效，则创建个页表
        // 首先分配个新页
        if (!(tmp=get_free_page()))
            return 0;
        // 设置新页权限为7
        // 然后将页表地址拷贝给页目录项
        *page_table = tmp|7;
        // 然后page_table指针指向页表地址，变成了页表项指针
        // 真是吐了，yue
        page_table = (unsigned long *) tmp;
    }
    // 线性地址右移12位，得到高20位，然后将高10位清0，得到低10，
    // 所以计算结果是得到了中10位，中10位是页表项偏移量，
    // 所以以下内容是在页表偏移量处存如页表项
    page_table[(address>>12) & 0x3ff] = page | 7;
/* no need for invalidate */
    // 返回物理页地址
    // 为啥不需要更新tlb，因为是直接操作的内存，而tlb是缓存同步到内存？
    return page;
}

// 解除页表的写保护权限
// table_entry就是页表，他的上级叫页目录
void un_wp_page(unsigned long * table_entry)
{
    unsigned long old_page,new_page;

    // 获取页表地址
    old_page = 0xfffff000 & *table_entry;
    // 如果页表地址有效
    if (old_page >= LOW_MEM && mem_map[MAP_NR(old_page)]==1) {
        // 设置页表项为可写
        *table_entry |= 2;
        // 更新页表
        invalidate();
        return;
    }
    // 如果页表无效，则申请一个新页
    if (!(new_page=get_free_page()))
        oom();
    // 如果原页地址是用户空间地址，则减少引用计数
    if (old_page >= LOW_MEM)
        mem_map[MAP_NR(old_page)]--;
    // 将新页存入页表中
    *table_entry = new_page | 7;
    // 更新页表
    invalidate();
    // 将原页内存拷贝到新页中
    copy_page(old_page,new_page);
}    

/*
 * This routine handles present pages, when users try to write
 * to a shared page. It is done by copying the page to a new address
 * and decrementing the shared-page counter for the old page.
 *
 * If it's in code space we exit with a segment error.
 */
void do_wp_page(unsigned long error_code,unsigned long address)
{
#if 0
/* we cannot do this yet: the estdio library writes to code space */
/* stupid, stupid. I really want the libc.a from GNU */
    if (CODE_SPACE(address))
        do_exit(SIGSEGV);
#endif
    un_wp_page((unsigned long *)
        (((address>>10) & 0xffc) + (0xfffff000 &
        *((unsigned long *) ((address>>20) &0xffc)))));

}

void write_verify(unsigned long address)
{
    unsigned long page;

    if (!( (page = *((unsigned long *) ((address>>20) & 0xffc)) )&1))
        return;
    page &= 0xfffff000;
    page += ((address>>10) & 0xffc);
    if ((3 & *(unsigned long *) page) == 1)  /* non-writeable, present */
        un_wp_page((unsigned long *) page);
    return;
}

void get_empty_page(unsigned long address)
{
    unsigned long tmp;

    if (!(tmp=get_free_page()) || !put_page(tmp,address)) {
        free_page(tmp);        /* 0 is ok - ignored */
        oom();
    }
}

/*
 * try_to_share() checks the page at address "address" in the task "p",
 * to see if it exists, and if it is clean. If so, share it with the current
 * task.
 *
 * NOTE! This assumes we have checked that p != current, and that they
 * share the same executable.
 */
static int try_to_share(unsigned long address, struct task_struct * p)
{
    unsigned long from;
    unsigned long to;
    unsigned long from_page;
    unsigned long to_page;
    unsigned long phys_addr;

    from_page = to_page = ((address>>20) & 0xffc);
    from_page += ((p->start_code>>20) & 0xffc);
    to_page += ((current->start_code>>20) & 0xffc);
/* is there a page-directory at from? */
    from = *(unsigned long *) from_page;
    if (!(from & 1))
        return 0;
    from &= 0xfffff000;
    from_page = from + ((address>>10) & 0xffc);
    phys_addr = *(unsigned long *) from_page;
/* is the page clean and present? */
    if ((phys_addr & 0x41) != 0x01)
        return 0;
    phys_addr &= 0xfffff000;
    if (phys_addr >= HIGH_MEMORY || phys_addr < LOW_MEM)
        return 0;
    to = *(unsigned long *) to_page;
    if (!(to & 1))
        if (to = get_free_page())
            *(unsigned long *) to_page = to | 7;
        else
            oom();
    to &= 0xfffff000;
    to_page = to + ((address>>10) & 0xffc);
    if (1 & *(unsigned long *) to_page)
        panic("try_to_share: to_page already exists");
/* share them: write-protect */
    *(unsigned long *) from_page &= ~2;
    *(unsigned long *) to_page = *(unsigned long *) from_page;
    invalidate();
    phys_addr -= LOW_MEM;
    phys_addr >>= 12;
    mem_map[phys_addr]++;
    return 1;
}

/*
 * share_page() tries to find a process that could share a page with
 * the current one. Address is the address of the wanted page relative
 * to the current data space.
 *
 * We first check if it is at all feasible by checking executable->i_count.
 * It should be >1 if there are other tasks sharing this inode.
 */
static int share_page(unsigned long address)
{
    struct task_struct ** p;

    if (!current->executable)
        return 0;
    if (current->executable->i_count < 2)
        return 0;
    for (p = &LAST_TASK ; p > &FIRST_TASK ; --p) {
        if (!*p)
            continue;
        if (current == *p)
            continue;
        if ((*p)->executable != current->executable)
            continue;
        if (try_to_share(address,*p))
            return 1;
    }
    return 0;
}

void do_no_page(unsigned long error_code,unsigned long address)
{
    int nr[4];
    unsigned long tmp;
    unsigned long page;
    int block,i;

    address &= 0xfffff000;
    tmp = address - current->start_code;
    if (!current->executable || tmp >= current->end_data) {
        get_empty_page(address);
        return;
    }
    if (share_page(tmp))
        return;
    if (!(page = get_free_page()))
        oom();
/* remember that 1 block is used for header */
    block = 1 + tmp/BLOCK_SIZE;
    for (i=0 ; i<4 ; block++,i++)
        nr[i] = bmap(current->executable,block);
    bread_page(page,current->executable->i_dev,nr);
    i = tmp + 4096 - current->end_data;
    tmp = page + 4096;
    while (i-- > 0) {
        tmp--;
        *(char *)tmp = 0;
    }
    if (put_page(page,address))
        return;
    free_page(page);
    oom();
}

void mem_init(long start_mem, long end_mem)
{
    int i;

	// 标记全局变量
    HIGH_MEMORY = end_mem;
	// 初始化内存位图为已使用
    for (i=0 ; i<PAGING_PAGES ; i++)
        mem_map[i] = USED;
	// 获取起始地址的页索引号
    i = MAP_NR(start_mem);
	// 重设end_mem为可用内存大小
    end_mem -= start_mem;
	// 重设end_mem为可用页数，除以4K
    end_mem >>= 12;
	// 将可用页数的内存设置为空闲
    while (end_mem-->0)
        mem_map[i++]=0;
}

void calc_mem(void)
{
    int i,j,k,free=0;
    long * pg_tbl;

    for(i=0 ; i<PAGING_PAGES ; i++)
        if (!mem_map[i]) free++;
    printk("%d pages free (of %d)\n\r",free,PAGING_PAGES);
    for(i=2 ; i<1024 ; i++) {
        if (1&pg_dir[i]) {
            pg_tbl=(long *) (0xfffff000 & pg_dir[i]);
            for(j=k=0 ; j<1024 ; j++)
                if (pg_tbl[j]&1)
                    k++;
            printk("Pg-dir[%d] uses %d pages\n",i,k);
        }
    }
}
