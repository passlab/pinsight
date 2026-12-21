/* Two libraries for case C11 of calling_context_test.sh, built from this one
 * file with two values of FRAME and SLOT: the same code at the same offsets,
 * frames of another size. Loaded one after the other at the same address,
 * the second is unwound wrongly by a rule kept for the first.
 *
 *   void cc_unload_f(void (*cb)(void), void *word)
 * stores `word` in its frame at SLOT and calls cb.
 *
 *   A: FRAME 0x18, SLOT 0x10   a frame of 0x18 bytes, the word in it
 *   B: FRAME 0x118, SLOT 0x18  a frame of 0x118 bytes, the word where A's
 *                              rule looks for the return address
 *
 * The caller gives as `word` a return address in another function: unwound
 * by A's rule, B's frame returns there, and a walk that goes on by the frame
 * pointer gives a path through that function in place of the caller. Every
 * instruction has a fixed length (imm32, disp32), so A and B have the call
 * at the same offset. FRAME = 8 mod 16 keeps the stack aligned at the call.
 */
#ifndef FRAME
#define FRAME 0x18
#endif
#ifndef SLOT
#define SLOT 0x10
#endif
        .text
        .globl  cc_unload_f
        .type   cc_unload_f, @function
cc_unload_f:
        .cfi_startproc
        .byte   0x48, 0x81, 0xec        /* sub $FRAME, %rsp */
        .long   FRAME
        .cfi_def_cfa_offset FRAME + 8
        .byte   0x48, 0x89, 0xb4, 0x24  /* mov %rsi, SLOT(%rsp) */
        .long   SLOT
        call    *%rdi
        .byte   0x48, 0x81, 0xc4        /* add $FRAME, %rsp */
        .long   FRAME
        .cfi_def_cfa_offset 8
        ret
        .cfi_endproc
        .size   cc_unload_f, .-cc_unload_f
        .section .note.GNU-stack, "", @progbits
