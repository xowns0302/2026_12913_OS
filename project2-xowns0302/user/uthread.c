//
// User-space helpers for kernel threads.
//
// thread_create() and thread_join() are thin wrappers over the clone()
// and join() system calls.  They mirror the spirit of pthread_create()
// and pthread_join():

#include "kernel/types.h"
#include "kernel/riscv.h"
#include "user/user.h"
#include "user/uthread.h"

int
thread_create(void (*fn)(void *), void *arg, int n_pages)
{// clone sys_call 호출함수
  //구햔
  void *stack = malloc(n_pages * PGSIZE); //스택 할당
  if (stack == 0)
    return -1;
// 할당 받은 스택으로 clone 
  int tid = clone(fn, arg, stack, n_pages, CLONE_VM);
  if (tid < 0) {
    free(stack);
    return -1;
  }
  return tid; // clone 성공시 새 쓰레드 pid반환
}

int
thread_join(void) 
{// join sys_call 호출
  //구현
  void *stack = 0;
  int tid = join(&stack);// thread_create함수에서 할당받았던 stack주소 찾기
  if (tid < 0)
    return -1;
  free(stack); // 찾아온 stack free
  return tid;
}
