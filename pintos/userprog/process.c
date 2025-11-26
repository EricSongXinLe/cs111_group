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
#include "userprog/syscall.h"
static struct semaphore temporary;
static thread_func start_process NO_RETURN;
static bool load(const char *cmdline, void (**eip)(void), void **esp, char** argv, int argc);
struct exec_info {
    char *file_name;              // Real file name
    struct child_status *status;  // Shared status with parent
};
/* Starts a new thread running a user program loaded from
   FILENAME.  The new thread may be scheduled (and may even exit)
   before process_execute() returns.  Returns the new process's
   thread id, or TID_ERROR if the thread cannot be created. */
tid_t process_execute(const char *file_name) {
    char *fn_copy;
    tid_t tid;

    /* 1. Allocate memory for the file_name copy.
       We use palloc_get_page because the filename can be large (up to PGSIZE),
       and it prevents race conditions between caller and load(). */
    fn_copy = palloc_get_page(0);
    if (fn_copy == NULL)
        return TID_ERROR;
    strlcpy(fn_copy, file_name, PGSIZE);

    /* 2. Allocate and initialize the shared child_status structure.
       This structure handles synchronization (load_sema, exit_sema)
       and exit codes between parent and child. */
    struct child_status *status = malloc(sizeof(struct child_status));
    if (status == NULL) {
        palloc_free_page(fn_copy);
        return TID_ERROR;
    }
    
    status->tid = TID_ERROR;        /* Will be set after thread_create */
    status->exit_code = 0;          /* Default exit code */
    status->loaded_success = false; /* Default load status */
    status->ref_count = 2;          /* References held by: 1. Parent, 2. Child */
    sema_init(&status->load_sema, 0); /* Initialize to 0 (RED light) */
    sema_init(&status->exit_sema, 0); /* Initialize to 0 (RED light) */

    /* 3. Prepare the exec_info struct to pass arguments to start_process. */
    struct exec_info *info = malloc(sizeof(struct exec_info));
    if (info == NULL) {
        free(status);
        palloc_free_page(fn_copy);
        return TID_ERROR;
    }
    info->file_name = fn_copy;
    info->status = status;

    /* 4. Extract the program name (first token) for thread_create.
       We use a small local stack buffer to avoid malloc memory leaks.
       strtok_r modifies the string, so we work on a copy. */
    char thread_name[16];
    strlcpy(thread_name, file_name, sizeof(thread_name));
    char *save_ptr; 
    char *name_token = strtok_r(thread_name, " ", &save_ptr);

    /* 5. Create the child thread. 
       Note: We pass 'info' as the auxiliary argument. */
    tid = thread_create(name_token, PRI_DEFAULT, start_process, info);

    if (tid == TID_ERROR) {
        /* Clean up if thread creation fails */
        free(info);
        free(status);
        palloc_free_page(fn_copy);
        return TID_ERROR;
    }

    /* 6. Update status and add to parent's children list. */
    status->tid = tid;
    list_push_back(&thread_current()->children_list, &status->elem);

    /* 7. CRITICAL: BLOCK until child notifies us via load_sema.
       We must not return until we know if the load was successful. */
    sema_down(&status->load_sema);

    /* 8. Check load result. */
    if (!status->loaded_success) {
        /* Load failed. The child thread is dying or dead.
           The PID/TID is now invalid for the user, so return -1. */
           
        /* Remove this status from our list because the process failed to start. */
        list_remove(&status->elem);
        
        /* Manage memory: The child (in start_process/process_exit) should have 
           decremented its ref_count. We decrement ours now. */
        status->ref_count--;
        if (status->ref_count == 0) {
            free(status);
        }
        
        return TID_ERROR;
    }

    return tid;
}
/* A thread function that loads a user process and starts it
   running. */
/* A thread function that loads a user process and starts it running. */
/* A thread function that loads a user process and starts it running. */
static void start_process(void *aux) {
    /* --- 关键修复：正确拆解 exec_info --- */
    struct exec_info *info = (struct exec_info *)aux;
    char *file_name = info->file_name;          // 这是 palloc 的，需要 palloc_free_page
    struct child_status *status = info->status; // 共享状态
    
    struct intr_frame if_;
    bool success;

    /* 1. 关联共享状态 */
    struct thread *cur = thread_current();
    cur->my_status = status;

    /* 2. 初始化文件描述符表 */
    cur->fd_table = palloc_get_page(PAL_ZERO);
    if (cur->fd_table == NULL) {
        palloc_free_page(file_name);
        free(info);
        status->loaded_success = false;
        sema_up(&status->load_sema);
        thread_exit();
    }
    cur->fd_count = 2; 

    /* 3. 解析参数 (Vitamin 4 逻辑) */
    char *program_name = file_name;
    char *argv[32]; 
    int argc = 0;
    
    char *token, *save_ptr;
    for (token = strtok_r(program_name, " ", &save_ptr); token != NULL;
         token = strtok_r(NULL, " ", &save_ptr)) {
        argv[argc++] = token;
    }

    /* Initialize interrupt frame */
    memset(&if_, 0, sizeof if_);
    if_.gs = if_.fs = if_.es = if_.ds = if_.ss = SEL_UDSEG;
    if_.cs = SEL_UCSEG;
    if_.eflags = FLAG_IF | FLAG_MBS;
    
    /* load 使用解析后的 argv */
    success = load(program_name, &if_.eip, &if_.esp, argv, argc);

    /* --- 关键修复：正确的内存释放 --- */
    palloc_free_page(file_name); // 释放 palloc 的文件名
    free(info);                  // 释放 malloc 的结构体

    /* 4. 通知父进程加载结果 */
    status->loaded_success = success;
    sema_up(&status->load_sema); // 唤醒父进程

    /* If load failed, quit. */
    if (!success)
        thread_exit();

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
int process_wait(tid_t child_tid) {
    struct thread *cur = thread_current();
    struct list_elem *e;

    // 1. 遍历子进程列表，寻找对应 tid 的 child_status
    for (e = list_begin(&cur->children_list); e != list_end(&cur->children_list); e = list_next(e)) {
        struct child_status *status = list_entry(e, struct child_status, elem);
        
        if (status->tid == child_tid) {
            // 找到了！
            
            // 2. 等待子进程退出
            // 如果子进程已经退出，exit_sema 已经被 up 过了，这里不会阻塞，直接通过
            // 如果子进程还在跑，这里阻塞
            sema_down(&status->exit_sema);
            
            // 3. 读取退出码
            int exit_code = status->exit_code;
            
            // 4. 移除并清理
            // 因为父进程已经拿到了结果，不再需要这个结构体了
            list_remove(&status->elem);
            
            // 引用计数减 1
            status->ref_count--;
            if (status->ref_count == 0) {
                free(status);
            }
            
            return exit_code;
        }
    }

    // 没找到（不是我的子进程，或者已经 wait 过了）
    return -1;
}

/* Free the current process's resources. */
void process_exit(void) {
    struct thread *cur = thread_current();
    lock_acquire(&file_lock);
    if (cur->fd_table != NULL) {
        //add a lock??
        for (int i = 2; i < 128; i++) {
            if (cur->fd_table[i] != NULL) {
                file_close(cur->fd_table[i]);
            }
        }
        //release the lock
        palloc_free_page(cur->fd_table);
        cur->fd_table = NULL;
    }

    if (cur->executable != NULL) {
        file_allow_write(cur->executable);
        file_close(cur->executable);
        cur->executable = NULL;
    }
    lock_release(&file_lock);
    if (cur->my_status != NULL) {
        // 1. 记录退出码 (假设你已经在 thread_exit 或 syscall exit 里设置了 cur->exit_code)
        // 或者直接在这里从 thread struct 取值
        // cur->my_status->exit_code = cur->exit_code; // 假设你在 struct thread 里加了 exit_code
        
        // 2. 唤醒正在 wait 的父进程
        sema_up(&cur->my_status->exit_sema);
        
        // 3. 引用计数减 1
        cur->my_status->ref_count--;
        if (cur->my_status->ref_count == 0) {
            free(cur->my_status);
        }
    }

    uint32_t *pd;

    /* Destroy the current process's page directory and switch back
       to the kernel-only page directory. */
    pd = cur->pagedir;
    if (pd != NULL) {
        /* Correct ordering here is crucial.  We must set
           cur->pagedir to NULL before switching page directories,
           so that a timer interrupt can't switch back to the
           process page directory.  We must activate the base page
           directory before destroying the process's page
           directory, or our active page directory will be one
           that's been freed (and cleared). */
        cur->pagedir = NULL;
        pagedir_activate(NULL);
        pagedir_destroy(pd);
    }
    // sema_up(&temporary);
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
    t->executable = NULL;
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
    lock_acquire(&file_lock);
    file = filesys_open(file_name);
    if (file == NULL) {
        lock_release(&file_lock);
        printf("load: %s: open failed\n", file_name);
        goto done;
    }

    thread_current()->executable = file;
    file_deny_write(file);
    // lock_release(&file_lock);
    /* Read and verify executable header. */
    if (file_read(file, &ehdr, sizeof ehdr) != sizeof ehdr ||
        memcmp(ehdr.e_ident, "\177ELF\1\1\1", 7) || ehdr.e_type != 2 ||
        ehdr.e_machine != 3 || ehdr.e_version != 1 ||
        ehdr.e_phentsize != sizeof(struct Elf32_Phdr) || ehdr.e_phnum > 1024) {
        
        printf("load: %s: error loading executable\n", file_name);
        lock_release(&file_lock);
        goto done;
    }

    /* Read program headers. */
    file_ofs = ehdr.e_phoff;
    for (i = 0; i < ehdr.e_phnum; i++) {
        struct Elf32_Phdr phdr;

        if (file_ofs < 0 || file_ofs > file_length(file)){
            lock_release(&file_lock);
            goto done;
        }
        file_seek(file, file_ofs);

        if (file_read(file, &phdr, sizeof phdr) != sizeof phdr){
            lock_release(&file_lock);
            goto done;
        }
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
            lock_release(&file_lock);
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
                                  read_bytes, zero_bytes, writable)){
                        lock_release(&file_lock);
                    goto done;
                                  }
            } else{
                lock_release(&file_lock);
                goto done;
            }
            break;
        }
    }
    lock_release(&file_lock);
    /* Set up stack. */
    if (!setup_stack(esp, argv, argc))
        goto done;

    /* Start address. */
    *eip = (void (*)(void)) ehdr.e_entry;

    success = true;

done:
    /* We arrive here whether the load is successful or not. */
    if (success == false) {
        if (file != NULL) {
            file_close(file);
        }
        t->executable = NULL; //  prevent process_exit double free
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
