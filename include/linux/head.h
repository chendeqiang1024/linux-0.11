#ifndef _HEAD_H
#define _HEAD_H

typedef struct desc_struct {
    unsigned long a,b;
} desc_table[256];

extern unsigned long pg_dir[1024];
/* gdt，全局描述表，可搜索_gdt查找
 * NULL
 * 内核代码段
 * 内核数据段
 * 系统段
 * tss0
 * ldt0
 * tss1
 * ldt1
 * tss2
 * ldt2
 * ...
 *
 * ldt，局部描述表
 * 代码段
 * 数据段
 * ...
 */

/*  
 * gdt是256项，desc_table[256]，除去NULL、内核代码段、内核数据段、系统段，
 * 能运行的最大进程数：(256-4)/2=126个
 * 
 * 一个进程的虚拟内存空间是64M
 *
 * 所以可分配的最大地址为：
 *   64M*126=8G
 * Linux中最多运行进程数为NR_TASKS=64个，所以最大内存空间为：
 *   64M*64=4G
 */ 

extern desc_table idt,gdt;

#define GDT_NUL 0
#define GDT_CODE 1
#define GDT_DATA 2
#define GDT_TMP 3

#define LDT_NUL 0
#define LDT_CODE 1
#define LDT_DATA 2

#endif
