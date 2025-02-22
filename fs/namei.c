/*
 *  linux/fs/namei.c
 *
 *  (C) 1991  Linus Torvalds
 */

/*
 * Some corrections by tytso.
 */

#include <linux/sched.h>
#include <linux/kernel.h>
#include <asm/segment.h>

#include <string.h>
#include <fcntl.h>
#include <errno.h>
#include <const.h>
#include <sys/stat.h>

#define ACC_MODE(x) ("\004\002\006\377"[(x)&O_ACCMODE])

/*
 * comment out this line if you want names > NAME_LEN chars to be
 * truncated. Else they will be disallowed.
 */
/* #define NO_TRUNCATE */

#define MAY_EXEC 1
#define MAY_WRITE 2
#define MAY_READ 4

/*
 *    permission()
 *
 * is used to check for read/write/execute permissions on a file.
 * I don't know if we should look at just the euid or both euid and
 * uid, but that should be easily changed.
 */
// 判断是否有操作权限，主要根据用户id和组id
static int permission(struct m_inode * inode,int mask)
{
    // 获取权限模式
    // 文件类型（1） 拥有者权限（3） 用户组权限（3） 其他用户权限（3）
    int mode = inode->i_mode;

/* special case: not even root can read/write a deleted file */
    // 如果有设备号且没有硬链接，则返回
    if (inode->i_dev && !inode->i_nlinks)
        return 0;
    // 如果用户id有效
    else if (current->euid==inode->i_uid)
        // 则右移6位，获取用户id权限
        mode >>= 6;
    // 如果组id有效
    else if (current->egid==inode->i_gid)
        // 则右移3位，获取组id权限
        mode >>= 3;

    // 检验权限的有效性
    // mask是需要验证的权限
    // 这里取后三位验证和mask是否匹配
    // 如果匹配成功，或者是超级用户，就返回成功
    if (((mode & mask & 0007) == mask) || suser())
        return 1;
    // 否则返回失败
    return 0;
}

/*
 * ok, we cannot use strncmp, as the name is not in our data space.
 * Thus we'll have to use match. No big problem. Match also makes
 * some sanity tests.
 *
 * NOTE! unlike strncmp, match returns 1 for success, 0 for failure.
 */
// strncmp的替代函数
static int match(int len,const char * name,struct dir_entry * de)
{
    register int same __asm__("ax");

    if (!de || !de->inode || len > NAME_LEN)
        return 0;
    if (len < NAME_LEN && de->name[len])
        return 0;
    __asm__("cld\n\t"
        "fs ; repe ; cmpsb\n\t"
        "setz %%al"
        :"=a" (same)
        :"0" (0),"S" ((long) name),"D" ((long) de->name),"c" (len)
        :"cx","di","si");
    return same;
}

/*
 *    find_entry()
 *
 * finds an entry in the specified directory with the wanted name. It
 * returns the cache buffer in which the entry was found, and the entry
 * itself (as a parameter - res_dir). It does NOT read the inode of the
 * entry - you'll have to do that yourself if you want to.
 *
 * This also takes care of the few special cases due to '..'-traversal
 * over a pseudo-root and a mount point.
 */
// 在目录中查找条目
static struct buffer_head * find_entry(struct m_inode ** dir,
    const char * name, int namelen, struct dir_entry ** res_dir)
{
    int entries;
    int block,i;
    struct buffer_head * bh;
    struct dir_entry * de;
    struct super_block * sb;

#ifdef NO_TRUNCATE
    if (namelen > NAME_LEN)
        return NULL;
#else
    if (namelen > NAME_LEN)
        namelen = NAME_LEN;
#endif
    // 已存放的目录项数量
    entries = (*dir)->i_size / (sizeof (struct dir_entry));
    *res_dir = NULL;
    if (!namelen)
        return NULL;
/* check for '..', as we might have to do some "magic" for it */
    if (namelen==2 && get_fs_byte(name)=='.' && get_fs_byte(name+1)=='.') {
/* '..' in a pseudo-root results in a faked '.' (just change namelen) */
        // 如果是根目录，则将..修改为.
        if ((*dir) == current->root)
            namelen=1;
// 这段代码的作用是：当访问挂载点的父目录(..)时，应该切换到原文件系统向上返回，
// 比如挂载点是/mount/abc/，那么当访问挂载点abc的父目录时，正确的逻辑是切换到/mount目录下，
// 这段代码就是为了完成这个功能
        // 如果inode号是1，说明是文件系统的根目录
        else if ((*dir)->i_num == ROOT_INO) {
/* '..' over a mount-point results in 'dir' being exchanged for the mounted
   directory-inode. NOTE! We set mounted, so that we can iput the new dir */
            // 获取超级块
            sb=get_super((*dir)->i_dev);
            // 如果存在挂载点
            if (sb->s_imount) {
                // 释放挂载点的inode
                iput(*dir);
                // dir指向原目录
                (*dir)=sb->s_imount;
                // 引用计数+1
                (*dir)->i_count++;
            }
        }
    }
    // 获取第一个块号，如果是0则退出
    if (!(block = (*dir)->i_zone[0]))
        return NULL;
    // 获取第一个块号的表头
    if (!(bh = bread((*dir)->i_dev,block)))
        return NULL;
    i = 0;
    // 获取第一个条目指针
    de = (struct dir_entry *) bh->b_data;
    // 根据第一个条目指针，按数组形式遍历目录项下所有文件
    while (i < entries) {
        // 如果地址超出了第一个块大小
        if ((char *)de >= BLOCK_SIZE+bh->b_data) {
            brelse(bh);
            bh = NULL;
            // 将下一个块映射到内存，并读取块头
            if (!(block = bmap(*dir,i/DIR_ENTRIES_PER_BLOCK)) ||
                !(bh = bread((*dir)->i_dev,block))) {
                // 如果块号是0，或者表头是空，跳过这个块？
                i += DIR_ENTRIES_PER_BLOCK;
                continue;
            }
            // 指向新块的第一个目录项
            de = (struct dir_entry *) bh->b_data;
        }
        // 匹配字符串
        if (match(namelen,name,de)) {
            // 匹配成功则出参
            *res_dir = de;
            return bh;
        }
        de++;
        i++;
    }
    // 释放块头
    brelse(bh);
    return NULL;
}

/*
 *    add_entry()
 *
 * adds a file entry to the specified directory, using the same
 * semantics as find_entry(). It returns NULL if it failed.
 *
 * NOTE!! The inode part of 'de' is left at 0 - which means you
 * may not sleep between calling this and putting something into
 * the entry, as someone else might have used it while you slept.
 */
// 将目录项加入目录
static struct buffer_head * add_entry(struct m_inode * dir,
    const char * name, int namelen, struct dir_entry ** res_dir)
{
    int block,i;
    struct buffer_head * bh;
    struct dir_entry * de;

    *res_dir = NULL;
#ifdef NO_TRUNCATE
    if (namelen > NAME_LEN)
        return NULL;
#else
    if (namelen > NAME_LEN)
        namelen = NAME_LEN;
#endif
    if (!namelen)
        return NULL;
    // 获取第一个块号
    if (!(block = dir->i_zone[0]))
        return NULL;
    // 获取第一个块头
    if (!(bh = bread(dir->i_dev,block)))
        return NULL;
    i = 0;
    de = (struct dir_entry *) bh->b_data;
    // 遍历目录
    while (1) {
        // 遍历完一个块就换到下一个块
        if ((char *)de >= BLOCK_SIZE+bh->b_data) {
            brelse(bh);
            bh = NULL;
            // 没有空间了，就返回
            block = create_block(dir,i/DIR_ENTRIES_PER_BLOCK);
            if (!block)
                return NULL;
            if (!(bh = bread(dir->i_dev,block))) {
                i += DIR_ENTRIES_PER_BLOCK;
                continue;
            }
            de = (struct dir_entry *) bh->b_data;
        }
        // 找到下一个空位，这个条件就是判断下一个空位的
        if (i*sizeof(struct dir_entry) >= dir->i_size) {
            // 将inode标记为0，这样就能进入下一个if条件了
            de->inode=0;
            // 尺寸更新
            dir->i_size = (i+1)*sizeof(struct dir_entry);
            // 标记为已修改
            dir->i_dirt = 1;
            // 修改创建时间
            dir->i_ctime = CURRENT_TIME;
        }
        // 如果找到了空位
        if (!de->inode) {
            // 设置创建时间
            dir->i_mtime = CURRENT_TIME;
            // 设置文件名
            for (i=0; i < NAME_LEN ; i++)
                de->name[i]=(i<namelen)?get_fs_byte(name+i):0;
            // 标记为已修改
            bh->b_dirt = 1;
            // 出参条目
            *res_dir = de;
            return bh;
        }
        de++;
        i++;
    }
    brelse(bh);
    return NULL;
}

/*
 *    get_dir()
 *
 * Getdir traverses the pathname until it hits the topmost directory.
 * It returns NULL on failure.
 */
// 根据文件名获取inode节点
static struct m_inode * get_dir(const char * pathname)
{
    char c;
    const char * thisname;
    struct m_inode * inode;
    struct buffer_head * bh;
    int namelen,inr,idev;
    struct dir_entry * de;

    // 判断根节点
    if (!current->root || !current->root->i_count)
        panic("No root inode");
    // 判断当前目录
    if (!current->pwd || !current->pwd->i_count)
        panic("No cwd inode");
    // get_fs_byte是从用户空间拷贝到内核空间
    // 如果第一个字符是/，则说明是绝对路径
    if ((c=get_fs_byte(pathname))=='/') {
        // 将inode设为根节点
        inode = current->root;
        // 指向下一个字符
        pathname++;
    } else if (c)
        // 否则是相对路径
        inode = current->pwd;
    else
        // 如果是空，则直接返回
        return NULL;    /* empty name is bad */
    // 引用计数+1
    inode->i_count++;
    while (1) {
        thisname = pathname;
        // 如果不是目录，或者没有权限，则退出
        if (!S_ISDIR(inode->i_mode) || !permission(inode,MAY_EXEC)) {
            iput(inode);
            return NULL;
        }
        // 按/为分隔符，判断每级目录的有效性
        for(namelen=0;(c=get_fs_byte(pathname++))&&(c!='/');namelen++)
            /* nothing */ ;
        // 如果搜索完时路径存在，返回inode
        if (!c)
            return inode;
        // 获取当前路径名的条目，出参是de
        if (!(bh = find_entry(&inode,thisname,namelen,&de))) {
            iput(inode);
            return NULL;
        }
        // 获取inode号和设备号
        inr = de->inode;
        idev = inode->i_dev;
        brelse(bh);
        // 释放inode
        iput(inode);
        // 将inode指向新条目的inode
        if (!(inode = iget(idev,inr)))
            return NULL;
    }
}

/*
 *    dir_namei()
 *
 * dir_namei() returns the inode of the directory of the
 * specified name, and the name within that directory.
 */
// 获取目录名，同dirname命令
static struct m_inode * dir_namei(const char * pathname,
    int * namelen, const char ** name)
{
    char c;
    const char * basename;
    struct m_inode * dir;

    if (!(dir = get_dir(pathname)))
        return NULL;
    basename = pathname;
    // 找到最后一个/，并记录索引
    while (c=get_fs_byte(pathname++))
        if (c=='/')
            basename=pathname;
    // 出参name和len
    *namelen = pathname-basename-1;
    *name = basename;
    return dir;
}

/*
 *    namei()
 *
 * is used by most simple commands to get the inode of a specified name.
 * Open, link etc use their own routines, but this is enough for things
 * like 'chmod' etc.
 */
// 根据路径名获取inode
struct m_inode * namei(const char * pathname)
{
    const char * basename;
    int inr,dev,namelen;
    struct m_inode * dir;
    struct buffer_head * bh;
    struct dir_entry * de;

    // 判断父目录是否存在
    if (!(dir = dir_namei(pathname,&namelen,&basename)))
        return NULL;
    // 特殊情况
    if (!namelen)            /* special case: '/usr/' etc */
        return dir;
    // 获取条目信息
    bh = find_entry(&dir,basename,namelen,&de);
    if (!bh) {
        iput(dir);
        return NULL;
    }
    // 缓存节点号
    inr = de->inode;
    dev = dir->i_dev;
    brelse(bh);
    iput(dir);
    // 加载节点到缓存
    dir=iget(dev,inr);
    // 如果条目存在，则更新
    if (dir) {
        dir->i_atime=CURRENT_TIME;
        dir->i_dirt=1;
    }
    // 返回节点指针
    return dir;
}

/*
 *    open_namei()
 *
 * namei for open - this is in fact almost the whole open-routine.
 */
// 几乎全部的open操作
int open_namei(const char * pathname, int flag, int mode,
    struct m_inode ** res_inode)
{
    const char * basename;
    int inr,dev,namelen;
    struct m_inode * dir, *inode;
    struct buffer_head * bh;
    struct dir_entry * de;

    // 如果设置了截断，但没有设置访问模式，则设为只读模式
    if ((flag & O_TRUNC) && !(flag & O_ACCMODE))
        flag |= O_WRONLY;
    // 使用掩码值计算后9位，并清除文件类型位
    mode &= 0777 & ~current->umask;
    // 设置为普通文件类型
    mode |= I_REGULAR;
    // 判断目录有效性
    if (!(dir = dir_namei(pathname,&namelen,&basename)))
        return -ENOENT;
    if (!namelen) {            /* special case: '/usr/' etc */
        if (!(flag & (O_ACCMODE|O_CREAT|O_TRUNC))) {
            *res_inode=dir;
            return 0;
        }
        iput(dir);
        return -EISDIR;
    }
    // 获取条目信息
    bh = find_entry(&dir,basename,namelen,&de);
    // 如果没有块头，也即没有该文件
    if (!bh) {
        // 没指定创建，则返回
        if (!(flag & O_CREAT)) {
            iput(dir);
            return -ENOENT;
        }
        // 不是创建者，则返回
        if (!permission(dir,MAY_WRITE)) {
            iput(dir);
            return -EACCES;
        }
        // 以下是创建文件过程
        // 创建新节点
        inode = new_inode(dir->i_dev);
        if (!inode) {
            iput(dir);
            return -ENOSPC;
        }
        inode->i_uid = current->euid;
        inode->i_mode = mode;
        inode->i_dirt = 1;
        // 添加到目录
        bh = add_entry(dir,basename,namelen,&de);
        if (!bh) {
            inode->i_nlinks--;
            iput(inode);
            iput(dir);
            return -ENOSPC;
        }
        de->inode = inode->i_num;
        bh->b_dirt = 1;
        brelse(bh);
        iput(dir);
        *res_inode = inode;
        // 返回
        return 0;
    }
    // 如果找到了文件
    inr = de->inode;
    dev = dir->i_dev;
    // 释放资源
    brelse(bh);
    // 释放资源
    iput(dir);
    // 如果是可执行文件，返回
    if (flag & O_EXCL)
        return -EEXIST;
    // 获取/创建inode号失败
    if (!(inode=iget(dev,inr)))
        return -EACCES;
    // 如果是目录，或者没有访问权限，则返回
    if ((S_ISDIR(inode->i_mode) && (flag & O_ACCMODE)) ||
        !permission(inode,ACC_MODE(flag))) {
        iput(inode);
        return -EPERM;
    }
    // 更新访问时间
    inode->i_atime = CURRENT_TIME;
    // 如果指定了截断，则截断
    if (flag & O_TRUNC)
        truncate(inode);
    // 出参inode
    *res_inode = inode;
    // 返回成功
    return 0;
}

// 创建设备文件 
int sys_mknod(const char * filename, int mode, int dev)
{
    const char * basename;
    int namelen;
    struct m_inode * dir, * inode;
    struct buffer_head * bh;
    struct dir_entry * de;

    // 如果不是超级用户，则退出    
    if (!suser())
        return -EPERM;
    // 如果目录无效，则退出
    if (!(dir = dir_namei(filename,&namelen,&basename)))
        return -ENOENT;
    // 如果是目录，则退出
    if (!namelen) {
        iput(dir);
        return -ENOENT;
    }
    // 如果没有操作权限，则退出
    if (!permission(dir,MAY_WRITE)) {
        iput(dir);
        return -EPERM;
    }
    // 查找目录条目
    bh = find_entry(&dir,basename,namelen,&de);
    // 没找到则退出
    if (bh) {
        brelse(bh);
        iput(dir);
        return -EEXIST;
    }
    // 找到了就创建个新inode
    inode = new_inode(dir->i_dev);
    if (!inode) {
        iput(dir);
        return -ENOSPC;
    }
    // 设置操作模式
    inode->i_mode = mode;
    // 如果是块设备或者字符设备，将zone[0]设为设备号
    if (S_ISBLK(mode) || S_ISCHR(mode))
        inode->i_zone[0] = dev;
    // 更新时间
    inode->i_mtime = inode->i_atime = CURRENT_TIME;
    // 设置为已更新
    inode->i_dirt = 1;
    // 添加到目录
    bh = add_entry(dir,basename,namelen,&de);
    // 添加不了了则退出
    if (!bh) {
        iput(dir);
        inode->i_nlinks=0;
        iput(inode);
        return -ENOSPC;
    }
    // 设置inode号
    de->inode = inode->i_num;
    // 标记为已更新
    bh->b_dirt = 1;
    iput(dir);
    iput(inode);
    brelse(bh);
    return 0;
}

// 创建目录
int sys_mkdir(const char * pathname, int mode)
{
    const char * basename;
    int namelen;
    struct m_inode * dir, * inode;
    struct buffer_head * bh, *dir_block;
    struct dir_entry * de;

    if (!suser())
        return -EPERM;
    if (!(dir = dir_namei(pathname,&namelen,&basename)))
        return -ENOENT;
    if (!namelen) {
        iput(dir);
        return -ENOENT;
    }
    if (!permission(dir,MAY_WRITE)) {
        iput(dir);
        return -EPERM;
    }
    bh = find_entry(&dir,basename,namelen,&de);
    if (bh) {
        brelse(bh);
        iput(dir);
        return -EEXIST;
    }
    inode = new_inode(dir->i_dev);
    if (!inode) {
        iput(dir);
        return -ENOSPC;
    }
    // 目录的inode节点固定是32字节，why？
    inode->i_size = 32;
    inode->i_dirt = 1;
    inode->i_mtime = inode->i_atime = CURRENT_TIME;
    if (!(inode->i_zone[0]=new_block(inode->i_dev))) {
        iput(dir);
        inode->i_nlinks--;
        iput(inode);
        return -ENOSPC;
    }
    inode->i_dirt = 1;
    // 创建个块，放在i_zone[0]中
    if (!(dir_block=bread(inode->i_dev,inode->i_zone[0]))) {
        iput(dir);
        free_block(inode->i_dev,inode->i_zone[0]);
        inode->i_nlinks--;
        iput(inode);
        return -ERROR;
    }
    // 将块转换为目录
    de = (struct dir_entry *) dir_block->b_data;
    de->inode=inode->i_num;
    strcpy(de->name,".");
    de++;
    de->inode = dir->i_num;
    strcpy(de->name,"..");
    // 链接号为2
    inode->i_nlinks = 2;
    dir_block->b_dirt = 1;
    brelse(dir_block);
    // 设置目录权限
    inode->i_mode = I_DIRECTORY | (mode & 0777 & ~current->umask);
    inode->i_dirt = 1;
    // 添加到目录
    bh = add_entry(dir,basename,namelen,&de);
    if (!bh) {
        iput(dir);
        free_block(inode->i_dev,inode->i_zone[0]);
        inode->i_nlinks=0;
        iput(inode);
        return -ENOSPC;
    }
    // 设置节点号
    de->inode = inode->i_num;
    bh->b_dirt = 1;
    // 链接数+1
    dir->i_nlinks++;
    dir->i_dirt = 1;
    iput(dir);
    iput(inode);
    brelse(bh);
    return 0;
}

/*
 * routine to check that the specified directory is empty (for rmdir)
 */
// 检测目录是否为空
static int empty_dir(struct m_inode * inode)
{
    int nr,block;
    int len;
    struct buffer_head * bh;
    struct dir_entry * de;

    // 获取目录中成员数
    len = inode->i_size / sizeof (struct dir_entry);
    // 如果少于2个，或者zone[0]是空，或者zone[0]块无效，则返回0
    if (len<2 || !inode->i_zone[0] ||
        !(bh=bread(inode->i_dev,inode->i_zone[0]))) {
            printk("warning - bad directory on dev %04x\n",inode->i_dev);
        return 0;
    }
    // 如果成员项多于2个
    // 获取目录指针
    de = (struct dir_entry *) bh->b_data;
    // 第一项不是自己，或者第二项没有，或者名字不匹配，则返回0
    if (de[0].inode != inode->i_num || !de[1].inode || 
        strcmp(".",de[0].name) || strcmp("..",de[1].name)) {
            printk("warning - bad directory on dev %04x\n",inode->i_dev);
        return 0;
    }
    // 计数+2，跳到第三条
    nr = 2;
    de += 2;
    // 遍历剩余条目
    while (nr<len) {
        // 遍历完一个块后，换到另一个块
        if ((void *) de >= (void *) (bh->b_data+BLOCK_SIZE)) {
            brelse(bh);
            block=bmap(inode,nr/DIR_ENTRIES_PER_BLOCK);
            if (!block) {
                nr += DIR_ENTRIES_PER_BLOCK;
                continue;
            }
            if (!(bh=bread(inode->i_dev,block)))
                return 0;
            de = (struct dir_entry *) bh->b_data;
        }
        // 如果有inode
        if (de->inode) {
            // 则释放块
            brelse(bh);
            return 0;
        }
        de++;
        nr++;
    }
    brelse(bh);
    return 1;
}

// 删除目录
int sys_rmdir(const char * name)
{
    const char * basename;
    int namelen;
    struct m_inode * dir, * inode;
    struct buffer_head * bh;
    struct dir_entry * de;

    if (!suser())
        return -EPERM;
    if (!(dir = dir_namei(name,&namelen,&basename)))
        return -ENOENT;
    if (!namelen) {
        iput(dir);
        return -ENOENT;
    }
    if (!permission(dir,MAY_WRITE)) {
        iput(dir);
        return -EPERM;
    }
    // de是inode节点，bh是块头
    // de = bh->data
    // 所以，一个块只存一个东西？ 
    bh = find_entry(&dir,basename,namelen,&de);
    if (!bh) {
        iput(dir);
        return -ENOENT;
    }
    if (!(inode = iget(dir->i_dev, de->inode))) {
        iput(dir);
        brelse(bh);
        return -EPERM;
    }
    if ((dir->i_mode & S_ISVTX) && current->euid &&
        inode->i_uid != current->euid) {
        iput(dir);
        iput(inode);
        brelse(bh);
        return -EPERM;
    }
    if (inode->i_dev != dir->i_dev || inode->i_count>1) {
        iput(dir);
        iput(inode);
        brelse(bh);
        return -EPERM;
    }
    if (inode == dir) {    /* we may not delete ".", but "../dir" is ok */
        iput(inode);
        iput(dir);
        brelse(bh);
        return -EPERM;
    }
    if (!S_ISDIR(inode->i_mode)) {
        iput(inode);
        iput(dir);
        brelse(bh);
        return -ENOTDIR;
    }
    if (!empty_dir(inode)) {
        iput(inode);
        iput(dir);
        brelse(bh);
        return -ENOTEMPTY;
    }
    if (inode->i_nlinks != 2)
        printk("empty directory has nlink!=2 (%d)",inode->i_nlinks);
    de->inode = 0;
    bh->b_dirt = 1;
    // 释放块，块位图标记为空闲
    brelse(bh);
    // 清理节点内存
    inode->i_nlinks=0;
    inode->i_dirt=1;
    // 上级目录的链接数-1，一个成员一个链接啊
    dir->i_nlinks--;
    dir->i_ctime = dir->i_mtime = CURRENT_TIME;
    dir->i_dirt=1;
    // 上级目录的引用计数-1
    iput(dir);
    // 释放目录节点
    iput(inode);
    return 0;
}

// 解除引用
int sys_unlink(const char * name)
{
    const char * basename;
    int namelen;
    struct m_inode * dir, * inode;
    struct buffer_head * bh;
    struct dir_entry * de;

    if (!(dir = dir_namei(name,&namelen,&basename)))
        return -ENOENT;
    if (!namelen) {
        iput(dir);
        return -ENOENT;
    }
    if (!permission(dir,MAY_WRITE)) {
        iput(dir);
        return -EPERM;
    }
    bh = find_entry(&dir,basename,namelen,&de);
    if (!bh) {
        iput(dir);
        return -ENOENT;
    }
    if (!(inode = iget(dir->i_dev, de->inode))) {
        iput(dir);
        brelse(bh);
        return -ENOENT;
    }
    if ((dir->i_mode & S_ISVTX) && !suser() &&
        current->euid != inode->i_uid &&
        current->euid != dir->i_uid) {
        iput(dir);
        iput(inode);
        brelse(bh);
        return -EPERM;
    }
    if (S_ISDIR(inode->i_mode)) {
        iput(inode);
        iput(dir);
        brelse(bh);
        return -EPERM;
    }
    if (!inode->i_nlinks) {
        printk("Deleting nonexistent file (%04x:%d), %d\n",
            inode->i_dev,inode->i_num,inode->i_nlinks);
        inode->i_nlinks=1;
    }
    de->inode = 0;
    bh->b_dirt = 1;
    brelse(bh);
    // 链接数-1
    inode->i_nlinks--;
    inode->i_dirt = 1;
    inode->i_ctime = CURRENT_TIME;
    // 释放节点
    iput(inode);
    // 释放目录
    iput(dir);
    return 0;
}

// 链接文件
int sys_link(const char * oldname, const char * newname)
{
    struct dir_entry * de;
    struct m_inode * oldinode, * dir;
    struct buffer_head * bh;
    const char * basename;
    int namelen;

    //  获取旧节点
    oldinode=namei(oldname);
    if (!oldinode)
        return -ENOENT;
    if (S_ISDIR(oldinode->i_mode)) {
        iput(oldinode);
        return -EPERM;
    }
    // 获取新节点的父目录
    dir = dir_namei(newname,&namelen,&basename);
    if (!dir) {
        iput(oldinode);
        return -EACCES;
    }
    if (!namelen) {
        iput(oldinode);
        iput(dir);
        return -EPERM;
    }
    if (dir->i_dev != oldinode->i_dev) {
        iput(dir);
        iput(oldinode);
        return -EXDEV;
    }
    if (!permission(dir,MAY_WRITE)) {
        iput(dir);
        iput(oldinode);
        return -EACCES;
    }
    // 查找新节点的父目录
    bh = find_entry(&dir,basename,namelen,&de);
    if (bh) {
        brelse(bh);
        iput(dir);
        iput(oldinode);
        return -EEXIST;
    }
    // 将新节点添加到父目录
    bh = add_entry(dir,basename,namelen,&de);
    if (!bh) {
        iput(dir);
        iput(oldinode);
        return -ENOSPC;
    }
    // 将新节点的inode设为旧节点的inode
    de->inode = oldinode->i_num;
    bh->b_dirt = 1;
    brelse(bh);
    iput(dir);
    // 旧节点链接数+1
    oldinode->i_nlinks++;
    oldinode->i_ctime = CURRENT_TIME;
    oldinode->i_dirt = 1;
    iput(oldinode);
    return 0;
}
