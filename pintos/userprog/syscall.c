#include "userprog/syscall.h"

#include <stdio.h>
#include <syscall-nr.h>
#include <string.h>

#include "threads/interrupt.h"
#include "threads/thread.h"

#include "lib/kernel/stdio.h"

#include "userprog/pagedir.h"
#include "threads/vaddr.h"

#include "filesys/filesys.h"
#include "filesys/file.h"
#include "devices/input.h"

#include "devices/shutdown.h"
#include "userprog/process.h"

static struct lock file_lock;

static void syscall_handler(struct intr_frame *);

void exit(int status){
    struct thread* t = thread_current();
    if (t->my_status != NULL) {
        t->my_status->exit_code = status;
        sema_up(&t->my_status->exit_sema);
    }
    printf("%s: exit(%d)\n", t->name, status); //do NOT CHANGE THIS FORMAT!!!
    thread_exit();
}

void check_address(void* addr){
    if(addr == NULL || !(is_user_vaddr(addr)) || pagedir_get_page(thread_current()->pagedir, addr) == NULL){
        exit(-1);
    }
}

void check_string(const char* str) {
    check_address((void*) str);
    while (*str != '\0') {
        str++;
        check_address((void*) str); 
    }
}

void syscall_init(void) {
    intr_register_int(0x30, 3, INTR_ON, syscall_handler, "syscall");
    lock_init(&file_lock);
}

static int add_file(struct file *f) {
    struct thread* t = thread_current();
    for (int i = 2; i < 128; ++i) {
        if (t->fd_table[i] == NULL) {
            t->fd_table[i] = f;
            return i;
        }
    }
    return -1;
}

static struct file* get_file(int fd) {
    struct thread *t = thread_current();
    if (fd < 2 || fd >= 128) {
        return NULL;
    }
    return t->fd_table[fd];
}

static void close_file(int fd) {
    struct thread *t = thread_current();
    if (fd < 2 || fd >= 128 || t->fd_table[fd] == NULL) {
        return;
    }
    file_close(t->fd_table[fd]); 
    t->fd_table[fd] = NULL;
}

static void syscall_handler(struct intr_frame *f UNUSED) {
    check_address(f->esp);
    if ((uint32_t)f->esp % 4 != 0) {
        exit(-1);
    }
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
            const char* buffer = (const char*) args[2]; //must check buff before read
            size_t size = (size_t) args[3];
            check_address((void*) buffer); // check start of buff
            if(size > 0){
                check_address((void*) (buffer + size -1)); //check end of buff
            }
            if(fd ==1){
                //const char* buffer = (const char*) args[2];
                //check_address((void*) buffer); // check start of buff
                //size_t size = (size_t) args[3];
                if(size > 0){
                    //check_address((void*) (buffer + size -1)); //check end of buff
                    lock_acquire(&file_lock);
                    putbuf(buffer, size);
                    f->eax = size;
                    lock_release(&file_lock);
                } else {
                    f->eax = 0;
                }
            } else {
                lock_acquire(&file_lock);
                struct file* file = get_file(fd);
                int ret;
                if(file == NULL){
                    ret = -1;
                } else {
                    ret = file_write(file, buffer, size); //see file.h
                }
                f->eax = ret;
                lock_release(&file_lock);
            }
            break;
        }

        case SYS_CREATE: {
            check_address((void*) (args+1));
            check_address((void*) (args+2));
            const char* file_name = (const char*) args[1];
            check_string(file_name);
            check_address((void*) file_name); // MUST CHECK file name as well!!
            size_t size = args[2];
            lock_acquire(&file_lock);
            f->eax= filesys_create(file_name, size); //this is already implemented
            lock_release(&file_lock);
            break;
        }

        case SYS_OPEN: {
            check_address((void*) (args+1));
            const char* file = (const char*) args[1];
            check_string(file);
            check_address((void*) file);
            lock_acquire(&file_lock);
            struct file* ptr = filesys_open(file);
            if(ptr == NULL){
                f->eax = -1;
            } else {
                int fd = add_file(ptr);
                if(fd == -1){
                    file_close(ptr); //see file.h
                }
                f->eax = fd;
            }
            lock_release(&file_lock);
            break;
        }
        case SYS_REMOVE: {
            check_address((void *)(args + 1)); 
            const char *file = (const char *)args[1];
            check_string(file);
            check_address((void*)file);

            lock_acquire(&file_lock);
            f->eax = filesys_remove(file);
            lock_release(&file_lock);
            break;
        }
        case SYS_FILESIZE:{
            check_address((void *)(args + 1)); 
            int fd = args[1];
            
            lock_acquire(&file_lock);
            struct file* file = get_file(fd);
            if(file == NULL){
                f->eax = -1;
            } else {
                f->eax = file_length(file); //see file.h
            }
            lock_release(&file_lock);
            break;
        }
        case SYS_CLOSE:{
            check_address((void *)(args + 1)); 
            int fd = args[1];
            lock_acquire(&file_lock);
            close_file(fd);
            lock_release(&file_lock);
            break;
        }
        case SYS_READ:{
            check_address((void *)(args + 1)); 
            check_address((void *)(args + 2)); 
            check_address((void *)(args + 3)); 
            int fd = args[1];
            void* buffer = (void*) args[2];
            size_t size = (size_t) args[3];
            check_address(buffer);
            if(size >0){
                check_address((void*)(buffer + size -1));
            }

            if(fd ==0){
                for(size_t i=0; i<size; i++){
                    ((char*)buffer)[i] = input_getc();
                }
                f->eax = size;
            } else {
                lock_acquire(&file_lock);
                struct file* file = get_file(fd);
                int ret = -1;
                if(file != NULL){
                    ret = file_read(file, buffer, size); //see file.h
                }
                f->eax = ret;
                lock_release(&file_lock);
            }
            break;
        }
        case SYS_TELL:{
            check_address((void *)(args + 1)); 
            int fd = args[1];

            lock_acquire(&file_lock);
            struct file* file = get_file(fd);
            int ret = -1;
            if(file != NULL){
                ret = file_tell(file); //see file.h
            }
            f->eax = ret;
            lock_release(&file_lock);
            break;
        }
        case SYS_SEEK:{
            check_address((void *)(args + 1)); 
            check_address((void *)(args + 2)); 
            int fd = args[1];
            size_t position = (size_t) args[2];

            lock_acquire(&file_lock);
            struct file* file = get_file(fd);
            if(file != NULL){
                file_seek(file, position);
            }
            lock_release(&file_lock);
            break;
        }
        case SYS_HALT:
            shutdown_power_off();
            break;
        
        case SYS_EXEC:{
            check_address((void *)(args + 1)); 
            const char* cmd_line = (const char*) args[1];
            check_string(cmd_line);
            check_address((void*) cmd_line);
            size_t size = strlen(cmd_line) + 1;
            if(size > 0){
                check_address((void*)(cmd_line + size -1));
            }
            tid_t tid = process_execute(cmd_line);
            f->eax = tid;
            break;
        }
        case SYS_WAIT:{
            check_address((void *)(args + 1)); 
            tid_t child_tid = (tid_t) args[1];
            int wait_status = process_wait(child_tid);
            f->eax = wait_status;
            break;
        }

        default:
            exit(-1);
            break;
    }
}
