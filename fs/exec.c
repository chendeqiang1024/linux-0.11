/*
 *  linux/fs/exec.c
 *
 *  (C) 1991  Linus Torvalds
 */

/*
 * #!-checking implemented by tytso.
 */

/*
 * Demand-loading implemented 01.12.91 - no need to read anything but
 * the header into memory. The inode of the executable is put into
 * "current->executable", and page faults do the actual loading. Clean.
 *
 * Once more I can proudly say that linux stood up to being changed: it
 * was less than 2 hours work to get demand-loading completely implemented.
 */

#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include <a.out.h>

#include <linux/fs.h>
#include <linux/sched.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <asm/segment.h>

extern int sys_exit(int exit_code);
extern int sys_close(int fd);

/*
 * MAX_ARG_PAGES defines the number of pages allocated for arguments
 * and envelope for the new program. 32 should suffice, this gives
 * a maximum env+arg of 128kB !
 */
#define MAX_ARG_PAGES 32

/*
 * create_tables() parses the env- and arg-strings in new user
 * memory and creates the pointer tables from them, and puts their
 * addresses on the "stack", returning the new stack pointer value.
 */
/* 解析环境变量和参数
 * 
 * 1. 申请环境变量内存空间
 * 2. 申请参数内存空间
 * 3. 写入环境变量
 * 4. 写入参数
 * 5. 返回栈顶指针
 */
static unsigned long * create_tables(char * p,int argc,int envc)
{
    unsigned long *argv,*envp;
    unsigned long * sp;

    // 将地址转化为4字节对齐地址
    // p是ldt后的位置
    sp = (unsigned long *) (0xfffffffc & (unsigned long) p);
    // 开辟envc个空间
    sp -= envc+1;
    // 设置envp指针
    envp = sp;
    // 开辟argc个空间
    sp -= argc+1;
    // 设置argv指针
    argv = sp;
    // 存放envp指针
    put_fs_long((unsigned long)envp,--sp);
    // 存放argv指针
    put_fs_long((unsigned long)argv,--sp);
    // 存放argc指针
    put_fs_long((unsigned long)argc,--sp);
    // 向argv地址写入argc个参数
    while (argc-->0) {
        put_fs_long((unsigned long) p,argv++);
        while (get_fs_byte(p++)) /* nothing */ ;
    }
    // 向尾部写入\0
    put_fs_long(0,argv);
    // 向envp地址写入envc个环境变量
    while (envc-->0) {
        put_fs_long((unsigned long) p,envp++);
        while (get_fs_byte(p++)) /* nothing */ ;
    }
    // 向结尾写入\0
    put_fs_long(0,envp);
    // 返回栈顶指针
    return sp;
}

/*
 * count() counts the number of arguments/envelopes
 */
// 获取参数个数
static int count(char ** argv)
{
    int i=0;
    char ** tmp;

    if (tmp = argv)
        // get_fs_long会在\0时返回，因此返回次数就是参数个数
        while (get_fs_long((unsigned long *) (tmp++)))
            i++;

    return i;
}

/*
 * 'copy_string()' copies argument/envelope strings from user
 * memory to free pages in kernel mem. These are in a format ready
 * to be put directly into the top of new user memory.
 *
 * Modified by TYT, 11/24/91 to add the from_kmem argument, which specifies
 * whether the string and the string array are from user or kernel segments:
 * 
 * from_kmem     argv *        argv **
 *    0          user space    user space
 *    1          kernel space  user space
 *    2          kernel space  kernel space
 * 
 * We do this by playing games with the fs segment register.  Since it
 * it is expensive to load a segment register, we try to avoid calling
 * set_fs() unless we absolutely have to.
 */
// 参数拷贝
// 用户传入的参数，通过内核读入放在栈顶
// 只使用fs寄存器，通过变换fs寄存器地址，来实现数据的拷贝
// 正常的话，要两个寄存器，一个源寄存器，一个目标寄存器
// argc和argv是要拷贝的内容
// page和p是目标地址和长度
// from_kmem是拷贝方式
static unsigned long copy_strings(int argc,char ** argv,unsigned long *page,
        unsigned long p, int from_kmem)
{
    char *tmp, *pag;
    int len, offset = 0;
    unsigned long old_fs, new_fs;

    if (!p)
        return 0;    /* bullet-proofing */
    // 获取内核态数据段指针
    new_fs = get_ds();
    // 获取用户态数据段指针
    // 注意：此时fs是在用户空间地址
    old_fs = get_fs();
    // 如果是从内核拷贝到内核，则fs切换到内核地址
    if (from_kmem==2)
        set_fs(new_fs);
    while (argc-- > 0) {
        // 如果是从内核空间拷贝到用户空间，则fs切换到内核空间地址
        if (from_kmem == 1)
            set_fs(new_fs);
        // 获取参数列表
        // 将argv转换为ulong指针，并移动argc个指针
        // 获取到最后一个参数地址
        // tmp是内核空间argv最后一个参数地址
        if (!(tmp = (char *)get_fs_long(((unsigned long *)argv)+argc)))
            panic("argc is wrong");
        // 如果是从内核空间拷贝到用户空间，则fs切换到用户空间地址
        if (from_kmem == 1)
            set_fs(old_fs);
        // 计算argv长度
        len=0;        /* remember zero-padding */
        do {
            len++;
        } while (get_fs_byte(tmp++));
        // 如果参数大于128K则返回
        if (p-len < 0) {    /* this shouldn't happen - 128kB */
            set_fs(old_fs);
            return 0;
        }
        while (len) {
            --p; --tmp; --len;
            if (--offset < 0) {
                // 获取页内偏移量
                offset = p % PAGE_SIZE;
                // 如果是拷贝到内核空间，则fs切换到用户空间
                if (from_kmem==2)
                    set_fs(old_fs);
                // 如果当前页用完，就分配新页
                if (!(pag = (char *) page[p/PAGE_SIZE]) &&
                    !(pag = (char *) page[p/PAGE_SIZE] =
                      (unsigned long *) get_free_page())) 
                    return 0;
                // 如果是拷贝到内核空间，则fs切换到内核空间
                if (from_kmem==2)
                    set_fs(new_fs);
            }
            // 将argv拷贝到页偏移处
            *(pag + offset) = get_fs_byte(tmp);
        }
    }
    // 如果是从内核空间拷贝到用户空间，则fs切换到用户空间地址
    if (from_kmem==2)
        set_fs(old_fs);
    return p;
}

// 变更ldt
static unsigned long change_ldt(unsigned long text_size,unsigned long * page)
{
    unsigned long code_limit,data_limit,code_base,data_base;
    int i;

    // PAGE_SIZE用来存放环境变量和参数列表
    code_limit = text_size+PAGE_SIZE -1;
    code_limit &= 0xFFFFF000;
    // 设置代码段大小，0x4000000=64M
    data_limit = 0x4000000;
    // 设置代码段基地址
    code_base = get_base(current->ldt[1]);
    // 设置数据段基地址
    data_base = code_base;
    // 设置代码段
    set_base(current->ldt[1],code_base);
    set_limit(current->ldt[1],code_limit);
    // 设置数据段
    set_base(current->ldt[2],data_base);
    set_limit(current->ldt[2],data_limit);
/* make sure fs points to the NEW data segment */
    __asm__("pushl $0x17\n\tpop %%fs"::);
    // 获取数据段结尾位置
    data_base += data_limit;
    // 拷贝page内容到数据段尾部，也就是新程序的环境变量和参数列表
    for (i=MAX_ARG_PAGES-1 ; i>=0 ; i--) {
        data_base -= PAGE_SIZE;
        if (page[i])
            put_page(page[i],data_base);
    }
    // 返回数据段长度
    return data_limit;
}

/*
 * 'do_execve()' executes a new program.
 */
// 替换程序，执行新程序
// 注意，这是a.out格式的程序，不是elf格式的程序
int do_execve(unsigned long * eip,long tmp,char * filename,
    char ** argv, char ** envp)
{
    struct m_inode * inode;
    struct buffer_head * bh;
    struct exec ex;
    unsigned long page[MAX_ARG_PAGES];
    int i,argc,envc;
    int e_uid, e_gid;
    int retval;
    // 是否加载过脚本文件
    int sh_bang = 0;
    // 定义环境变量和参数允许占用的最大字节
    // 4k*32-4=128K-4=124k
    unsigned long p=PAGE_SIZE*MAX_ARG_PAGES-4;

    /* eip[1]实际上就是要执行程序的cs寄存器值，以下是系统中断时的栈布局：
     * EAX        = 0x00
     * EBX        = 0x04
     * ECX        = 0x08
     * EDX        = 0x0C
     * FS         = 0x10
     * ES         = 0x14
     * DS         = 0x18
     * EIP        = 0x1C
     * CS         = 0x20
     * EFLAGS     = 0x24
     * OLDESP     = 0x28
     * OLDSS      = 0x2C
     *
     * 对于用户态的程序，TI字段为1，RPL=3，代码段的序号为1，因此cs寄存器的值为0x000f,
     * 因此如果eip[1] & 0xffff的值不是0
     *
     * |            段描述符索引          |TI | RPL |
     * 0x0017 = |0 0 0 0 0 0 0 0 0 0 0 1 0| 1 | 1 1 |
     * 0x000f = |0 0 0 0 0 0 0 0 0 0 0 0 1| 1 | 1 1 |
     */
    // cs寄存器咋了，不能用？
    if ((0xffff & eip[1]) != 0x000f)
        panic("execve called from supervisor mode");
    // 清除页表
    for (i=0 ; i<MAX_ARG_PAGES ; i++)    /* clear page-table */
        page[i]=0;
    // 获取可执行文件的inode
    if (!(inode=namei(filename)))        /* get executables inode */
        return -ENOENT;
    // 获取参数个数
    argc = count(argv);
    // 获取环境变量个数
    envc = count(envp);
    
restart_interp:
    // 如果不是普通文件类型则退出
    if (!S_ISREG(inode->i_mode)) {    /* must be regular file */
        retval = -EACCES;
        goto exec_error2;
    }
    // 获取inode访问模式
    i = inode->i_mode;
    // 如果文件uid不是0,则将有效uid设为文件的uid，否则设为当前进程的有效uid
    // 如果文件gid不是0,则将有效gid设为文件的gid，否则设为当前进程的有效gid
    e_uid = (i & S_ISUID) ? inode->i_uid : current->euid;
    e_gid = (i & S_ISGID) ? inode->i_gid : current->egid;
    // 如果当前进程的有效uid和文件的uid相等，则右移6位
    if (current->euid == inode->i_uid)
        i >>= 6;
    // 否则如果当前进程的有效组id和文件的组id相等，则右移3位
    else if (current->egid == inode->i_gid)
        i >>= 3;
    // 如果剩余位都是0，表示没有操作权限
    // 如果没有操作权限且不是超级用户
    // 以上两个条件，退出
    if (!(i & 1) &&
        !((inode->i_mode & 0111) && suser())) {
        retval = -ENOEXEC;
        goto exec_error2;
    }
    // 如果有执行权限，则加载文件到内存
    if (!(bh = bread(inode->i_dev,inode->i_zone[0]))) {
        retval = -EACCES;
        goto exec_error2;
    }
    // 获取数据指针
    // 转化为可执行文件头结构体
    ex = *((struct exec *) bh->b_data);    /* read exec-header */
    // 如果第一个字符是#，第二个字符是!，且还没有处理过脚本文件
    // 则加载脚本解释器
    if ((bh->b_data[0] == '#') && (bh->b_data[1] == '!') && (!sh_bang)) {
        /*
         * This section does the #! interpretation.
         * Sorta complicated, but hopefully it will work.  -TYT
         */

        char buf[1023], *cp, *interp, *i_name, *i_arg;
        unsigned long old_fs;

        // 拷贝块的剩余部分到buf
        strncpy(buf, bh->b_data+2, 1022);
        // 释放缓冲区
        brelse(bh);
        // 释放inode
        iput(inode);
        // 在结尾追加\0
        buf[1022] = '\0';
        // 查找换行符
        if (cp = strchr(buf, '\n')) {
            // 替换为\0
            *cp = '\0';
            // 搜索空白
            for (cp = buf; (*cp == ' ') || (*cp == '\t'); cp++);
        }
        // 如果没找到空白，说明!后边没有空白，返回错误
        if (!cp || *cp == '\0') {
            retval = -ENOEXEC; /* No interpreter name found */
            goto exec_error1;
        }
        // 记录解释器名起点, /bin/bash
        interp = i_name = cp;
        i_arg = 0;
        // 找到解释器名终点
        for ( ; *cp && (*cp != ' ') && (*cp != '\t'); cp++) {
             if (*cp == '/')
                i_name = cp+1;
        }
        if (*cp) {
            // 在结尾追加\0
            *cp++ = '\0';
            // 脚本解释器的参数起点
            i_arg = cp;
        }
        /*
         * OK, we've parsed out the interpreter name and
         * (optional) argument.
         */
        // 至此，我们解析了脚本解释器的名称和参数
        if (sh_bang++ == 0) {
            // 将环境变量和参数拷贝到用户空间的栈中
            p = copy_strings(envc, envp, page, p, 0);
            p = copy_strings(--argc, argv+1, page, p, 0);
        }
        /*
         * Splice in (1) the interpreter's name for argv[0]
         *           (2) (optional) argument to interpreter
         *           (3) filename of shell script
         *
         * This is done in reverse order, because of how the
         * user environment and arguments are stored.
         */
        // 将脚本文件名拷贝到用户空间
        p = copy_strings(1, &filename, page, p, 1);
        // 参数+1
        argc++;
        if (i_arg) {
            // 将脚本参数拷贝到内核空间
            p = copy_strings(1, &i_arg, page, p, 2);
            argc++;
        }
        // 将解释器名拷贝到内核空间
        p = copy_strings(1, &i_name, page, p, 2);
        argc++;
        if (!p) {
            retval = -ENOMEM;
            goto exec_error1;
        }
        /*
         * OK, now restart the process with the interpreter's inode.
         */
        // 现在使用解释器重新运行文件
        old_fs = get_fs();
        // 切换到内核空间
        // 此时内核空间有解释器名和参数
        set_fs(get_ds());
        // 获取解释器inode
        if (!(inode=namei(interp))) { /* get executables inode */
            set_fs(old_fs);
            retval = -ENOENT;
            goto exec_error1;
        }
        // 返回用户空间
        set_fs(old_fs);
        // 重新运行解释器
        // 原来的inode是脚本文件，现在的inode是解释器
        goto restart_interp;
    }
    brelse(bh);
    // 检查魔数
    if (N_MAGIC(ex) != ZMAGIC || ex.a_trsize || ex.a_drsize ||
        ex.a_text+ex.a_data+ex.a_bss>0x3000000 ||
        inode->i_size < ex.a_text+ex.a_data+ex.a_syms+N_TXTOFF(ex)) {
        retval = -ENOEXEC;
        goto exec_error2;
    }
    if (N_TXTOFF(ex) != BLOCK_SIZE) {
        printk("%s: N_TXTOFF != BLOCK_SIZE. See a.out.h.", filename);
        retval = -ENOEXEC;
        goto exec_error2;
    }
    // 如果没有执行过脚本文件，则退出
    if (!sh_bang) {
        p = copy_strings(envc,envp,page,p,0);
        p = copy_strings(argc,argv,page,p,0);
        if (!p) {
            retval = -ENOMEM;
            goto exec_error2;
        }
    }
/* OK, This is the point of no return */
    // 将进程的可执行文件改为脚本解释器
    if (current->executable)
        iput(current->executable);
    current->executable = inode;
    // 将所有信号处理函数置空
    for (i=0 ; i<32 ; i++)
        current->sigaction[i].sa_handler = NULL;
    // 关闭所有不继承的打开文件
    for (i=0 ; i<NR_OPEN ; i++)
        if ((current->close_on_exec>>i)&1)
            sys_close(i);
    // 复位标志位
    current->close_on_exec = 0;
    // 释放原进程的代码段和数据段
    // ldt[0]是占位符，什么也不存
    free_page_tables(get_base(current->ldt[1]),get_limit(0x0f));
    free_page_tables(get_base(current->ldt[2]),get_limit(0x17));
    // 释放协处理器
    if (last_task_used_math == current)
        last_task_used_math = NULL;
    current->used_math = 0;
    // 修改ldt
    p += change_ldt(ex.a_text,page)-MAX_ARG_PAGES*PAGE_SIZE;
    // 解析参数和环境变量 
    p = (unsigned long) create_tables((char *)p,argc,envc);
    // 设置堆指针，堆指针在下
    current->brk = ex.a_bss +
        (current->end_data = ex.a_data +
        (current->end_code = ex.a_text));
    // 设置栈指针，栈指针在上
    current->start_stack = p & 0xfffff000;
    // 将进程设为当前用户的uid和pid
    current->euid = e_uid;
    current->egid = e_gid;

    // 清空数据段开始之后到0xfff的内存空间
    // fs到底指向哪？用户空间分配的进程空间起点？
    i = ex.a_text+ex.a_data;
    while (i&0xfff)
        put_fs_byte(0,(char *) (i++));
    // 将eip指向程序入口点
    eip[0] = ex.a_entry;        /* eip, magic happens :-) */
    // 程序的栈地址
    eip[3] = p;            /* stack pointer */
    return 0;
exec_error2:
    iput(inode);
exec_error1:
    for (i=0 ; i<MAX_ARG_PAGES ; i++)
        free_page(page[i]);
    return(retval);
}
