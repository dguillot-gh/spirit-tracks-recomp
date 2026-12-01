#include "fiber.hpp"

#include <cstdlib>

#ifdef _WIN32
#include <windows.h>

namespace ntr {

struct Fiber {
    void* handle = nullptr;
    bool owns = false;
    FiberEntry entry = nullptr;
    void* arg = nullptr;
};

static void WINAPI fiber_trampoline(void* p) {
    Fiber* f = static_cast<Fiber*>(p);
    f->entry(f->arg);
    std::abort();  // fiber entries never return
}

Fiber* fiber_init_thread() {
    Fiber* f = new Fiber;
    f->handle = ConvertThreadToFiber(nullptr);
    if (!f->handle) f->handle = GetCurrentFiber();
    return f;
}

Fiber* fiber_create(std::size_t stack_size, FiberEntry entry, void* arg) {
    Fiber* f = new Fiber;
    f->owns = true;
    f->entry = entry;
    f->arg = arg;
    f->handle = CreateFiberEx(64 * 1024, stack_size, FIBER_FLAG_FLOAT_SWITCH, fiber_trampoline, f);
    if (!f->handle) std::abort();
    return f;
}

void fiber_switch(Fiber*, Fiber* to) { SwitchToFiber(to->handle); }

void fiber_destroy(Fiber* f) {
    if (f->owns) DeleteFiber(f->handle);
    delete f;
}

}  // namespace ntr

#elif (defined(__aarch64__) && (defined(__ANDROID__) || defined(__APPLE__))) || (defined(__x86_64__) && defined(__APPLE__))
// Android's C library has no makecontext/swapcontext (and macOS's are deprecated): a small context switch of our own. A suspended fiber's stack
// holds its callee-saved registers (AAPCS64: x19-x30, d8-d15; x86-64 System V: rbx, rbp, r12-r15, MXCSR and the
// x87 control word); its stack pointer is all a Fiber keeps.
#include <cstdint>

#ifdef __APPLE__  // (Mach-O: C symbols take a leading underscore; no .type / .size)
#define NTR_SYM(n) "_" #n
#define NTR_TYPE(n) ""
#define NTR_SIZE(n) ""
#else
#define NTR_SYM(n) #n
#define NTR_TYPE(n) ".type " #n ", %function\n"
#define NTR_SIZE(n) ".size " #n ", .-" #n "\n"
#endif

extern "C" void ntr_fiber_swap(void** save_sp, void* new_sp);
extern "C" void ntr_fiber_start();
extern "C" void ntr_fiber_run(void* fiber);

#if defined(__x86_64__)
// Intel Macs. save_sp in rdi, new_sp in rsi. The frame, from the saved stack pointer up: MXCSR (low 4 bytes) and the
// x87 control word, r15, r14, r13, r12, rbx, rbp, then the return address.
__asm__(
    ".text\n"
    ".p2align 4\n"
    ".global " NTR_SYM(ntr_fiber_swap) "\n"
    NTR_SYM(ntr_fiber_swap) ":\n"
    "  pushq %rbp\n"
    "  pushq %rbx\n"
    "  pushq %r12\n"
    "  pushq %r13\n"
    "  pushq %r14\n"
    "  pushq %r15\n"
    "  subq $8, %rsp\n"
    "  stmxcsr (%rsp)\n"
    "  fnstcw 4(%rsp)\n"
    "  movq %rsp, (%rdi)\n"
    "  movq %rsi, %rsp\n"
    "  ldmxcsr (%rsp)\n"
    "  fldcw 4(%rsp)\n"
    "  addq $8, %rsp\n"
    "  popq %r15\n"
    "  popq %r14\n"
    "  popq %r13\n"
    "  popq %r12\n"
    "  popq %rbx\n"
    "  popq %rbp\n"
    "  ret\n"
    // A new fiber's first switch "returns" here with its Fiber in rbx (and rsp 16-byte aligned, ready for a call).
    ".global " NTR_SYM(ntr_fiber_start) "\n"
    NTR_SYM(ntr_fiber_start) ":\n"
    "  movq %rbx, %rdi\n"
    "  call " NTR_SYM(ntr_fiber_run) "\n"
    "  ud2\n");
#else
__asm__(
    ".text\n"
    ".p2align 2\n"
    ".global " NTR_SYM(ntr_fiber_swap) "\n"
    NTR_TYPE(ntr_fiber_swap)
    NTR_SYM(ntr_fiber_swap) ":\n"
    "  sub sp, sp, #160\n"
    "  stp x19, x20, [sp, #0]\n"
    "  stp x21, x22, [sp, #16]\n"
    "  stp x23, x24, [sp, #32]\n"
    "  stp x25, x26, [sp, #48]\n"
    "  stp x27, x28, [sp, #64]\n"
    "  stp x29, x30, [sp, #80]\n"
    "  stp d8, d9, [sp, #96]\n"
    "  stp d10, d11, [sp, #112]\n"
    "  stp d12, d13, [sp, #128]\n"
    "  stp d14, d15, [sp, #144]\n"
    "  mov x2, sp\n"
    "  str x2, [x0]\n"
    "  mov sp, x1\n"
    "  ldp x19, x20, [sp, #0]\n"
    "  ldp x21, x22, [sp, #16]\n"
    "  ldp x23, x24, [sp, #32]\n"
    "  ldp x25, x26, [sp, #48]\n"
    "  ldp x27, x28, [sp, #64]\n"
    "  ldp x29, x30, [sp, #80]\n"
    "  ldp d8, d9, [sp, #96]\n"
    "  ldp d10, d11, [sp, #112]\n"
    "  ldp d12, d13, [sp, #128]\n"
    "  ldp d14, d15, [sp, #144]\n"
    "  add sp, sp, #160\n"
    "  ret\n"
    NTR_SIZE(ntr_fiber_swap)
    // A new fiber's first switch "returns" here with its Fiber in x19.
    ".global " NTR_SYM(ntr_fiber_start) "\n"
    NTR_TYPE(ntr_fiber_start)
    NTR_SYM(ntr_fiber_start) ":\n"
    "  mov x0, x19\n"
    "  bl " NTR_SYM(ntr_fiber_run) "\n"
    "  brk #0\n"
    NTR_SIZE(ntr_fiber_start));
#endif

namespace ntr {

struct Fiber {
    void* sp = nullptr;  // saved stack pointer while suspended
    void* stack = nullptr;
    FiberEntry entry = nullptr;
    void* arg = nullptr;
};

}  // namespace ntr

extern "C" void ntr_fiber_run(void* p) {
    ntr::Fiber* f = static_cast<ntr::Fiber*>(p);
    f->entry(f->arg);
    std::abort();  // fiber entries never return
}

namespace ntr {

Fiber* fiber_init_thread() { return new Fiber; }

Fiber* fiber_create(std::size_t stack_size, FiberEntry entry, void* arg) {
    Fiber* f = new Fiber;
    f->entry = entry;
    f->arg = arg;
    f->stack = std::malloc(stack_size);
    if (!f->stack) std::abort();
#if defined(__x86_64__)
    // The first switch to it pops this frame: default MXCSR and x87 control word, rbx = the Fiber, rbp = 0 (end of the
    // frame chain), then "returns" to the start stub with rsp 16-byte aligned. The top slot is left as padding.
    uintptr_t top = (reinterpret_cast<uintptr_t>(f->stack) + stack_size) & ~uintptr_t(15);
    uint64_t* frame = reinterpret_cast<uint64_t*>(top - 80);
    for (int i = 0; i < 10; i++) frame[i] = 0;
    frame[0] = 0x1F80u | (uint64_t(0x037Fu) << 32);                 // MXCSR, x87 control word
    frame[5] = reinterpret_cast<uint64_t>(f);                       // rbx
    frame[6] = 0;                                                    // rbp
    frame[7] = reinterpret_cast<uint64_t>(&ntr_fiber_start);        // return address
#else
    // The first switch to it pops this frame: x19 = the Fiber, x29 = 0 (end of the frame chain), x30 = the start stub.
    uintptr_t top = (reinterpret_cast<uintptr_t>(f->stack) + stack_size) & ~uintptr_t(15);
    uint64_t* frame = reinterpret_cast<uint64_t*>(top - 160);
    for (int i = 0; i < 20; i++) frame[i] = 0;
    frame[0] = reinterpret_cast<uint64_t>(f);                       // x19
    frame[10] = 0;                                                   // x29
    frame[11] = reinterpret_cast<uint64_t>(&ntr_fiber_start);       // x30
#endif
    f->sp = frame;
    return f;
}

void fiber_switch(Fiber* from, Fiber* to) { ntr_fiber_swap(&from->sp, to->sp); }

void fiber_destroy(Fiber* f) {
    std::free(f->stack);
    delete f;
}

}  // namespace ntr

#else
#include <ucontext.h>

#include <cstdint>

namespace ntr {

struct Fiber {
    ucontext_t ctx{};
    void* stack = nullptr;
    FiberEntry entry = nullptr;
    void* arg = nullptr;
};

static void fiber_trampoline(unsigned lo, unsigned hi) {
    Fiber* f = reinterpret_cast<Fiber*>((uintptr_t(hi) << 32) | uintptr_t(lo));
    f->entry(f->arg);
    std::abort();
}

Fiber* fiber_init_thread() { return new Fiber; }

Fiber* fiber_create(std::size_t stack_size, FiberEntry entry, void* arg) {
    Fiber* f = new Fiber;
    f->entry = entry;
    f->arg = arg;
    f->stack = std::malloc(stack_size);
    getcontext(&f->ctx);
    f->ctx.uc_stack.ss_sp = f->stack;
    f->ctx.uc_stack.ss_size = stack_size;
    f->ctx.uc_link = nullptr;
    uintptr_t p = reinterpret_cast<uintptr_t>(f);
    makecontext(&f->ctx, reinterpret_cast<void (*)()>(fiber_trampoline), 2, unsigned(p & 0xFFFFFFFFu), unsigned(p >> 32));
    return f;
}

void fiber_switch(Fiber* from, Fiber* to) { swapcontext(&from->ctx, &to->ctx); }

void fiber_destroy(Fiber* f) {
    std::free(f->stack);
    delete f;
}

}  // namespace ntr
#endif
