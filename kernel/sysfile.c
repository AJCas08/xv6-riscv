//
// File-system system calls.
// Mostly argument checking, since we don't trust
// user code, and calls into file.c and fs.c.
//

#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "stat.h"
#include "spinlock.h"
#include "proc.h"
#include "fs.h"
#include "sleeplock.h"
#include "file.h"
#include "fcntl.h"

// Fetch the nth word-sized system call argument as a file descriptor
// and return both the descriptor and the corresponding struct file.
static int
argfd(int n, int *pfd, struct file **pf)
{
  int fd;
  struct file *f;

  argint(n, &fd);
  if (fd < 0 || fd >= NOFILE || (f = myproc()->ofile[fd]) == 0)
    return -1;
  if (pfd)
    *pfd = fd;
  if (pf)
    *pf = f;
  return 0;
}

// Allocate a file descriptor for the given file.
// Takes over file reference from caller on success.
static int
fdalloc(struct file *f)
{
  int fd;
  struct proc *p = myproc();

  for (fd = 0; fd < NOFILE; fd++) {
    if (p->ofile[fd] == 0) {
      p->ofile[fd] = f;
      return fd;
    }
  }
  return -1;
}

uint64
sys_dup(void)
{
  struct file *f;
  int fd;

  if (argfd(0, 0, &f) < 0)
    return -1;
  if ((fd = fdalloc(f)) < 0)
    return -1;
  filedup(f);
  return fd;
}

uint64
sys_read(void)
{
  struct file *f;
  int n;
  uint64 p;

  argaddr(1, &p);
  argint(2, &n);
  if (argfd(0, 0, &f) < 0)
    return -1;
  return fileread(f, p, n);
}

uint64
sys_write(void)
{
  struct file *f;
  int n;
  uint64 p;

  argaddr(1, &p);
  argint(2, &n);
  if (argfd(0, 0, &f) < 0)
    return -1;

  return filewrite(f, p, n);
}

uint64
sys_close(void)
{
  int fd;
  struct file *f;

  if (argfd(0, &fd, &f) < 0)
    return -1;
  myproc()->ofile[fd] = 0;
  fileclose(f);
  return 0;
}

uint64
sys_fstat(void)
{
  struct file *f;
  uint64 st; // user pointer to struct stat

  argaddr(1, &st);
  if (argfd(0, 0, &f) < 0)
    return -1;
  return filestat(f, st);
}

// Create the path new as a link to the same inode as old.
uint64
sys_link(void)
{
  char name[DIRSIZ], new[MAXPATH], old[MAXPATH];
  struct inode *dp, *ip;

  if (argstr(0, old, MAXPATH) < 0 || argstr(1, new, MAXPATH) < 0)
    return -1;

  begin_op();
  if ((ip = namei(old)) == 0) {
    end_op();
    return -1;
  }

  ilock(ip);
  if (ip->type == T_DIR) {
    iunlockput(ip);
    end_op();
    return -1;
  }

  if (ip->nlink >= NLINK_MAX) {
    iunlockput(ip);
    end_op();
    return -1;
  }

  ip->nlink++;
  iupdate(ip);
  iunlock(ip);

  if ((dp = nameiparent(new, name)) == 0)
    goto bad;
  ilock(dp);
  // dp may have been unlinked while we resolved it; linking into an
  // orphaned directory leaks ip (itrunc discards the record without
  // dropping ip->nlink).  create() has the same guard.
  if (dp->nlink == 0) {
    iunlockput(dp);
    goto bad;
  }
  if (dp->dev != ip->dev || dirlink(dp, name, ip->inum) < 0) {
    iunlockput(dp);
    goto bad;
  }
  iunlockput(dp);
  iput(ip);

  end_op();

  return 0;

bad:
  ilock(ip);
  ip->nlink--;
  iupdate(ip);
  iunlockput(ip);
  end_op();
  return -1;
}

// Is the directory dp empty except for "." and ".." ?
static int
isdirempty(struct inode *dp)
{
  int off;
  struct dirent de;

  for (off = 2 * sizeof(de); off < dp->size; off += sizeof(de)) {
    if (readi(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
      panic("isdirempty: readi");
    if (de.inum != 0)
      return 0;
  }
  return 1;
}

uint64
sys_unlink(void)
{
  struct inode *ip, *dp;
  struct dirent de;
  char name[DIRSIZ], path[MAXPATH];
  uint off;

  if (argstr(0, path, MAXPATH) < 0)
    return -1;

  begin_op();
  if ((dp = nameiparent(path, name)) == 0) {
    end_op();
    return -1;
  }

  ilock(dp);

  // Cannot unlink "." or "..".
  if (namecmp(name, ".") == 0 || namecmp(name, "..") == 0)
    goto bad;

  if ((ip = dirlookup(dp, name, &off)) == 0)
    goto bad;
  ilock(ip);

  if (ip->nlink < 1)
    panic("unlink: nlink < 1");
  if (ip->type == T_DIR && !isdirempty(ip)) {
    iunlockput(ip);
    goto bad;
  }

  memset(&de, 0, sizeof(de));
  if (writei(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
    panic("unlink: writei");
  if (ip->type == T_DIR) {
    dp->nlink--;
    iupdate(dp);
  }
  iunlockput(dp);

  ip->nlink--;
  iupdate(ip);
  iunlockput(ip);

  end_op();

  return 0;

bad:
  iunlockput(dp);
  end_op();
  return -1;
}

static struct inode *
create(char *path, short type, short major, short minor)
{
  struct inode *ip, *dp;
  char name[DIRSIZ];

  if ((dp = nameiparent(path, name)) == 0)
    return 0;

  ilock(dp);

  if (dp->nlink == 0) {
    iunlockput(dp);
    return 0;
  }

  // a new directory's ".." would push dp->nlink past its maximum
  if (type == T_DIR && dp->nlink >= NLINK_MAX) {
    iunlockput(dp);
    return 0;
  }

  if ((ip = dirlookup(dp, name, 0)) != 0) {
    iunlockput(dp);
    ilock(ip);
    if (type == T_FILE && (ip->type == T_FILE || ip->type == T_DEVICE))
      return ip;
    iunlockput(ip);
    return 0;
  }

  if ((ip = ialloc(dp->dev, type)) == 0) {
    iunlockput(dp);
    return 0;
  }

  ilock(ip);
  ip->major = major;
  ip->minor = minor;
  ip->nlink = 1;
  iupdate(ip);

  if (type == T_DIR) { // Create . and .. entries.
    // No ip->nlink++ for ".": avoid cyclic ref count.
    if (dirlink(ip, ".", ip->inum) < 0 || dirlink(ip, "..", dp->inum) < 0)
      goto fail;
  }

  if (dirlink(dp, name, ip->inum) < 0)
    goto fail;

  if (type == T_DIR) {
    // now that success is guaranteed:
    dp->nlink++; // for ".."
    iupdate(dp);
  }

  iunlockput(dp);

  return ip;

fail:
  // something went wrong. de-allocate ip.
  ip->nlink = 0;
  iupdate(ip);
  iunlockput(ip);
  iunlockput(dp);
  return 0;
}

uint64
sys_open(void)
{
  char path[MAXPATH];
  int fd, omode;
  struct file *f;
  struct inode *ip;
  int n;

  argint(1, &omode);
  if ((n = argstr(0, path, MAXPATH)) < 0)
    return -1;

  begin_op();

  if (omode & O_CREATE) {
    ip = create(path, T_FILE, 0, 0);
    if (ip == 0) {
      end_op();
      return -1;
    }
  } else {
    if ((ip = namei(path)) == 0) {
      end_op();
      return -1;
    }
    ilock(ip);
    if (ip->type == T_DIR && omode != O_RDONLY) {
      iunlockput(ip);
      end_op();
      return -1;
    }
  }

  if (ip->type == T_DEVICE && (ip->major < 0 || ip->major >= NDEV)) {
    iunlockput(ip);
    end_op();
    return -1;
  }

  if ((f = filealloc()) == 0 || (fd = fdalloc(f)) < 0) {
    if (f)
      fileclose(f);
    iunlockput(ip);
    end_op();
    return -1;
  }

  if (ip->type == T_DEVICE) {
    f->type = FD_DEVICE;
    f->major = ip->major;
  } else {
    f->type = FD_INODE;
    f->off = 0;
  }
  f->ip = ip;
  f->readable = !(omode & O_WRONLY);
  f->writable = (omode & O_WRONLY) || (omode & O_RDWR);
  f->append = (omode & O_APPEND) != 0;

  if ((omode & O_TRUNC) && ip->type == T_FILE) {
    itrunc(ip);
  }

  iunlock(ip);
  end_op();

  return fd;
}

uint64
sys_mkdir(void)
{
  char path[MAXPATH];
  struct inode *ip;

  begin_op();
  if (argstr(0, path, MAXPATH) < 0 || (ip = create(path, T_DIR, 0, 0)) == 0) {
    end_op();
    return -1;
  }
  iunlockput(ip);
  end_op();
  return 0;
}

uint64
sys_mknod(void)
{
  struct inode *ip;
  char path[MAXPATH];
  int major, minor;

  begin_op();
  argint(1, &major);
  argint(2, &minor);
  if ((argstr(0, path, MAXPATH)) < 0 ||
      (ip = create(path, T_DEVICE, major, minor)) == 0) {
    end_op();
    return -1;
  }
  iunlockput(ip);
  end_op();
  return 0;
}

uint64
sys_chdir(void)
{
  char path[MAXPATH];
  struct inode *ip;
  struct proc *p = myproc();

  begin_op();
  if (argstr(0, path, MAXPATH) < 0 || (ip = namei(path)) == 0) {
    end_op();
    return -1;
  }
  ilock(ip);
  if (ip->type != T_DIR) {
    iunlockput(ip);
    end_op();
    return -1;
  }
  iunlock(ip);
  iput(p->cwd);
  end_op();
  p->cwd = ip;
  return 0;
}

uint64
sys_exec(void)
{
  char path[MAXPATH], *argv[MAXARG];
  int i;
  uint64 uargv, uarg;

  argaddr(1, &uargv);
  if (argstr(0, path, MAXPATH) < 0) {
    return -1;
  }
  memset(argv, 0, sizeof(argv));
  for (i = 0;; i++) {
    if (i >= NELEM(argv)) {
      goto bad;
    }
    if (fetchaddr(uargv + sizeof(uint64) * i, (uint64 *)&uarg) < 0) {
      goto bad;
    }
    if (uarg == 0) {
      argv[i] = 0;
      break;
    }
    argv[i] = kalloc();
    if (argv[i] == 0)
      goto bad;
    if (fetchstr(uarg, argv[i], PGSIZE) < 0)
      goto bad;
  }

  int ret = kexec(path, argv);

  for (i = 0; i < NELEM(argv) && argv[i] != 0; i++)
    kfree(argv[i]);

  return ret;

bad:
  for (i = 0; i < NELEM(argv) && argv[i] != 0; i++)
    kfree(argv[i]);
  return -1;
}

uint64
sys_pipe(void)
{
  uint64 fdarray; // user pointer to array of two integers
  struct file *rf, *wf;
  int fd0, fd1;
  struct proc *p = myproc();

  argaddr(0, &fdarray);
  if (pipealloc(&rf, &wf) < 0)
    return -1;
  fd0 = -1;
  if ((fd0 = fdalloc(rf)) < 0 || (fd1 = fdalloc(wf)) < 0) {
    if (fd0 >= 0)
      p->ofile[fd0] = 0;
    fileclose(rf);
    fileclose(wf);
    return -1;
  }
  if (copyout(p->pagetable, p->sz, fdarray, (char *)&fd0, sizeof(fd0)) < 0 ||
      copyout(p->pagetable, p->sz, fdarray + sizeof(fd0), (char *)&fd1,
              sizeof(fd1)) < 0) {
    p->ofile[fd0] = 0;
    p->ofile[fd1] = 0;
    fileclose(rf);
    fileclose(wf);
    return -1;
  }
  return 0;
}

// Serializes all renames. Taken BEFORE begin_op (see report).
struct sleeplock renamelock;

void
renameinit(void)
{
  initsleeplock(&renamelock, "rename");
}

// Return 1 if a == d or a is an ancestor of d, by walking ".." from d
// up to the root. Caller holds renamelock and NO inode locks, and is
// inside a transaction (iput may write).
static int
isancestor(struct inode *a, struct inode *d)
{
  struct inode *cur, *next;

  cur = idup(d);
  for(;;){
    if(cur->inum == a->inum){
      iput(cur);
      return 1;
    }
    if(cur->inum == ROOTINO){
      iput(cur);
      return 0;
    }
    ilock(cur);
    next = dirlookup(cur, "..", 0);
    iunlock(cur);
    iput(cur);
    if(next == 0)
      return 0;
    cur = next;
  }
}

// Overwrite the directory entry at offset off in dp (dp locked).
// inum 0 with name 0 clears the entry.
static void
writedirent(struct inode *dp, uint off, char *name, uint inum)
{
  struct dirent de;

  memset(&de, 0, sizeof(de));
  de.inum = inum;
  if(name)
    strncpy(de.name, name, DIRSIZ);
  if(writei(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
    panic("rename: writedirent");
}

uint64
sys_rename(void)
{
  char old[MAXPATH], new[MAXPATH], name1[DIRSIZ], name2[DIRSIZ];
  struct inode *dp1 = 0, *dp2 = 0, *ip = 0, *tp = 0;
  struct inode *x, *first, *second;
  uint off1, off2, dotdot;
  int isdir, ret = -1;

  if(argstr(0, old, MAXPATH) < 0 || argstr(1, new, MAXPATH) < 0)
    return -1;

  acquiresleep(&renamelock);
  begin_op();

  if((dp1 = nameiparent(old, name1)) == 0 ||
     (dp2 = nameiparent(new, name2)) == 0)
    goto out;
  if(namecmp(name1, ".") == 0 || namecmp(name1, "..") == 0 ||
     namecmp(name2, ".") == 0 || namecmp(name2, "..") == 0)
    goto out;

retry:
  // Phase 1: look up both names, holding one inode lock at a time.
  ilock(dp1);
  ip = dirlookup(dp1, name1, 0);
  iunlock(dp1);
  if(ip == 0)
    goto out;                       // old doesn't exist
  ilock(dp2);
  tp = dirlookup(dp2, name2, 0);    // may be 0
  iunlock(dp2);

  if(tp == ip){                     // same name or two hard links
    ret = 0;
    goto out;
  }

  ilock(ip);
  isdir = (ip->type == T_DIR);
  iunlock(ip);

  // Phase 2: tree checks. No inode locks held while walking "..".
  if(isdir && isancestor(ip, dp2))  // new is inside old's subtree
    goto out;
  if(tp && isancestor(tp, dp1))     // target is an ancestor of old
    goto out;                       // (non-empty or wrong type anyway)

  // Phase 3: lock the parents, ancestor first, else lower inum first.
  if(dp1 == dp2){
    first = dp1;
    second = 0;
  } else if(isancestor(dp1, dp2) ||
            (!isancestor(dp2, dp1) && dp1->inum < dp2->inum)){
    first = dp1;
    second = dp2;
  } else {
    first = dp2;
    second = dp1;
  }
  ilock(first);
  if(second)
    ilock(second);

  // Revalidate: create/unlink/link may have changed these names
  // between phase 1 and now. A deleted parent means fail.
  if(dp1->nlink == 0 || dp2->nlink == 0)
    goto unlock_parents;
  x = dirlookup(dp1, name1, &off1);
  if(x) iput(x);
  if(x != ip)
    goto relock;
  x = dirlookup(dp2, name2, &off2);
  if(x) iput(x);
  if(x != tp)
    goto relock;

  // Phase 4: lock the children, then do the last checks.
  ilock(ip);
  if(tp)
    ilock(tp);
  if(tp){
    if(isdir != (tp->type == T_DIR))
      goto unlock;                  // file <-> directory
    if(isdir && !isdirempty(tp))
      goto unlock;                  // non-empty target directory
  }

  // Phase 5: modify. The only write that can fail comes first.
  if(tp)
    writedirent(dp2, off2, name2, ip->inum);   // reuse tp's slot
  else if(dirlink(dp2, name2, ip->inum) < 0)
    goto unlock;                    // nothing else written yet
  writedirent(dp1, off1, 0, 0);     // remove old name

  if(isdir && dp1 != dp2){          // directory changes parent
    x = dirlookup(ip, "..", &dotdot);
    if(x == 0)
      panic("rename: no ..");
    iput(x);
    writedirent(ip, dotdot, "..", dp2->inum);
    dp1->nlink--;
    dp2->nlink++;
    iupdate(dp1);
    iupdate(dp2);
  }
  if(tp){
    if(isdir){                      // tp's ".." no longer links dp2
      dp2->nlink--;
      iupdate(dp2);
    }
    tp->nlink--;                    // freed at iput if no links + no fds
    iupdate(tp);
  }
  ret = 0;

unlock:
  if(tp)
    iunlock(tp);
  iunlock(ip);
unlock_parents:
  if(second)
    iunlock(second);
  iunlock(first);
out:
  if(tp)
    iput(tp);
  if(ip)
    iput(ip);
  if(dp2)
    iput(dp2);
  if(dp1)
    iput(dp1);
  end_op();
  releasesleep(&renamelock);
  return ret;

relock:
  if(second)
    iunlock(second);
  iunlock(first);
  iput(ip);
  if(tp)
    iput(tp);
  ip = tp = 0;
  goto retry;
}
