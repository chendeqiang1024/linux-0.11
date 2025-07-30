/*
 *  linux/kernel/sched.c
 *
 *  (C) 1991  Linus Torvalds
 */

/*
 * 'sched.c' is the main kernel file. It contains scheduling primitives
 * (sleep_on, wakeup, schedule etc) as well as a number of simple system
 * call functions (type getpid(), which just extracts a field from
 * current-task
 */
#include <linux/sched.h>
#include <linux/kernel.h>
#include <linux/sys.h>
#include <linux/fdreg.h>
#include <asm/system.h>
#include <asm/io.h>
#include <asm/segment.h>

#include <signal.h>

#define _S(nr) (1<<((nr)-1))
#define _BLOCKABLE (~(_S(SIGKILL) | _S(SIGSTOP)))

// 查看任务信息
void show_task(int nr,struct task_struct * p)
{
	// 任务块固定为4K，减去任务结构体大小，就是剩余可用空间，也就是栈大小
    int i,j = 4096-sizeof(struct task_struct);

	// 显示任务编号，pid和运行状态
    printk("%d: pid=%d, state=%d, ",nr,p->pid,p->state);
    i=0;
	// p+1表示任务结构体的下一个地址
	// 转换为char指针，开始从下到上索引，查找空指针，也就是剩余可用空间
	// i用于统计剩余字节数
    while (i<j && !((char *)(p+1))[i])
        i++;
	// 显示剩余可用空间
    printk("%d (of %d) chars free in kernel stack\n\r",i,j);
}

// 查看所有任务信息
void show_stat(void)
{
    int i;

    for (i=0;i<NR_TASKS;i++)
        if (task[i])
            show_task(i,task[i]);
}

#define LATCH (1193180/HZ)

extern void mem_use(void);

extern int timer_interrupt(void);
extern int system_call(void);

// 任务块，使用stack[PAGE_SIZE]可以将任务块固定为1个页大小
// 当然，task大小不会超过1页
// 所以这个设计可以保证任务块大小固定为1页
union task_union {
    struct task_struct task;
    char stack[PAGE_SIZE];
};

// 初始化进程0
static union task_union init_task = {INIT_TASK,};

// jiffies，系统滴答时钟，每隔10ms滴答一次，并引发定时器中断
// 在中断服务中，jiffies自加，并调用do_timer函数
long volatile jiffies=0;
long startup_time=0;
// current是全局变量，指向当前进程，这里初始化为0号进程
struct task_struct *current = &(init_task.task);
struct task_struct *last_task_used_math = NULL;

struct task_struct * task[NR_TASKS] = {&(init_task.task), };

// 声明用户栈，右移2位相当于除以4，注意移位速度比除法快
// 不知道为什么是long类型，反正这个数组表示的是存储long类型，元素个数为4K/4，数组大小为4K
long user_stack [ PAGE_SIZE>>2 ] ;

// 初始化栈的地址为用户栈的最后一个元素地址，也就是说栈是从高往低走的
struct {
    long * a;
    short b;
    } stack_start = { & user_stack [PAGE_SIZE>>2] , 0x10 };
/*
 *  'math_state_restore()' saves the current math information in the
 * old math state array, and gets the new ones from the current task
 */
// 协处理器恢复函数，协处理器也是CPU
void math_state_restore()
{
    if (last_task_used_math == current)
        return;
    __asm__("fwait");
    if (last_task_used_math) {
        __asm__("fnsave %0"::"m" (last_task_used_math->tss.i387));
    }
    last_task_used_math=current;
    if (current->used_math) {
        __asm__("frstor %0"::"m" (current->tss.i387));
    } else {
        __asm__("fninit"::);
        current->used_math=1;
    }
}

/*
 *  'schedule()' is the scheduler function. This is GOOD CODE! There
 * probably won't be any reason to change this, as it should work well
 * in all circumstances (ie gives IO-bound processes good response etc).
 * The one thing you might take a look at is the signal-handler code here.
 *
 *   NOTE!!  Task 0 is the 'idle' task, which gets called when no other
 * tasks can run. It can not be killed, and it cannot sleep. The 'state'
 * information in task[0] is never used.
 */
// 调度函数
void schedule(void)
{
    int i,next,c;
    struct task_struct ** p;

/* check alarm, wake up any interruptible tasks that have got a signal */

	// 遍历任务列表
	// 这么长的代码都不加花括号，可真行！！
    for(p = &LAST_TASK ; p > &FIRST_TASK ; --p)
		// 如果有任务
        if (*p) {
			// 查看定时器值
			// 定时器设置的值是滴答值，所以如果定时器的到期值比当前滴答值小，就说明到期了
			// 设置定时器信号，并重置定时器
            if ((*p)->alarm && (*p)->alarm < jiffies) {
                    (*p)->signal |= (1<<(SIGALRM-1));
                    (*p)->alarm = 0;
                }
			// 如果任务的信号掩码中包含未被屏蔽的信号，并且任务处于可中断状态，则将任务的状态设置为运行状态（TASK_RUNNING）。
            if (((*p)->signal & ~(_BLOCKABLE & (*p)->blocked)) &&
            (*p)->state==TASK_INTERRUPTIBLE)
                (*p)->state=TASK_RUNNING;
		}

/* this is the scheduler proper: */
    // 选择下一个该调度的进程
    while (1) {
        c = -1;
        next = 0;
        i = NR_TASKS;
        p = &task[NR_TASKS];
        // 遍历任务
        while (--i) {
			// 是空就跳过
            if (!*--p)
                continue;
			// 如果任务是可运行状态
			// 查找最大计数值的任务
            if ((*p)->state == TASK_RUNNING && (*p)->counter > c)
                c = (*p)->counter, next = i;
        }
        // 如果有任务还有剩余时间片，则退出进行切换任务
        if (c) break;
		// 如果所有任务的时间片都是0，则遍历任务列表，重新分配计数值
        for(p = &LAST_TASK ; p > &FIRST_TASK ; --p)
            if (*p)
				// 为啥要右移1位，不是时间片为0了吗
				// 将任务的计数值分配为优先级数值
                (*p)->counter = ((*p)->counter >> 1) +
                        (*p)->priority;
    }
    // 任务切换
    switch_to(next);
}

// 暂停任务，Ctrl+C
// 可中断状态就是可以被修改状态？
int sys_pause(void)
{
    current->state = TASK_INTERRUPTIBLE;
    schedule();
    return 0;
}

// 不可中断睡眠，常用于同步唤醒所有等待任务
// sleep_on 使用 隐式栈结构 管理等待队列，入参是等待队列，但他只保存最后一个任务的指针，
// 唤醒时使用wake_up()函数，这会首先唤醒最后一个任务，然后执行schedule()以后的代码，开始递归唤醒上一个任务
void sleep_on(struct task_struct **p)
{
    struct task_struct *tmp;

	// 没有等待队列则退出
    if (!p)
        return;
	// 0号进程不可睡眠
    if (current == &(init_task.task))
        panic("task[0] trying to sleep");
	// 缓存队头
    tmp = *p;
	// 设置队头为当前任务
    *p = current;
	// 将当前任务设置为不可中断状态
    current->state = TASK_UNINTERRUPTIBLE;
	// 开始下一轮调度，因为当前任务不在调度状态，所以后面的代码执行不到了
	// 就因为后边的代码暂停了，所以形成了隐式链表
    schedule();
	// 如果tmp为空，表示链表遍历完毕
    if (tmp)
        tmp->state=0;
}

// 可中断睡眠，和上一个差不多
void interruptible_sleep_on(struct task_struct **p)
{
    struct task_struct *tmp;

    if (!p)
        return;
    if (current == &(init_task.task))
        panic("task[0] trying to sleep");
    tmp=*p;
    *p=current;
repeat:    current->state = TASK_INTERRUPTIBLE;
    schedule();
    if (*p && *p != current) {
        (**p).state=0;
        goto repeat;
    }
    *p=NULL;
    if (tmp)
        tmp->state=0;
}

// 唤醒任务
void wake_up(struct task_struct **p)
{
	// 将任务队列中最后一个任务状态设置为可运行状态
    if (p && *p) {
        (**p).state=0;
        *p=NULL;
    }
}

/*
 * OK, here are some floppy things that shouldn't be in the kernel
 * proper. They are here because the floppy needs a timer, and this
 * was the easiest way of doing it.
 */
static struct task_struct * wait_motor[4] = {NULL,NULL,NULL,NULL};
static int  mon_timer[4]={0,0,0,0};
static int moff_timer[4]={0,0,0,0};
unsigned char current_DOR = 0x0C;

int ticks_to_floppy_on(unsigned int nr)
{
    extern unsigned char selected;
    unsigned char mask = 0x10 << nr;

    if (nr>3)
        panic("floppy_on: nr>3");
    moff_timer[nr]=10000;        /* 100 s = very big :-) */
    cli();                /* use floppy_off to turn it off */
    mask |= current_DOR;
    if (!selected) {
        mask &= 0xFC;
        mask |= nr;
    }
    if (mask != current_DOR) {
        outb(mask,FD_DOR);
        if ((mask ^ current_DOR) & 0xf0)
            mon_timer[nr] = HZ/2;
        else if (mon_timer[nr] < 2)
            mon_timer[nr] = 2;
        current_DOR = mask;
    }
    sti();
    return mon_timer[nr];
}

void floppy_on(unsigned int nr)
{
    cli();
    while (ticks_to_floppy_on(nr))
        sleep_on(nr+wait_motor);
    sti();
}

void floppy_off(unsigned int nr)
{
    moff_timer[nr]=3*HZ;
}

void do_floppy_timer(void)
{
    int i;
    unsigned char mask = 0x10;

    for (i=0 ; i<4 ; i++,mask <<= 1) {
        if (!(mask & current_DOR))
            continue;
        if (mon_timer[i]) {
            if (!--mon_timer[i])
                wake_up(i+wait_motor);
        } else if (!moff_timer[i]) {
            current_DOR &= ~mask;
            outb(current_DOR,FD_DOR);
        } else
            moff_timer[i]--;
    }
}

#define TIME_REQUESTS 64

// 定时器链表
static struct timer_list {
    long jiffies;
    void (*fn)();
    struct timer_list * next;
} timer_list[TIME_REQUESTS], * next_timer = NULL;

// 设置定时器
void add_timer(long jiffies, void (*fn)(void))
{
    struct timer_list * p;

    if (!fn)
        return;
	// 关中断
    cli();
	// 如果定时<=0，直接触发回调函数
    if (jiffies <= 0)
        (fn)();
    else {
		// 找一个可用的索引
        for (p = timer_list ; p < timer_list + TIME_REQUESTS ; p++)
            if (!p->fn)
                break;
        if (p >= timer_list + TIME_REQUESTS)
            panic("No more time requests free");
        p->fn = fn;
        p->jiffies = jiffies;
        p->next = next_timer;
        next_timer = p;
		// 排序吧应该是
        while (p->next && p->next->jiffies < p->jiffies) {
            p->jiffies -= p->next->jiffies;
            fn = p->fn;
            p->fn = p->next->fn;
            p->next->fn = fn;
            jiffies = p->jiffies;
            p->jiffies = p->next->jiffies;
            p->next->jiffies = jiffies;
            p = p->next;
        }
    }
	// 开中断
    sti();
}

void do_timer(long cpl)
{
    extern int beepcount;
    extern void sysbeepstop(void);

    if (beepcount)
        if (!--beepcount)
            sysbeepstop();
    
    // cpl是特权级，这里用于统计用户态时间和内核态时间
    if (cpl)
        current->utime++;
    else
        current->stime++;

    if (next_timer) {
        next_timer->jiffies--;
        while (next_timer && next_timer->jiffies <= 0) {
            void (*fn)(void);
            
            fn = next_timer->fn;
            next_timer->fn = NULL;
            next_timer = next_timer->next;
            (fn)();
        }
    }
    // 软盘相关，过。
    if (current_DOR & 0xf0)
        do_floppy_timer();
    // 时间片-1，如果仍有时间片可用，则返回
    if ((--current->counter)>0) return;
    current->counter=0;
    if (!cpl) return;
    // 如果没有时间片可用，则在进程链表中选择一个进程继续调度。
    schedule();
}

int sys_alarm(long seconds)
{
    int old = current->alarm;

    if (old)
        old = (old - jiffies) / HZ;
    current->alarm = (seconds>0)?(jiffies+HZ*seconds):0;
    return (old);
}

int sys_getpid(void)
{
    return current->pid;
}

int sys_getppid(void)
{
    return current->father;
}

int sys_getuid(void)
{
    return current->uid;
}

int sys_geteuid(void)
{
    return current->euid;
}

int sys_getgid(void)
{
    return current->gid;
}

int sys_getegid(void)
{
    return current->egid;
}

int sys_nice(long increment)
{
    if (current->priority-increment>0)
        current->priority -= increment;
    return 0;
}

// 初始化任务调度，主要是设置全局描述表
void sched_init(void)
{
    int i;
    struct desc_struct * p;

    if (sizeof(struct sigaction) != 16)
        panic("Struct sigaction MUST be 16 bytes");
	// 写入任务状态描述符
    set_tss_desc(gdt+FIRST_TSS_ENTRY,&(init_task.task.tss));
	// 写入任务段布局描述符
    set_ldt_desc(gdt+FIRST_LDT_ENTRY,&(init_task.task.ldt));
    p = gdt+2+FIRST_TSS_ENTRY;
    // 初始化任务队列，1-64,不包括0号进程
    for(i=1;i<NR_TASKS;i++) {
        task[i] = NULL;
        p->a=p->b=0;
        p++;
        p->a=p->b=0;
        p++;
    }
/* Clear NT(Nested Task), so that we won't have troubles with that later on */
	// 清除NT标志位，NT 标志用于指示当前任务是否是通过嵌套任务机制（如 CALL 指令调用任务）进入的。
	// 如果 NT 标志被设置，表示当前任务是通过嵌套任务进入的；如果 NT 标志被清除，表示当前任务是通过普通的任务切换进入的。
    __asm__("pushfl ; andl $0xffffbfff,(%esp) ; popfl");
	// 设置任务寄存器为0，任务寄存器不是IP寄存器，而是TR寄存器，TR寄存器指向当前任务的状态段(TSS)
    ltr(0);
	// 设置局部描述符寄存器(LDTR)为0
	// TR和LDTR是任务切换用的，而CS:IP是任务执行进度用的
    lldt(0);
	// 设置时钟中断
    outb_p(0x36,0x43);        /* binary, mode 3, LSB/MSB, ch 0 */
    outb_p(LATCH & 0xff , 0x40);    /* LSB */
    outb(LATCH >> 8 , 0x40);    /* MSB */
    set_intr_gate(0x20,&timer_interrupt);
    // 启用时钟中断
	outb(inb_p(0x21)&~0x01,0x21);
	// 设置系统调用中断
    set_system_gate(0x80,&system_call);
}
