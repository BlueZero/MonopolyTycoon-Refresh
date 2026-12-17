/* Linux x86-64 user segments: 0x23 compat code, 0x2b data, 0x33 long code.
 * R12..R15 are inaccessible to the i386 instruction stream. Keep both
 * stacks, native TLS, the guest thread block and return path independent
 * for nested callbacks. No system call is made from compatibility mode. */
.text
.globl enter_guest
.hidden enter_guest
.type enter_guest,@function
enter_guest:
    push %rbp
    push %rbx
    push %r12
    push %r13
    push %r14
    push %r15
    mov %fs,%ax
    push %rax
    mov %gs,%ax
    push %rax
    rdgsbase %rax
    push %rax
    mov %rsp,%r12
    rdfsbase %r13
    mov %rdx,%r14
    lea .Lnative(%rip),%r15
    mov %edi,%ecx
    mov %esi,%esp
    mov $0x2b,%eax
    mov %ax,%ds
    mov %ax,%es
    /* A base alone is not enough: a null segment faults in compat mode.
     * Load flat, present user descriptors before setting thread bases. */
    mov %ax,%fs
    mov %ax,%gs
.Lguest:
    wrgsbase %r14
    wrfsbase %r14
    pushq $0x23
    push %rcx
    lretq

.Lnative:
    wrfsbase %r13
    mov (%r12),%r10
    wrgsbase %r10
    mov %esp,%r11d
    mov %r12,%rsp
    cld
    cmp $-1,%eax
    je .Ldone
    /* Guest cdecl: continuation, return address, then argument words. */
    push %rdi
    push %rsi
    push %r11
    sub $8,%rsp
    mov %eax,%edi
    lea 8(%r11),%rsi
    call dispatch_guest
    add $8,%rsp
    pop %r11
    pop %rsi
    pop %rdi
    mov %rax,%rdx
    shr $32,%rdx
    mov (%r11),%ecx
    lea 4(%r11),%rsp
    jmp .Lguest
.Ldone:
    mov 16(%rsp),%fs
    mov 8(%rsp),%gs
    wrfsbase %r13
    wrgsbase %r10
    mov %edx,%eax
    add $24,%rsp
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %rbx
    pop %rbp
    ret
.size enter_guest,.-enter_guest

/* A fault in the engine arrives at a long-mode signal handler with the
 * interrupted FS base. Restore native TLS before invoking any libc code. */
.globl engine_signal
.hidden engine_signal
.type engine_signal,@function
engine_signal:
    lea .Lnative(%rip),%rax
    cmp %rax,%r15
    jne .Lreport
    rdfsbase %rax
    cmp %r14,%rax
    jne .Lreport
    wrfsbase %r13
.Lreport:
    jmp fatal_signal
.size engine_signal,.-engine_signal
.section .note.GNU-stack,"",@progbits
