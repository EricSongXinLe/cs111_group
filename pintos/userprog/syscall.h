#ifndef USERPROG_SYSCALL_H
#define USERPROG_SYSCALL_H
#include "threads/synch.h"
void syscall_init(void);

void check_address(void* addr);
void exit(int status);
extern struct lock file_lock;
#endif /* userprog/syscall.h */
