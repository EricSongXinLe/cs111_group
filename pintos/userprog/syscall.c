#include "userprog/syscall.h"

#include <stdio.h>
#include <syscall-nr.h>

#include "threads/interrupt.h"
#include "threads/thread.h"

#include "lib/kernel/stdio.h"

#include "userprog/pagedir.h"
#include "threads/vaddr.h"

static void syscall_handler(struct intr_frame *);

void exit(int status){
    printf("%s: exit(%d)\n", thread_current()->name, status); //do NOT CHANGE THIS FORMAT!!!
    thread_exit();
}

void check_address(void* addr){
    if(addr == NULL || !(is_user_vaddr(addr)) || pagedir_get_page(thread_current()->pagedir, addr) == NULL){
        exit(-1);
    }
}
void syscall_init(void) {
    intr_register_int(0x30, 3, INTR_ON, syscall_handler, "syscall");
}

static void syscall_handler(struct intr_frame *f UNUSED) {
    check_address(f->esp);
    check_address((void*) (f->esp + 3));
    /* In sc-boundary-3 they would set ESP right next to invalid user address, so start of esp and end must be checked*/
    uint32_t *args = ((uint32_t *) f->esp);

    /*
     * The following print statement, if uncommented, will print out the syscall
     * number whenever a process enters a system call. You might find it useful
     * when debugging. It will cause tests to fail, however, so you should not
     * include it in your final submission.
     */

    /* printf("System call number: %d\n", args[0]); */

    uint32_t syscall_num = args[0];
    switch (syscall_num){
        case SYS_EXIT:
            check_address((void*) (args+1)); //args+1 is NOT args[1].
            //f->eax = args[1];
            exit((int) args[1]);
            break;
        case SYS_INCREMENT: 
            check_address((void*) (args+1));
            f->eax = (int) args[1]+1;
            break;
        case SYS_WRITE: {
            check_address((void*) (args+1));
            check_address((void*) (args+2));
            check_address((void*) (args+3));
            int fd = args[1];
            if(fd ==1){
                const char* buffer = (const char*) args[2];
                check_address((void*) buffer); // check start of buff
                size_t size = (size_t) args[3];
                if(size > 0){
                    check_address((void*) (buffer + size -1)); //check end of buff
                    putbuf(buffer, size);
                    f->eax = size;
                } else {
                    f->eax = 0;
                }
            }
            break;
        }
        default:
            exit(-1);
            break;
    }
}
