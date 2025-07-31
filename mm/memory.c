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

/* 物理地址：
 *   物理内存空间的绝对地址
 * 线性地址：
 *   虚拟内存空间的绝对地址
 * 逻辑地址：
 *   相对于用户空间的偏移地址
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
 *
 * CR3寄存器，存储的是页目录的基地址。
 *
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

// 页位图，大小为页数量，值为引用计数
// 内存映射的范围是用户空间范围，不包括内核空间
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
    // 边界检测
    if (addr < LOW_MEM) return;
    if (addr >= HIGH_MEMORY)
        panic("trying to free nonexistent page");
    // 计算逻辑地址，相对用户空间的偏移量
    addr -= LOW_MEM;
    // 计算逻辑页号
    addr >>= 12;
    // 如果引用计数大于0，则引用计数减一
    if (mem_map[addr]--) return;
	// 如果引用计数为0还在释放，则报错
    mem_map[addr]=0;
    panic("trying to free free page");
}

/*
 * This function frees a continuos block of page tables, as needed
 * by 'exit()'. As does copy_page_tables(), this handles only 4Mb blocks.
 */
/* 二级页表的划分方式
 *
 * 页目录是每个进程独有的，进程切换是将页目录地址加载到CR3寄存器中 
 * 所以不同进程的相同虚拟地址不会映射到同一个物理地址。
 * 
 * 32位系统，内存大小为4G。
 * 
 * 页目录占用1个页，4K大小，因为每个地址是32位(4字节)，所以页目录能存储4K/4=1K个一级页表(dir)。
 * 
 * 1个页表占用一个页大小，4K，每个地址占用32位(4字节)，所以一个页表能存储1K个二级页表(pg_table)。
 *
 * 1个二级页表中也是存储1K个页地址，所以所有二级页表能存储1K*1K=1M个页地址，
 * 每个页大小是4K，所以一共能存储1M*4K=4G大小。
 * 
 * 注意：二级页表中的项，存储的不只是页地址，而是物理地址页地址和权限位的组合值。
 * 
 * 线性地址的划分：
 * 高10位是一级页表索引，中10位是二级页表索引，低12位是页内偏移
 *
 * 在这段代码中，dir叫页目录，*dir叫页目录项，
 * pg_table叫页表，*pg_table叫页表项，也就是物理地址和权限位的组合。
 *
 */
// 释放一级页表，用于程序退出快速销毁内存用
int free_page_tables(unsigned long from,unsigned long size)
{
    unsigned long *pg_table;
    unsigned long * dir, nr;

	// 测试虚拟地址是否是4M对齐
	// 因为是释放页表，一个页表能存储1K*4K=4M的内存空间，所以是4M对齐
    if (from & 0x3fffff)
        panic("free_page_tables called with wrong alignment");
    // 如果地址为0，则报错
    if (!from)
        panic("Trying to free up swapper memory space");
	// 将size向上取整4M对齐，所以size是字节大小而不是页表数量
    size = (size + 0x3fffff) >> 22;
	// 获取一级
	// 一级页表中存储二级页表的地址，
	// 注释说页目录地址是地址0，
	// 因为页表大小是4M对齐的，所以右移20位是获取高12位，再对&0xffc进行4字节对齐
	// 就能获得页目录的索引，因为页目录地址是0，所以计算值直接就是索引值
    dir = (unsigned long *) ((from>>20) & 0xffc); /* _pg_dir = 0 */
    // 遍历size个页表，1个页目录项=1个页表
    for ( ; size-->0 ; dir++) {
		// 如果一级页表项的权限位是1,则无权操作
        if (!(1 & *dir))
            continue;
		// 获取页表地址，并4K对齐
		// 因为要释放整个一级页表，所以也不用查线性地址的中间10位判断二级页表索引值了
		// 而是直接释放所有二级页表
        pg_table = (unsigned long *) (0xfffff000 & *dir);
		// 遍历二级页表，即释放一个一级页表
        for (nr=0 ; nr<1024 ; nr++) {
			// 查看索引处权限位
            if (1 & *pg_table)
				// 获取索引处值，即获取到物理页地址，并4K对齐，最后释放内存
                free_page(0xfffff000 & *pg_table);
            // 页表项置0
            *pg_table = 0;
            // 换到下一个页表项地址
            pg_table++;
        }
        // 释放一级目录索引处内存
        free_page(0xfffff000 & *dir);
        // 一级目录索引处清0
        *dir = 0;
    }
    // 更新tlb中的页内存
	// 这会重置CR3寄存器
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
    if ((from&0x3fffff) || (to&0x3fffff))
        panic("copy_page_tables called with wrong alignment");
    // 获取页目录项地址，4M对齐
    from_dir = (unsigned long *) ((from>>20) & 0xffc); /* _pg_dir = 0 */
    to_dir = (unsigned long *) ((to>>20) & 0xffc);
    // size向上取整，4M对齐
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
		// 如果from是0，表示在fork，为了避免内存浪费，只复制前160个页表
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
			// to_page_table存储了from_page_table的指针，即共享内存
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
// 内存映射，映射page到address
// 因为是将page存到address页中，所以page应该是物理地址，address应该是虚拟地址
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
    // 获取一级页表
    page_table = (unsigned long *) ((address>>20) & 0xffc);
    // 获取二级页表，并判断是否有效
	// 如果有效，则获取二级页表
    if ((*page_table)&1)
        // 获取页表项指针
        page_table = (unsigned long *) (0xfffff000 & *page_table);
	// 如果页表项无效，则创建一级页表
    else {
        // 分配新页
        if (!(tmp=get_free_page()))
            return 0;
        // 设置新页权限为7
		// 将新页地址存入一级页表项中
        *page_table = tmp|7;
		// 将page_table指向新页地址值*tmp中，这表示本次的page_table作为二级页表使用了
		// 真吐了，命名不规范导致逻辑混乱
        page_table = (unsigned long *) tmp;
    }
    // 线性地址右移12位，得到高20位，然后将高10位清0，得到低10，
    // 所以计算结果是得到了线性地址的中10位，中10位是页表项（二级页表）的偏移量，
	// 然后将页表项的值设为page，并赋予权限7，即低3位设置1,表示页有效、可读写、用户态可访问
	// 0	P (Present)	1=页在物理内存中，0=页不在内存（触发缺页异常）
	// 1	R/W (Read/Write)	1=可读写，0=只读（若 CPU 处于内核态，此位忽略）
	// 2	U/S (User/Supervisor)	1=用户态可访问，0=仅内核态可访问
    page_table[(address>>12) & 0x3ff] = page | 7;
/* no need for invalidate */
	// 这个函数是处理缺页处理的一部分，之后会在un_wp_page()中刷新TLB，所以这里不需要刷新
    return page;
}

// 解除页表的写保护权限
void un_wp_page(unsigned long * table_entry)
{
    unsigned long old_page,new_page;

    // 从页表项获取页表地址
    old_page = 0xfffff000 & *table_entry;
    // 如果页表地址有效
    if (old_page >= LOW_MEM && mem_map[MAP_NR(old_page)]==1) {
        // 设置页表项为可写
        *table_entry |= 2;
        // 更新页表
		// 这都需要更新CR3，为啥上边的不用？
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
