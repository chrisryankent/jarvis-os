/* =============================================================================
 * JARVIS AI OS — privilege transitions (kernel/syscall_entry.S)
 *
 *   syscall_entry_stub   user mode -> kernel mode, via the SYSCALL instruction
 *   usermode_enter       kernel mode -> user mode, for a new program
 *   gdt_flush            load the GDT (kernel + user segments) and the TSS
 *
 * SYSCALL does not switch stacks, so the stub moves to the calling process's
 * kernel stack itself. syscall_kernel_rsp is kept pointing at the top of the
 * current process's kernel stack by the scheduler (single CPU, so one global
 * is enough; the user stack pointer is pushed immediately, before interrupts
 * are re-enabled, so a process switch during the call cannot lose it).
 *
 * Register convention (same as Linux x86-64):
 *   rax = call number; rdi, rsi, rdx, r10, r8, r9 = arguments; rax = result.
 *   rcx and r11 are overwritten by the CPU (return address and flags).
 * ============================================================================= */
    .section .data
    .global syscall_kernel_rsp
syscall_kernel_rsp: .quad 0
syscall_user_rsp:   .quad 0
    /* rt_sigreturn (kernel/linux.c) asks to leave through iretq with these
     * exact rcx / r11: the signal may have interrupted code holding them
     * (a fault), and sysretq would overwrite both. */
    .global syscall_iret_flag, syscall_iret_rcx, syscall_iret_r11
syscall_iret_rcx:   .quad 0
syscall_iret_r11:   .quad 0
syscall_iret_flag:  .byte 0

    .section .text
    .global syscall_entry_stub
    .type syscall_entry_stub, @function
syscall_entry_stub:
    /* Interrupts are off here (FMASK clears IF). */
    mov  %rsp, syscall_user_rsp(%rip)
    mov  syscall_kernel_rsp(%rip), %rsp
    push syscall_user_rsp(%rip)     /* user stack pointer   */
    push %rcx                       /* user return address  */
    push %r11                       /* user flags           */
    push %rdi                       /* As on Linux, a system call changes only */
    push %rsi                       /* rax, rcx and r11: compiled programs     */
    push %rdx                       /* rely on every other register surviving. */
    push %r10
    push %r8
    push %r9
    /* The callee-saved registers too: C code would keep them anyway, but a
     * Linux fork() child must start with all of the caller's registers,
     * and it finds them here (lx_uframe_t in kernel/linux.c, 640 bytes
     * below the top of the kernel stack). */
    push %rbx
    push %rbp
    push %r12
    push %r13
    push %r14
    push %r15
    /* The Linux system call ABI keeps the SSE/x87 registers too, and glibc
     * relies on it. The kernel's own C code uses SSE (memcpy, struct copies),
     * and another process may run while this call waits, so save the
     * caller's FPU state here and put it back on the way out. Without this
     * Linux programs (vim ...) found their heap corrupted and crashed in
     * malloc. After the 15 pushes rsp is 8 mod 16: 528 bytes leave the save
     * area at 8(%rsp) 16-byte aligned (fxsave needs that) and, with the
     * 7th argument pushed below it, rsp 16-aligned for the call. */
    sub  $528, %rsp
    fxsave 8(%rsp)
    push %r9                        /* 7th C argument (a6), at (%rsp) for the call */

    /* syscall_handler(nr, a1, a2, a3, a4, a5, a6) */
    mov  %r8,  %r9
    mov  %r10, %r8
    mov  %rdx, %rcx
    mov  %rsi, %rdx
    mov  %rdi, %rsi
    mov  %rax, %rdi

    sti                             /* system calls are preemptible */
    call syscall_handler
    cli

    add  $8, %rsp                   /* the 7th argument */
    fxrstor 8(%rsp)
    add  $528, %rsp
    pop  %r15
    pop  %r14
    pop  %r13
    pop  %r12
    pop  %rbp
    pop  %rbx
    pop  %r9
    pop  %r8
    pop  %r10
    pop  %rdx
    pop  %rsi
    pop  %rdi
    cmpb $0, syscall_iret_flag(%rip)
    jne  1f
    pop  %r11
    pop  %rcx
    pop  %rsp
    sysretq                         /* back to user mode */
1:  /* rt_sigreturn: the stack holds [rflags][rip][user rsp]. Build an iretq
     * frame below them (a push from N(%rsp) reads the slot before rsp moves)
     * and restore rcx / r11 exactly. */
    movb $0, syscall_iret_flag(%rip)
    push $0x1B                      /* ss                              */
    push 24(%rsp)                   /* user rsp                        */
    push 16(%rsp)                   /* rflags                          */
    push $0x23                      /* cs                              */
    push 40(%rsp)                   /* rip                             */
    mov  syscall_iret_rcx(%rip), %rcx
    mov  syscall_iret_r11(%rip), %r11
    iretq
    .size syscall_entry_stub, . - syscall_entry_stub

/* void usermode_enter(uint64_t entry, uint64_t user_stack);  never returns */
    .global usermode_enter
    .type usermode_enter, @function
usermode_enter:
    cli
    fninit                          /* a new program starts with a clean FPU: */
    push $0x1F80                    /* x87 default control word, SSE default   */
    ldmxcsr (%rsp)                  /* MXCSR (all exceptions masked, round to  */
    add  $8, %rsp                   /* nearest), as on Linux                   */
    mov  $0x1B, %ax                 /* user data segment, privilege level 3 */
    mov  %ax, %ds
    mov  %ax, %es
    push $0x1B                      /* ss     */
    push %rsi                       /* rsp    */
    push $0x202                     /* rflags: interrupts on */
    push $0x23                      /* cs: user code, privilege level 3 */
    push %rdi                       /* rip    */
    xor  %eax, %eax
    xor  %ebx, %ebx
    xor  %ecx, %ecx
    xor  %edx, %edx
    xor  %esi, %esi
    xor  %edi, %edi
    xor  %ebp, %ebp
    xor  %r8d, %r8d
    xor  %r9d, %r9d
    xor  %r10d, %r10d
    xor  %r11d, %r11d
    xor  %r12d, %r12d
    xor  %r13d, %r13d
    xor  %r14d, %r14d
    xor  %r15d, %r15d
    iretq
    .size usermode_enter, . - usermode_enter

/* void usermode_resume(const void *frame);  never returns
 * Enters user mode with every register taken from a saved system call
 * frame (lx_uframe_t, 16-byte aligned) and rax = 0: how a Linux fork()
 * child starts, returning 0 from the same call its parent made.
 *   frame:    fx[512] pad r15 r14 r13 r12 rbp rbx r9 r8 r10 rdx rsi rdi r11 rcx rsp
 *   offset:   0       512 520 528 536 544 552 560 568 576 584 592 600 608 616 624 632 */
    .global usermode_resume
    .type usermode_resume, @function
usermode_resume:
    cli
    mov  %rdi, %rax
    fxrstor (%rax)
    mov  $0x1B, %cx
    mov  %cx, %ds
    mov  %cx, %es
    push $0x1B                      /* ss     */
    push 632(%rax)                  /* rsp    */
    mov  624(%rax), %rcx
    mov  616(%rax), %r11
    mov  %r11, %rdx
    or   $0x202, %rdx               /* rflags: interrupts on, bit 1 always set */
    and  $0x240FD7, %rdx            /* only flags user mode may hold (no IOPL, NT, VM, RF) */
    push %rdx
    push $0x23                      /* cs     */
    push %rcx                       /* rip    */
    mov  520(%rax), %r15
    mov  528(%rax), %r14
    mov  536(%rax), %r13
    mov  544(%rax), %r12
    mov  552(%rax), %rbp
    mov  560(%rax), %rbx
    mov  568(%rax), %r9
    mov  576(%rax), %r8
    mov  584(%rax), %r10
    mov  592(%rax), %rdx
    mov  600(%rax), %rsi
    mov  608(%rax), %rdi
    xor  %eax, %eax                 /* fork() returns 0 in the child */
    iretq
    .size usermode_resume, . - usermode_resume

/* void gdt_flush(void *gdt_pointer); */
    .global gdt_flush
    .type gdt_flush, @function
gdt_flush:
    lgdt (%rdi)
    mov  $0x10, %ax
    mov  %ax, %ds
    mov  %ax, %es
    mov  %ax, %ss
    mov  %ax, %fs
    mov  %ax, %gs
    pushq $0x08
    lea  1f(%rip), %rax
    push %rax
    lretq                           /* reload cs */
1:
    mov  $0x28, %ax
    ltr  %ax                        /* task state segment */
    ret
    .size gdt_flush, . - gdt_flush

    .section .note.GNU-stack, "", @progbits
