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
#include "memlayout.h"

// Fetch the nth word-sized system call argument as a file descriptor
// and return both the descriptor and the corresponding struct file.
static int
argfd(int n, int *pfd, struct file **pf)
{
  int fd;
  struct file *f;

  argint(n, &fd);
  if(fd < 0 || fd >= NOFILE || (f=myproc()->ofile[fd]) == 0)
    return -1;
  if(pfd)
    *pfd = fd;
  if(pf)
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

  for(fd = 0; fd < NOFILE; fd++){
    if(p->ofile[fd] == 0){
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

  if(argfd(0, 0, &f) < 0)
    return -1;
  if((fd=fdalloc(f)) < 0)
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
  if(argfd(0, 0, &f) < 0)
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
  if(argfd(0, 0, &f) < 0)
    return -1;

  return filewrite(f, p, n);
}

uint64
sys_close(void)
{
  int fd;
  struct file *f;

  if(argfd(0, &fd, &f) < 0)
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
  if(argfd(0, 0, &f) < 0)
    return -1;
  return filestat(f, st);
}

// Create the path new as a link to the same inode as old.
uint64
sys_link(void)
{
  char name[DIRSIZ], new[MAXPATH], old[MAXPATH];
  struct inode *dp, *ip;

  if(argstr(0, old, MAXPATH) < 0 || argstr(1, new, MAXPATH) < 0)
    return -1;

  begin_op();
  if((ip = namei(old)) == 0){
    end_op();
    return -1;
  }

  ilock(ip);
  if(ip->type == T_DIR){
    iunlockput(ip);
    end_op();
    return -1;
  }

  ip->nlink++;
  iupdate(ip);
  iunlock(ip);

  if((dp = nameiparent(new, name)) == 0)
    goto bad;
  ilock(dp);
  if(dp->dev != ip->dev || dirlink(dp, name, ip->inum) < 0){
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

  for(off=2*sizeof(de); off<dp->size; off+=sizeof(de)){
    if(readi(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
      panic("isdirempty: readi");
    if(de.inum != 0)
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

  if(argstr(0, path, MAXPATH) < 0)
    return -1;

  begin_op();
  if((dp = nameiparent(path, name)) == 0){
    end_op();
    return -1;
  }

  ilock(dp);

  // Cannot unlink "." or "..".
  if(namecmp(name, ".") == 0 || namecmp(name, "..") == 0)
    goto bad;

  if((ip = dirlookup(dp, name, &off)) == 0)
    goto bad;
  ilock(ip);

  if(ip->nlink < 1)
    panic("unlink: nlink < 1");
  if(ip->type == T_DIR && !isdirempty(ip)){
    iunlockput(ip);
    goto bad;
  }

  memset(&de, 0, sizeof(de));
  if(writei(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
    panic("unlink: writei");
  if(ip->type == T_DIR){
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

static struct inode*
create(char *path, short type, short major, short minor)
{
  struct inode *ip, *dp;
  char name[DIRSIZ];

  if((dp = nameiparent(path, name)) == 0)
    return 0;

  ilock(dp);

  if((ip = dirlookup(dp, name, 0)) != 0){
    iunlockput(dp);
    ilock(ip);
    if(type == T_FILE && (ip->type == T_FILE || ip->type == T_DEVICE))
      return ip;
    iunlockput(ip);
    return 0;
  }

  if((ip = ialloc(dp->dev, type)) == 0){
    iunlockput(dp);
    return 0;
  }

  ilock(ip);
  ip->major = major;
  ip->minor = minor;
  ip->nlink = 1;
  iupdate(ip);

  if(type == T_DIR){  // Create . and .. entries.
    // No ip->nlink++ for ".": avoid cyclic ref count.
    if(dirlink(ip, ".", ip->inum) < 0 || dirlink(ip, "..", dp->inum) < 0)
      goto fail;
  }

  if(dirlink(dp, name, ip->inum) < 0)
    goto fail;

  if(type == T_DIR){
    // now that success is guaranteed:
    dp->nlink++;  // for ".."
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
  if((n = argstr(0, path, MAXPATH)) < 0)
    return -1;

  begin_op();

  if(omode & O_CREATE){
    ip = create(path, T_FILE, 0, 0);
    if(ip == 0){
      end_op();
      return -1;
    }
  } else {
    if((ip = namei(path)) == 0){
      end_op();
      return -1;
    }
    ilock(ip);
    if(ip->type == T_DIR && omode != O_RDONLY){
      iunlockput(ip);
      end_op();
      return -1;
    }
  }

  if(ip->type == T_DEVICE && (ip->major < 0 || ip->major >= NDEV)){
    iunlockput(ip);
    end_op();
    return -1;
  }

  if((f = filealloc()) == 0 || (fd = fdalloc(f)) < 0){
    if(f)
      fileclose(f);
    iunlockput(ip);
    end_op();
    return -1;
  }

  if(ip->type == T_DEVICE){
    f->type = FD_DEVICE;
    f->major = ip->major;
  } else {
    f->type = FD_INODE;
    f->off = 0;
  }
  f->ip = ip;
  f->readable = !(omode & O_WRONLY);
  f->writable = (omode & O_WRONLY) || (omode & O_RDWR);

  if((omode & O_TRUNC) && ip->type == T_FILE){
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
  if(argstr(0, path, MAXPATH) < 0 || (ip = create(path, T_DIR, 0, 0)) == 0){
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
  if((argstr(0, path, MAXPATH)) < 0 ||
     (ip = create(path, T_DEVICE, major, minor)) == 0){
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
  if(argstr(0, path, MAXPATH) < 0 || (ip = namei(path)) == 0){
    end_op();
    return -1;
  }
  ilock(ip);
  if(ip->type != T_DIR){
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
  if(argstr(0, path, MAXPATH) < 0) {
    return -1;
  }
  memset(argv, 0, sizeof(argv));
  for(i=0;; i++){
    if(i >= NELEM(argv)){
      goto bad;
    }
    if(fetchaddr(uargv+sizeof(uint64)*i, (uint64*)&uarg) < 0){
      goto bad;
    }
    if(uarg == 0){
      argv[i] = 0;
      break;
    }
    argv[i] = kalloc();
    if(argv[i] == 0)
      goto bad;
    if(fetchstr(uarg, argv[i], PGSIZE) < 0)
      goto bad;
  }

  int ret = kexec(path, argv);

  for(i = 0; i < NELEM(argv) && argv[i] != 0; i++)
    kfree(argv[i]);

  return ret;

 bad:
  for(i = 0; i < NELEM(argv) && argv[i] != 0; i++)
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
  if(pipealloc(&rf, &wf) < 0)
    return -1;
  fd0 = -1;
  if((fd0 = fdalloc(rf)) < 0 || (fd1 = fdalloc(wf)) < 0){
    if(fd0 >= 0)
      p->ofile[fd0] = 0;
    fileclose(rf);
    fileclose(wf);
    return -1;
  }
  if(copyout(p->pagetable, fdarray, (char*)&fd0, sizeof(fd0)) < 0 ||
     copyout(p->pagetable, fdarray+sizeof(fd0), (char *)&fd1, sizeof(fd1)) < 0){
    p->ofile[fd0] = 0;
    p->ofile[fd1] = 0;
    fileclose(rf);
    fileclose(wf);
    return -1;
  }
  return 0;
}

//validate args
//find a free VMA slot
//pick an unused VA below TRAPFRAME, above p->sz
//fill in the VMA and return its addr. 
//Icrement ref count of file using fileup(f) 
//when you fill the file filled in the VMA
//NO physival pages yet
//Done when the first mmap succeeds, 
//but the first access page-faults and kills the test
//user.h char* mmap(int len, int prot, int flags, int fd, int offset);
uint64
sys_mmap(void)
{
  int len, prot, flags, fdnum, offset;
  struct file *f;
  struct proc *p = myproc();

  //mmap인자들 가져오기
  argint(0, &len);
  argint(1, &prot);
  argint(2, &flags);
  if (argfd(3, &fdnum, &f) < 0)
    return -1;
  argint(4, &offset);
  //가져온 인자들 validation
  if (len <= 0 || len % PGSIZE != 0)
    return -1;
  if (flags != MAP_SHARED && flags != MAP_PRIVATE)
    return -1;
  if (flags == MAP_SHARED && (prot & PROT_WRITE) && !f->writable)
    return -1;

  // 빈 VMA 슬롯 찾기
  struct vma *v = 0;
  for (int i = 0; i < NVMA; i++) {
    if (!p->vmas[i].used) {
      v = &p->vmas[i];
      break;
    }
  }
  if (v == 0)
    return -1;

  // TRAPFRAME 아래에서 겹치지 않는 VA 찾기
  uint64 addr = TRAPFRAME - len;
restart:
  for (int i = 0; i < NVMA; i++) {
    if (p->vmas[i].used) {
      uint64 vstart = p->vmas[i].addr;
      uint64 vend = vstart + p->vmas[i].length;
      if (addr < vend && addr + len > vstart) {
        addr = vstart - len;
        goto restart;
      } 
    }
  }
//겹치는 부분이 없을때까지 반복
  if (addr < p->sz)//p->sz는 heap영역의 끝주소 heap 주소 침범하는지 체크
    return -1;

  v->used = 1;
  v->addr = addr;
  v->length = (uint64)len;
  v->prot = prot;
  v->flags = flags;
  v->offset = offset;
  v->f = filedup(f); 
  // reference 수를 카운트 해서 파일을 참조하는 vma가 있으니 파일이 닫히지 않도록

  return addr;
}

// Write back the data to the file if VMA is MAP_SHARED and free the physical page and clear the PTE.
// If there is no PTE in the area (pages never faulted before) just skip the page.
// Adjust the VMA’s addr, offset, length.
// Close the file and free the VMA slot if whole VMA gone.
uint64
sys_munmap(void)
{
  int len;
  uint64 addr;
  struct proc *p = myproc();

  argaddr(0, &addr);
  argint(1, &len);
  
  struct vma *v = 0;
  for (int i = 0; i < NVMA; i++) {
    if (p->vmas[i].used && addr >= p->vmas[i].addr && addr + len <= p->vmas[i].addr + p->vmas[i].length) {
      //mmap에서 사용하기 위해 찾아놓은 vma 슬롯의 주소를 갖고 있는 vma를 찾는다
      v = &p->vmas[i];
      break;
    }
  }

  if (v == 0)
    return -1;
  if(addr != v->addr && addr + (uint64)len != v->addr + v->length)
    return -1;
  // 파일내용 변경돼서 flags가 map_shared로 들어오면
  if(v->flags == MAP_SHARED){
    for(uint64 a = addr; a < addr + (uint64)len; a += PGSIZE){
      pte_t *pte = walk(p->pagetable, a, 0);
      if(pte == 0 || !(*pte & PTE_V))
          continue;  // 한번도 접근 안한 페이지 스킵
      uint64 file_offset = v->offset + (a - v->addr);
      begin_op();
      ilock(v->f->ip);
      writei(v->f->ip, 0, PTE2PA(*pte), file_offset, PGSIZE);
      iunlock(v->f->ip);
      end_op();
    }
  }
  //
  uvmunmap(p->pagetable, addr, len / PGSIZE, 1);

  //미들 홀을 허용안하니까 전체 & 앞쪽일부 & 뒷쪽일부 해제만 고려
  if(addr == v->addr && (uint64)len == v->length){
    //입력받은 인자의 길이가 vma length가 동일하면 전체를 해제한다고 간주
    //파일 refcount --
    //vma를 이제 사용안하니까 0으로 변경
    //남아있는데이터도 어차피 mmap할때 새로 덮어써서 남겨둬도 됨
    fileclose(v->f);
    v->used = 0;
  }else if(addr == v->addr){
    //앞쪽 일부만 unmap하는 경우
    //addr에 해제하는 길이만큼 더해서 시작주소 변경
    //가상 주소 오프셋도 변경
    //길이도 해제한 만큼 감소
    v->addr += len;
    v->offset += len;
    v->length -= len;
  }else{
    //뒷쪽 unmap하는 경우
    //총길이만 감소
    //시작주소 그대로
    //오프셋 그대로
    v->length -= len;
  }
  return 0;
}

//Find the VMA covering va. (Return -1 if not found).
//Allocate a physical page and initialize it with zeros.
//Read the file data into the allocated page.
//(hint: Refer to the inode reading logic inside fileread())
//Translate prot to PTE permission bits, and map the physical page to the va.
//Return the physical address mapped to va.
int
mmapfault(uint64 va)
{
  struct proc *p = myproc();

  // va를 포함하는 VMA 찾기
  struct vma *v = 0;
  for (int i = 0; i < NVMA; i++) {
    if (p->vmas[i].used && va >= p->vmas[i].addr && va < p->vmas[i].addr + p->vmas[i].length) {
      //mmap에서 사용하기 위해 찾아놓은 vma 슬롯의 주소를 갖고 있는 vma를 찾는다
      v = &p->vmas[i];
      break;
    }
  }
  if (v == 0)
    return -1;

  uint64 page_va = PGROUNDDOWN(va);

  // 이미 매핑된 페이지인지 체크
  //체크하는 이유는 이미 물리페이지가 매핑된 상태인데 페이지 폴트가 발생한거니까
  //권한없는 접근인 경우임 -1 반환
  pte_t *pte = walk(p->pagetable, page_va, 0);
  if (pte && (*pte & PTE_V))
    return -1;

  // 물리 페이지 할당 후 0으로 초기화
  char *mem = kalloc();
  if (mem == 0)
    return -1;
  memset(mem, 0, PGSIZE);

  // 파일에서 해당 페이지 데이터 읽기
  uint64 file_offset = v->offset + (page_va - v->addr);
  ilock(v->f->ip);
  // 파일 읽어서 아까 할당받은 물리페이지에 파일 데이터 올리기
  readi(v->f->ip, 0, (uint64)mem, file_offset, PGSIZE);
  iunlock(v->f->ip);

  // prot → PTE 권한 비트 변환
  int perm = PTE_U;
  if (v->prot & PROT_READ)  perm |= PTE_R;
  if (v->prot & PROT_WRITE) perm |= PTE_W;

  // 물리 페이지를 va에 매핑
  if (mappages(p->pagetable, page_va, PGSIZE, (uint64)mem, perm) < 0) {
    kfree(mem);
    return -1;
  }

  return 0;
}
