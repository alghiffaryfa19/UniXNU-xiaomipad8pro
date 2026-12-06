// Linux AArch64 maintenance RAM helper. Read only the reserved 7 MiB CVP
// mailbox. The no-map region requires mmap and aligned loads.
// clang --target=aarch64-linux-gnu -c read-xnu-mailbox.S -o reader.o
// ld.lld -static -s --build-id=none reader.o -o read-xnu-mailbox

.equ MAILBOX_BYTES, 0x700000
.equ BLOCK_BYTES, 4096

.text
.global _start
_start:
    mov x0, #-100              // AT_FDCWD
    adr x1, memory_device
    mov x2, #0                // O_RDONLY
    mov x8, #56               // openat
    svc #0
    tbnz x0, #63, failed

    mov x4, x0
    mov x0, #0
    mov x1, #MAILBOX_BYTES
    mov x2, #1                // PROT_READ
    mov x3, #1                // MAP_SHARED
    mov x5, #0x9cb00000
    mov x8, #222              // mmap
    svc #0
    tbnz x0, #63, failed

    mov x19, x0
    adr x20, buffer
    mov x21, #MAILBOX_BYTES
next_block:
    mov x22, x20
    add x23, x20, #BLOCK_BYTES
copy_word:
    ldr x0, [x19], #8
    str x0, [x22], #8
    cmp x22, x23
    b.lo copy_word

    mov x22, x20
write_block:
    mov x0, #1                // STDOUT_FILENO
    mov x1, x22
    sub x2, x23, x22
    mov x8, #64               // write
    svc #0
    cmp x0, #0
    b.le failed
    add x22, x22, x0
    cmp x22, x23
    b.lo write_block

    subs x21, x21, #BLOCK_BYTES
    b.ne next_block
    mov x0, #0
    b exit

failed:
    mov x0, #1
exit:
    mov x8, #93               // exit
    svc #0

memory_device:
    .asciz "/dev/mem"

.bss
.balign 8
buffer:
    .skip BLOCK_BYTES

.section .note.GNU-stack,"",@progbits
