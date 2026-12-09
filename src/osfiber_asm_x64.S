// Copyright 2019 The Marl Authors.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#if defined(__x86_64__)

#define MARL_BUILD_ASM 1
#include "marl/osfiber_asm_x64.h"

// endbr64 marks a valid indirect-branch target for Intel CET / IBT. It is
// encoded as .byte (F3 0F 1E FA) rather than with the endbr64 mnemonic so that
// this file assembles with toolchains predating CET. On CPUs without CET the
// encoding is a multi-byte NOP, so it is safe to emit unconditionally.
//
// NOTE: no .note.gnu.property IBT/SHSTK marking is emitted for this object on
// purpose. marl_fiber_swap() resumes a fiber by jumping to a *return address*
// that is not an ENDBR target, so the object is not IBT compatible; declaring
// IBT support would make the loader enable IBT process-wide and fault on that
// jump. marl_fiber_swap() itself still needs the ENDBR because it is an
// exported function that may be reached through an indirect branch (e.g. a
// PLT stub or a function pointer).
#define MARL_ENDBR64() .byte 0xf3, 0x0f, 0x1e, 0xfa

// void marl_fiber_swap(marl_fiber_context* from, const marl_fiber_context* to)
// rdi: from
// rsi: to
.text
.global MARL_ASM_SYMBOL(marl_fiber_swap)
.align 4
MARL_ASM_SYMBOL(marl_fiber_swap):
    MARL_ENDBR64()

    // Save context 'from'

    // Store callee-preserved registers
    movq        %rbx, MARL_REG_RBX(%rdi)
    movq        %rbp, MARL_REG_RBP(%rdi)
    movq        %r12, MARL_REG_R12(%rdi)
    movq        %r13, MARL_REG_R13(%rdi)
    movq        %r14, MARL_REG_R14(%rdi)
    movq        %r15, MARL_REG_R15(%rdi)

    movq        (%rsp), %rcx             /* call stores the return address on the stack before jumping */
    movq        %rcx, MARL_REG_RIP(%rdi)
    leaq        8(%rsp), %rcx            /* skip the pushed return address */
    movq        %rcx, MARL_REG_RSP(%rdi)

    // Save the floating point control state (MXCSR: rounding mode, FTZ, DAZ and
    // exception masks/flags; x87 CW: x87 rounding and exception masks). Without
    // this, two fibers interleaved on the same thread silently share (and
    // corrupt) each other's rounding mode.
    stmxcsr     MARL_REG_MXCSR(%rdi)
    fnstcw      MARL_REG_X87CW(%rdi)

    // Load context 'to'
    movq        %rsi, %r8

    // Load callee-preserved registers
    movq        MARL_REG_RBX(%r8), %rbx
    movq        MARL_REG_RBP(%r8), %rbp
    movq        MARL_REG_R12(%r8), %r12
    movq        MARL_REG_R13(%r8), %r13
    movq        MARL_REG_R14(%r8), %r14
    movq        MARL_REG_R15(%r8), %r15

    // Load first two call parameters
    movq        MARL_REG_RDI(%r8), %rdi
    movq        MARL_REG_RSI(%r8), %rsi

    // Load the floating point control state of 'to'. Both instructions only
    // touch control words: no general purpose register, x87 stack register or
    // SSE register is modified, so the swap ABI (rdi/rsi/r8/rcx volatile, all
    // callee-saved registers preserved) is unaffected.
    ldmxcsr     MARL_REG_MXCSR(%r8)
    fldcw       MARL_REG_X87CW(%r8)

    // Load stack pointer
    movq        MARL_REG_RSP(%r8), %rsp

    // Load instruction pointer, and jump
    movq        MARL_REG_RIP(%r8), %rcx
    jmp         *%rcx

// Mark the stack as non-executable. Without this note the linker (and glibc's
// dlopen()) treats the object as requiring an executable stack, which fails on
// hardened / glibc >= 2.41 systems.
#if defined(__ELF__)
.section .note.GNU-stack,"",@progbits
#endif

#endif // defined(__x86_64__)
