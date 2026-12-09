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

#include "marl/osfiber_asm_x64.h"

#include "marl/export.h"

//You can find an explanation of this code here: https://github.com/google/marl/issues/199

MARL_EXPORT
void marl_fiber_trampoline(void (*target)(void*), void* arg) {
  target(arg);
}

MARL_EXPORT
void marl_fiber_set_target(struct marl_fiber_context* ctx,
                           void* stack,
                           uint32_t stack_size,
                           void (*target)(void*),
                           void* arg) {
  uintptr_t* stack_top = (uintptr_t*)((uint8_t*)(stack) + stack_size);
  ctx->RIP = (uintptr_t)&marl_fiber_trampoline;
  ctx->RDI = (uintptr_t)target;
  ctx->RSI = (uintptr_t)arg;
  // RSP points at the slot that holds the (fake) return address of the
  // trampoline. Zero *that* slot so that a debugger or unwinder walking the
  // stack at the top of a fresh fiber terminates instead of reading whatever
  // happened to be in the stack allocation. stack_top[-3] *is* (%rsp) once
  // marl_fiber_swap() jumps to RIP, leaving (%rsp) 8-byte aligned and %rsp+8
  // 16-byte aligned, as required by the x86-64 SysV ABI at function entry.
  ctx->RSP = (uintptr_t)&stack_top[-3];
  stack_top[-3] = 0;  // No return target.
  stack_top[-2] = 0;  // Fake stack frame: keep the scratch slots deterministic.
  stack_top[-1] = 0;

  // Fibers are isolated from each other's floating point control state: the
  // FP control words are saved and restored by marl_fiber_swap(). A fiber that
  // has never run yet inherits the control state of the thread that created it
  // (rather than the zero value, which would leave every FP exception
  // unmasked).
  {
    uint32_t mxcsr = 0;
    uint16_t x87cw = 0;
    __asm__ __volatile__("stmxcsr %0" : "=m"(mxcsr));
    __asm__ __volatile__("fnstcw %0" : "=m"(x87cw));
    ctx->MXCSR = mxcsr;
    ctx->X87CW = x87cw;
  }
}

#endif  // defined(__x86_64__)
