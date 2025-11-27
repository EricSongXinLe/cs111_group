#include "userprog/process.h"

#include <debug.h>
#include <inttypes.h>
#include <round.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "filesys/directory.h"
#include "filesys/file.h"
#include "filesys/filesys.h"
#include "threads/flags.h"
#include "threads/init.h"
#include "threads/interrupt.h"
#include "threads/palloc.h"
#include "threads/synch.h"
#include "threads/thread.h"
#include "threads/vaddr.h"
#include "userprog/gdt.h"
#include "userprog/pagedir.h"
#include "userprog/tss.h"
#include "threads/malloc.h"

static struct semaphore temporary;
static thread_func start_process NO_RETURN;
static bool load(const char *cmdline, void (**eip)(void), void **esp, char** argv, int argc);

struct start_process_args {
    char *file_name;
    struct child_status *child_status;
};

/* Starts a new thread running a user program loaded from
   FILENAME.  The new thread may be scheduled (and may even exit)
   before process_execute() returns.  Returns the new process's
   thread id, or TID_ERROR if the thread cannot be created. */
tid_t process_execute(const char *file_name) {
    char *fn_copy;
    tid_t tid;

    /* Make a copy of FILE_NAME. */
    fn_copy = palloc_get_page(0);
    if (fn_copy == NULL)
        return TID_ERROR;
    strlcpy(fn_copy, file_name, PGSIZE);

    /* 解析程序名 (使用临时副本以免破坏 fn_copy) */
    char* temp_name = palloc_get_page(0);
    if (temp_name == NULL) {
        palloc_free_page(fn_copy);
        return TID_ERROR;
    }
    strlcpy(temp_name, file_name, PGSIZE);
    
    char *save_ptr;
    char *program_name = strtok_r(temp_name, " \t", &save_ptr);

    if (program_name == NULL) {
        // 处理空命令的情况
        palloc_free_page(fn_copy);
        palloc_free_page(temp_name);
        return TID_ERROR;
    }

    /* --- 同步逻辑 --- */
    struct child_status *child = malloc(sizeof(struct child_status));
    if (child == NULL) {
        palloc_free_page(fn_copy);
        palloc_free_page(temp_name);
        return TID_ERROR;
    }

    child->tid = TID_ERROR;
    child->exit_code = 0;
    child->loaded_success = false;
    child->ref_count = 2; 
    sema_init(&child->load_sema, 0);
    sema_init(&child->exit_sema, 0);

    struct thread *curr = thread_current();
    list_push_back(&curr->children_list, &child->elem);

    struct start_process_args *args = malloc(sizeof(struct start_process_args));
    if (args == NULL) {
        palloc_free_page(fn_copy);
        palloc_free_page(temp_name);
        list_remove(&child->elem);
        free(child);
        return TID_ERROR;
    }
    args->file_name = fn_copy;
    args->child_status = child;

    /* 创建线程 */
    tid = thread_create(program_name, PRI_DEFAULT, start_process, args);

    palloc_free_page(temp_name); 

    if (tid == TID_ERROR) {
        free(args); 
        palloc_free_page(fn_copy); 
        list_remove(&child->elem);
        free(child);
        return TID_ERROR;
    }

    child->tid = tid;
    sema_down(&child->load_sema); // 等待加载

    if (!child->loaded_success) {
        // 加载失败，移除 child 并返回 -1
        // 注意：此时子线程已经退出了，所以不需要担心并发访问
        list_remove(&child->elem);
        free(child); 
        return -1;
    }

    return tid;
}

/* A thread function that loads a user process and starts it
   running. */
static void start_process(void *args_) {
    struct start_process_args *args = (struct start_process_args *) args_;
    char *file_name = args->file_name;
    struct child_status *child = args->child_status;
    free(args); 

    struct intr_frame if_;
    bool success = false; // 默认为 false

    struct thread *t = thread_current();
    t->my_status = child;

    /* --- 修复后的参数解析逻辑 --- */
    char *argv[64]; // 增加一点上限以防万一
    int argc = 0;
    char *token, *save_ptr;

    // 直接从 file_name 开始解析，第一个 token 是程序名，后续是参数
    // 这会自动处理 "do-nothing" 这种没有参数的情况，不会越界
    for (token = strtok_r(file_name, " \t\n\r", &save_ptr); token != NULL;
         token = strtok_r(NULL, " \t\n\r", &save_ptr)) {
        
        if (argc >= 63) break; // 防止溢出
        argv[argc++] = token;
    }
    argv[argc] = NULL; 

    char *program_name = argv[0];

    /* 初始化中断帧 */
    t->fd_table = palloc_get_page(PAL_ZERO);
    t->fd_count = 2; 

    memset(&if_, 0, sizeof if_);
    if_.gs = if_.fs = if_.es = if_.ds = if_.ss = SEL_UDSEG;
    if_.cs = SEL_UCSEG;
    if_.eflags = FLAG_IF | FLAG_MBS;
    
    /* 只有当解析出程序名时才加载 */
    if (argc > 0) {
        success = load(program_name, &if_.eip, &if_.esp, argv, argc);
    }
    
    /* 通知父进程 */
    if (child != NULL) {
        child->loaded_success = success;
        sema_up(&child->load_sema); 
    }

    /* 清理资源 */
    palloc_free_page(file_name); // 此时参数已经拷贝到栈上，可以释放 fn_copy

    if (!success) {
        thread_exit();
    }

    /* Start the user process */
    asm volatile("movl %0, %%esp; jmp intr_exit" : : "g"(&if_) : "memory");
    NOT_REACHED();
}

/* Waits for thread TID to die and returns its exit status.  If
   it was terminated by the kernel (i.e. killed due to an
   exception), returns -1.  If TID is invalid or if it was not a
   child of the calling process, or if process_wait() has already
   been successfully called for the given TID, returns -1
   immediately, without waiting.

   This function will be implemented in problem 2-2.  For now, it
   does nothing. */
int process_wait(tid_t child_tid UNUSED) {
    struct thread *cur = thread_current();
    struct list_elem *e;
    struct child_status *child = NULL;

    /* 1. 在当前线程的 children_list 中查找对应的 child_tid */
    for (e = list_begin(&cur->children_list); e != list_end(&cur->children_list); e = list_next(e)) {
        struct child_status *c = list_entry(e, struct child_status, elem);
        if (c->tid == child_tid) {
            child = c;
            break;
        }
    }

    /* 2. 如果没找到（不是我的子进程），或者已经 wait 过了，返回 -1 */
    if (child == NULL) {
        return -1;
    }

    /* 3. 将其从 children_list 移除，防止重复 wait */
    list_remove(&child->elem);

    /* 4. 等待子进程退出 (sema_down 会阻塞直到子进程调用 exit) */
    sema_down(&child->exit_sema);

    /* 5. 获取退出码 */
    int status = child->exit_code;

    /* 6. 释放结构体 */
    // 因为我们已经从 list 移除，且子进程已死（exit_sema 触发），
    // 此时唯一的引用者就是我们，可以安全释放。
    free(child);

    return status;
}

/* Free the current process's resources. */
void process_exit(void) {
    struct thread *cur = thread_current();

    /* 1. 关闭文件描述符 (保持你原有的逻辑) */
    if (cur->fd_table != NULL) {
        for (int i = 2; i < 128; i++) {
            if (cur->fd_table[i] != NULL) {
                file_close(cur->fd_table[i]);
            }
        }
        palloc_free_page(cur->fd_table);
        cur->fd_table = NULL;
    }

    /* 2. [ROX] 重新允许写入并关闭可执行文件 */
    if (cur->executable != NULL) {
        file_allow_write(cur->executable);
        file_close(cur->executable);
        cur->executable = NULL;
    }

    /* 3. 通知父进程我退出了 */
    // 如果父进程还在运行（my_status != NULL），更新退出码并 V 操作
    if (cur->my_status != NULL) {
        struct child_status *child = cur->my_status;
        
        // 唤醒可能正在 wait 的父进程
        sema_up(&child->exit_sema); 
        
        // 【新增】我（子进程）即将销毁，减少我对共享结构的引用
        // 这一步至关重要！如果父进程早就死了（它已经减过一次），
        // 那么现在 ref_count 就会变成 0，我们负责释放内存。
        lock_acquire(&file_lock); // 建议加个锁保护 ref_count 操作，用 file_lock 或专门的锁
        child->ref_count--;
        if (child->ref_count == 0) {
            free(child);
        }
        lock_release(&file_lock);
    }
    /* 4. 清理 orphaned children (孤儿进程) */
    // 如果我有子进程，但我先死了，我需要释放它们的 child_status 结构体
    // 否则这些内存永远不会被释放
    // while (!list_empty(&cur->children_list)) {
    //     struct list_elem *e = list_pop_front(&cur->children_list);
    //     struct child_status *c = list_entry(e, struct child_status, elem);
    //     free(c); 
    // }
    struct list_elem *e = list_begin(&cur->children_list);
    while (e != list_end(&cur->children_list)) {
        struct list_elem *next = list_next(e);
        struct child_status *child = list_entry(e, struct child_status, elem);
        
        // 1. 从我的列表中移除
        list_remove(e);
        
        // 2. 【新增】减少引用计数 (而不是直接 free)
        lock_acquire(&file_lock); // 保护 ref_count
        child->ref_count--;
        if (child->ref_count == 0) {
            free(child);
        }
        lock_release(&file_lock);
        
        e = next;
    }

    /* 5. 销毁页表 (保持你原有的逻辑) */
    uint32_t *pd = cur->pagedir;
    if (pd != NULL) {
        cur->pagedir = NULL;
        pagedir_activate(NULL);
        pagedir_destroy(pd);
    }
}

/* Sets up the CPU for running user code in the current
   thread.
   This function is called on every context switch. */
void process_activate(void) {
    struct thread *t = thread_current();

    /* Activate thread's page tables. */
    pagedir_activate(t->pagedir);

    /* Set thread's kernel stack for use in processing
       interrupts. */
    tss_update();
}

/* We load ELF binaries.  The following definitions are taken
   from the ELF specification, [ELF1], more-or-less verbatim.  */

/* ELF types.  See [ELF1] 1-2. */
typedef uint32_t Elf32_Word, Elf32_Addr, Elf32_Off;
typedef uint16_t Elf32_Half;

/* For use with ELF types in printf(). */
#define PE32Wx PRIx32 /* Print Elf32_Word in hexadecimal. */
#define PE32Ax PRIx32 /* Print Elf32_Addr in hexadecimal. */
#define PE32Ox PRIx32 /* Print Elf32_Off in hexadecimal. */
#define PE32Hx PRIx16 /* Print Elf32_Half in hexadecimal. */

/* Executable header.  See [ELF1] 1-4 to 1-8.
   This appears at the very beginning of an ELF binary. */
struct Elf32_Ehdr {
    unsigned char e_ident[16];
    Elf32_Half e_type;
    Elf32_Half e_machine;
    Elf32_Word e_version;
    Elf32_Addr e_entry;
    Elf32_Off e_phoff;
    Elf32_Off e_shoff;
    Elf32_Word e_flags;
    Elf32_Half e_ehsize;
    Elf32_Half e_phentsize;
    Elf32_Half e_phnum;
    Elf32_Half e_shentsize;
    Elf32_Half e_shnum;
    Elf32_Half e_shstrndx;
};

/* Program header.  See [ELF1] 2-2 to 2-4.
   There are e_phnum of these, starting at file offset e_phoff
   (see [ELF1] 1-6). */
struct Elf32_Phdr {
    Elf32_Word p_type;
    Elf32_Off p_offset;
    Elf32_Addr p_vaddr;
    Elf32_Addr p_paddr;
    Elf32_Word p_filesz;
    Elf32_Word p_memsz;
    Elf32_Word p_flags;
    Elf32_Word p_align;
};

/* Values for p_type.  See [ELF1] 2-3. */
#define PT_NULL 0 /* Ignore. */
#define PT_LOAD 1 /* Loadable segment. */
#define PT_DYNAMIC 2 /* Dynamic linking info. */
#define PT_INTERP 3 /* Name of dynamic loader. */
#define PT_NOTE 4 /* Auxiliary info. */
#define PT_SHLIB 5 /* Reserved. */
#define PT_PHDR 6 /* Program header table. */
#define PT_STACK 0x6474e551 /* Stack segment. */

/* Flags for p_flags.  See [ELF3] 2-3 and 2-4. */
#define PF_X 1 /* Executable. */
#define PF_W 2 /* Writable. */
#define PF_R 4 /* Readable. */

static bool setup_stack(void **esp, char** argv, int argc);
static bool validate_segment(const struct Elf32_Phdr *, struct file *);
static bool load_segment(struct file *file, off_t ofs, uint8_t *upage,
                         uint32_t read_bytes, uint32_t zero_bytes,
                         bool writable);

/* Loads an ELF executable from FILE_NAME into the current thread.
   Stores the executable's entry point into *EIP
   and its initial stack pointer into *ESP.
   Returns true if successful, false otherwise. */
bool load(const char *file_name, void (**eip)(void), void **esp, char** argv, int argc) {
    struct thread *t = thread_current();
    struct Elf32_Ehdr ehdr;
    struct file *file = NULL;
    off_t file_ofs;
    bool success = false;
    int i;

    /* Allocate and activate page directory. */
    t->pagedir = pagedir_create();
    if (t->pagedir == NULL)
        goto done;
    process_activate();

    /* Open executable file. */
    file = filesys_open(file_name);
    if (file == NULL) {
        printf("load: %s: open failed\n", file_name);
        goto done;
    }

    thread_current()->executable = file;
    file_deny_write(file);

    /* Read and verify executable header. */
    if (file_read(file, &ehdr, sizeof ehdr) != sizeof ehdr ||
        memcmp(ehdr.e_ident, "\177ELF\1\1\1", 7) || ehdr.e_type != 2 ||
        ehdr.e_machine != 3 || ehdr.e_version != 1 ||
        ehdr.e_phentsize != sizeof(struct Elf32_Phdr) || ehdr.e_phnum > 1024) {
        printf("load: %s: error loading executable\n", file_name);
        goto done;
    }

    /* Read program headers. */
    file_ofs = ehdr.e_phoff;
    for (i = 0; i < ehdr.e_phnum; i++) {
        struct Elf32_Phdr phdr;

        if (file_ofs < 0 || file_ofs > file_length(file))
            goto done;
        file_seek(file, file_ofs);

        if (file_read(file, &phdr, sizeof phdr) != sizeof phdr)
            goto done;
        file_ofs += sizeof phdr;
        switch (phdr.p_type) {
        case PT_NULL:
        case PT_NOTE:
        case PT_PHDR:
        case PT_STACK:
        default:
            /* Ignore this segment. */
            break;
        case PT_DYNAMIC:
        case PT_INTERP:
        case PT_SHLIB:
            goto done;
        case PT_LOAD:
            if (validate_segment(&phdr, file)) {
                bool writable = (phdr.p_flags & PF_W) != 0;
                uint32_t file_page = phdr.p_offset & ~PGMASK;
                uint32_t mem_page = phdr.p_vaddr & ~PGMASK;
                uint32_t page_offset = phdr.p_vaddr & PGMASK;
                uint32_t read_bytes, zero_bytes;
                if (phdr.p_filesz > 0) {
                    /* Normal segment.
                       Read initial part from disk and zero the rest. */
                    read_bytes = page_offset + phdr.p_filesz;
                    zero_bytes = (ROUND_UP(page_offset + phdr.p_memsz, PGSIZE) -
                                  read_bytes);
                } else {
                    /* Entirely zero.
                       Don't read anything from disk. */
                    read_bytes = 0;
                    zero_bytes = ROUND_UP(page_offset + phdr.p_memsz, PGSIZE);
                }
                if (!load_segment(file, file_page, (void *) mem_page,
                                  read_bytes, zero_bytes, writable))
                    goto done;
            } else
                goto done;
            break;
        }
    }

    /* Set up stack. */
    if (!setup_stack(esp, argv, argc))
        goto done;

    /* Start address. */
    *eip = (void (*)(void)) ehdr.e_entry;

    success = true;

done:
    /* We arrive here whether the load is successful or not. */
    if(success == false && file != NULL){ //we should only cleanup when it fails;  file_close will cleanup in process_exit when success
        file_close(file);
    }
    return success;
}

/* load() helpers. */

static bool install_page(void *upage, void *kpage, bool writable);

/* Checks whether PHDR describes a valid, loadable segment in
   FILE and returns true if so, false otherwise. */
static bool validate_segment(const struct Elf32_Phdr *phdr, struct file *file) {
    /* p_offset and p_vaddr must have the same page offset. */
    if ((phdr->p_offset & PGMASK) != (phdr->p_vaddr & PGMASK))
        return false;

    /* p_offset must point within FILE. */
    if (phdr->p_offset > (Elf32_Off) file_length(file))
        return false;

    /* p_memsz must be at least as big as p_filesz. */
    if (phdr->p_memsz < phdr->p_filesz)
        return false;

    /* The segment must not be empty. */
    if (phdr->p_memsz == 0)
        return false;

    /* The virtual memory region must both start and end within the
       user address space range. */
    if (!is_user_vaddr((void *) phdr->p_vaddr))
        return false;
    if (!is_user_vaddr((void *) (phdr->p_vaddr + phdr->p_memsz)))
        return false;

    /* The region cannot "wrap around" across the kernel virtual
       address space. */
    if (phdr->p_vaddr + phdr->p_memsz < phdr->p_vaddr)
        return false;

    /* Disallow mapping page 0.
       Not only is it a bad idea to map page 0, but if we allowed
       it then user code that passed a null pointer to system calls
       could quite likely panic the kernel by way of null pointer
       assertions in memcpy(), etc. */
    if (phdr->p_vaddr < PGSIZE)
        return false;

    /* It's okay. */
    return true;
}

/* Loads a segment starting at offset OFS in FILE at address
   UPAGE.  In total, READ_BYTES + ZERO_BYTES bytes of virtual
   memory are initialized, as follows:

        - READ_BYTES bytes at UPAGE must be read from FILE
          starting at offset OFS.

        - ZERO_BYTES bytes at UPAGE + READ_BYTES must be zeroed.

   The pages initialized by this function must be writable by the
   user process if WRITABLE is true, read-only otherwise.

   Return true if successful, false if a memory allocation error
   or disk read error occurs. */
static bool load_segment(struct file *file, off_t ofs, uint8_t *upage,
                         uint32_t read_bytes, uint32_t zero_bytes,
                         bool writable) {
    ASSERT((read_bytes + zero_bytes) % PGSIZE == 0);
    ASSERT(pg_ofs(upage) == 0);
    ASSERT(ofs % PGSIZE == 0);

    file_seek(file, ofs);
    while (read_bytes > 0 || zero_bytes > 0) {
        /* Calculate how to fill this page.
           We will read PAGE_READ_BYTES bytes from FILE
           and zero the final PAGE_ZERO_BYTES bytes. */
        size_t page_read_bytes = read_bytes < PGSIZE ? read_bytes : PGSIZE;
        size_t page_zero_bytes = PGSIZE - page_read_bytes;

        /* Get a page of memory. */
        uint8_t *kpage = palloc_get_page(PAL_USER);
        if (kpage == NULL)
            return false;

        /* Load this page. */
        if (file_read(file, kpage, page_read_bytes) != (int) page_read_bytes) {
            palloc_free_page(kpage);
            return false;
        }
        memset(kpage + page_read_bytes, 0, page_zero_bytes);

        /* Add the page to the process's address space. */
        if (!install_page(upage, kpage, writable)) {
            palloc_free_page(kpage);
            return false;
        }

        /* Advance. */
        read_bytes -= page_read_bytes;
        zero_bytes -= page_zero_bytes;
        upage += PGSIZE;
    }
    return true;
}

/* Create a minimal stack by mapping a zeroed page at the top of
   user virtual memory. */
static bool setup_stack(void **esp, char** argv, int argc) {
    uint8_t *kpage;
    bool success = false;

    kpage = palloc_get_page(PAL_USER | PAL_ZERO);
    if (kpage != NULL) {
        success = install_page(((uint8_t *) PHYS_BASE) - PGSIZE, kpage, true);
        if (success){
            //*esp = PHYS_BASE -12;
            uint8_t *sp = PHYS_BASE; //byte addressable
            argv[argc]=NULL;
            for(int i = argc-1; i>=0; i--){
                size_t arg_len = strlen(argv[i])+1;
                sp -= arg_len;
                memcpy(sp, argv[i], arg_len);
                argv[i] = (char*)sp; //update argv to point to stack location
            }


            size_t additional=(argc+4)*4; //argc+1 argv ptrs, and ptr to array of ptrs + argc + fakereturn address
            uintptr_t esp_no_align = (uintptr_t)sp - additional; //esp if we don't do alignment
            size_t padding = (esp_no_align-12) % 16;
            if(padding !=0){
            sp -= padding; //add padding to align stack to multiple of 16
        }
             

            
            for(int i = argc; i>=0; i--){
                sp -= sizeof(char*); //-4
                *((char**)sp) = argv[i];
            }

            char** argv_ptr = (char**) sp;
            sp -= 4;
            *((char***)sp) = argv_ptr; //pointer to the array of pointers to argvs
            sp -= 4;
            *((int*)sp) = argc;
            sp -= 4;
            *((void(**)(void))sp) = NULL;

            //TODO 
            *esp = sp;
        }
        else
            palloc_free_page(kpage);
    }
    return success;
}

/* Adds a mapping from user virtual address UPAGE to kernel
   virtual address KPAGE to the page table.
   If WRITABLE is true, the user process may modify the page;
   otherwise, it is read-only.
   UPAGE must not already be mapped.
   KPAGE should probably be a page obtained from the user pool
   with palloc_get_page().
   Returns true on success, false if UPAGE is already mapped or
   if memory allocation fails. */
static bool install_page(void *upage, void *kpage, bool writable) {
    struct thread *t = thread_current();

    /* Verify that there's not already a page at that virtual
       address, then map our page there. */
    return (pagedir_get_page(t->pagedir, upage) == NULL &&
            pagedir_set_page(t->pagedir, upage, kpage, writable));
}
