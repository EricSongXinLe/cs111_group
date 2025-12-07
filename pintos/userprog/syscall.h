#ifndef USERPROG_SYSCALL_H
#define USERPROG_SYSCALL_H

void syscall_init(void);

void check_address(void* addr);
void check_string(const char* str);
void exit(int status);

#endif /* userprog/syscall.h */
