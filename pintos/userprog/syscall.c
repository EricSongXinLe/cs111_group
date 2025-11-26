#include "userprog/syscall.h"
#include <stdio.h>
#include <syscall-nr.h>
#include "threads/interrupt.h"
#include "threads/thread.h"
#include "lib/kernel/stdio.h"
#include "userprog/pagedir.h"
#include "threads/vaddr.h"
#include "filesys/filesys.h"
#include "filesys/file.h"
#include "devices/input.h"
#include "devices/shutdown.h" // 必须包含 shutdown_power_off
#include "userprog/process.h" // 必须包含 process_execute

static struct lock file_lock;

static void syscall_handler(struct intr_frame *);

/* 辅助函数：检查单个地址是否合法 */
void check_address(void* addr) {
    if (addr == NULL || !is_user_vaddr(addr) || 
        pagedir_get_page(thread_current()->pagedir, addr) == NULL) {
        exit(-1);
    }
}

/* 辅助函数：检查字符串是否合法
   【修复版】必须先检查地址，再读取字符，防止跨页崩溃 */
void check_string(const char* str) {
    while (true) {
        check_address((void*) str); // 1. 先检查当前地址是否合法
        if (*str == '\0') break;    // 2. 再读取字符判断是否结束
        str++;
    }
}

/* 辅助函数：检查缓冲区是否合法
   【修复版】检查缓冲区覆盖的所有页面 */
void check_buffer(void* buffer, unsigned size) {
    if (size == 0) return;
    
    // 1. 检查起始地址
    check_address(buffer);
    
    // 2. 检查结束地址
    check_address(buffer + size - 1);
    
    // 3. 检查中间跨越的每一页
    void *ptr = pg_round_down(buffer) + PGSIZE;
    void *end = pg_round_down(buffer + size - 1);
    
    while (ptr <= end) {
        check_address(ptr);
        ptr += PGSIZE;
    }
}

/* 退出函数 */
void exit(int status) {
    struct thread *cur = thread_current();
    
    // 【关键修复】将退出码保存到共享结构中，供父进程 wait 读取
    if (cur->my_status != NULL) {
        cur->my_status->exit_code = status;
    }
    
    printf("%s: exit(%d)\n", cur->name, status);
    thread_exit();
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
    // 1. 检查栈指针 ESP
    check_address(f->esp);
    // 2. 检查 syscall number (4字节) 是否完整
    check_address((void*) (f->esp + 3)); 

    uint32_t *args = ((uint32_t *) f->esp);
    uint32_t syscall_num = args[0];

    switch (syscall_num) {
        case SYS_EXIT:
            check_address((void*) (args+1));
            exit((int) args[1]);
            break;

        case SYS_HALT:
            shutdown_power_off();
            break;

        case SYS_EXEC: {
            check_address((void*) (args+1));
            const char *cmd_line = (const char*) args[1];
            
            // 使用修复后的 check_string
            check_string(cmd_line); 
            
            f->eax = process_execute(cmd_line);
            break;
        }

        case SYS_WAIT: {
            check_address((void*) (args+1));
            int pid = args[1];
            f->eax = process_wait(pid);
            break;
        }

        case SYS_CREATE: {
            check_address((void*) (args+1));
            check_address((void*) (args+2));
            const char* file_name = (const char*) args[1];
            
            check_string(file_name); 
            unsigned size = args[2];
            
            lock_acquire(&file_lock);
            f->eax = filesys_create(file_name, size);
            lock_release(&file_lock);
            break;
        }

        case SYS_REMOVE: {
            check_address((void *)(args + 1)); 
            const char *file = (const char *)args[1];
            
            check_string(file);
            
            lock_acquire(&file_lock);
            f->eax = filesys_remove(file);
            lock_release(&file_lock);
            break;
        }

        case SYS_OPEN: {
            check_address((void*) (args+1));
            const char* file = (const char*) args[1];
            
            check_string(file);
            
            lock_acquire(&file_lock);
            struct file* ptr = filesys_open(file);
            if (ptr == NULL) {
                f->eax = -1;
            } else {
                int fd = add_file(ptr);
                if (fd == -1) {
                    file_close(ptr);
                }
                f->eax = fd;
            }
            lock_release(&file_lock);
            break;
        }

        case SYS_FILESIZE: {
            check_address((void *)(args + 1)); 
            int fd = args[1];
            
            lock_acquire(&file_lock);
            struct file* file = get_file(fd);
            if (file == NULL) {
                f->eax = -1;
            } else {
                f->eax = file_length(file);
            }
            lock_release(&file_lock);
            break;
        }

        case SYS_READ: {
            check_address((void *)(args + 1)); 
            check_address((void *)(args + 2)); 
            check_address((void *)(args + 3)); 
            int fd = args[1];
            void* buffer = (void*) args[2];
            unsigned size = (unsigned) args[3];

            // 【关键】使用 check_buffer 检查每一页
            check_buffer(buffer, size);

            if (fd == 0) {
                // STDIN
                for (unsigned i = 0; i < size; i++) {
                    ((char*)buffer)[i] = input_getc();
                }
                f->eax = size;
            } else {
                lock_acquire(&file_lock);
                struct file* file = get_file(fd);
                if (file == NULL) {
                    f->eax = -1;
                } else {
                    f->eax = file_read(file, buffer, size);
                }
                lock_release(&file_lock);
            }
            break;
        }

        case SYS_WRITE: {
            check_address((void*) (args + 1));
            check_address((void*) (args + 2));
            check_address((void*) (args + 3));
            int fd = args[1];
            const char* buffer = (const char*) args[2];
            unsigned size = (unsigned) args[3];

            // 【关键】使用 check_buffer
            check_buffer((void*)buffer, size);

            if (fd == 1) {
                // STDOUT
                putbuf(buffer, size);
                f->eax = size;
            } else {
                lock_acquire(&file_lock);
                struct file* file = get_file(fd);
                if (file == NULL) {
                    f->eax = -1; 
                } else {
                    f->eax = file_write(file, buffer, size);
                }
                lock_release(&file_lock);
            }
            break;
        }

        case SYS_SEEK: {
            check_address((void *)(args + 1)); 
            check_address((void *)(args + 2)); 
            int fd = args[1];
            unsigned position = (unsigned) args[2];

            lock_acquire(&file_lock);
            struct file* file = get_file(fd);
            if (file != NULL) {
                file_seek(file, position);
            }
            lock_release(&file_lock);
            break;
        }

        case SYS_TELL: {
            check_address((void *)(args + 1)); 
            int fd = args[1];

            lock_acquire(&file_lock);
            struct file* file = get_file(fd);
            if (file == NULL) {
                f->eax = -1;
            } else {
                f->eax = file_tell(file);
            }
            lock_release(&file_lock);
            break;
        }

        case SYS_CLOSE: {
            check_address((void *)(args + 1)); 
            int fd = args[1];
            lock_acquire(&file_lock);
            close_file(fd);
            lock_release(&file_lock);
            break;
        }
        
        case SYS_INCREMENT: 
            check_address((void*) (args+1));
            f->eax = (int) args[1]+1;
            break;

        default:
            exit(-1);
            break;
    }
}