#include "scheduler.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <exception>

// Three ways to run a script on its own stack:
//   _WIN32                fibers
//   SHVI_SCHED_STACKSWAP  x86-64 ELF (Linux, PS5): our own stack switch, below. The PS5 libc's swapcontext
//                         returns -1 and never switches (proven on hardware), so ucontext is not an option there.
//   otherwise             ucontext (macOS)
#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#elif defined(__x86_64__) && defined(__ELF__)
#  define SHVI_SCHED_STACKSWAP 1
#else
#  include <ucontext.h>
#endif

#if defined(SHVI_SCHED_STACKSWAP)
// void shvi_stack_swap(void** save_sp, void* load_sp)
// Saves the SysV callee-saved state (rbx, rbp, r12-r15, MXCSR, x87 control word) on the current stack,
// stores the stack pointer in *save_sp, then loads load_sp and restores the same state from it.
// A new stack is primed by PrimeStack so its first swap "returns" into shvi_stack_start, which calls
// r13(r12) with a 16-byte-aligned stack. The entry function never returns.
extern "C" void shvi_stack_swap(void** save_sp, void* load_sp);
extern "C" void shvi_stack_start();
asm(R"(
    .text
    .p2align 4
    .globl shvi_stack_swap
    .hidden shvi_stack_swap
    .type shvi_stack_swap, @function
shvi_stack_swap:
    pushq %rbp
    pushq %rbx
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    subq $8, %rsp
    stmxcsr (%rsp)
    fnstcw 4(%rsp)
    movq %rsp, (%rdi)
    movq %rsi, %rsp
    ldmxcsr (%rsp)
    fldcw 4(%rsp)
    addq $8, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbx
    popq %rbp
    ret
    .size shvi_stack_swap, .-shvi_stack_swap

    .p2align 4
    .globl shvi_stack_start
    .hidden shvi_stack_start
    .type shvi_stack_start, @function
shvi_stack_start:
    movq %r12, %rdi
    callq *%r13
    ud2
    .size shvi_stack_start, .-shvi_stack_start
)");
#endif

namespace shvi::engine {

enum class State { Ready, Done, Crashed, Removed };

struct Scheduler::Caller {
#if defined(_WIN32)
    void* fiber = nullptr;
#elif defined(SHVI_SCHED_STACKSWAP)
    void* sp = nullptr;
#else
    ucontext_t ctx{};
#endif
};

struct Scheduler::Script {
    int id = 0;
    void* owner = nullptr;
    ScriptFn fn = nullptr;
    void* user = nullptr;
    std::size_t stack = 0;
    std::uint64_t wakeAt = 0;
    State state = State::Ready;
    Scheduler* sched = nullptr;
    bool started = false;
#if defined(_WIN32)
    void* fiber = nullptr;
#elif defined(SHVI_SCHED_STACKSWAP)
    void* sp = nullptr;
    std::unique_ptr<unsigned char[]> stackMem;
#else
    ucontext_t ctx{};
    std::unique_ptr<unsigned char[]> stackMem;
#endif
};

namespace {

#if defined(SHVI_PLATFORM_PS5)
// The PS5 mod image is mapped by the payload loader, which runs init_array but SKIPS the CRT entry
// (_start): emulated TLS (prospero-clang's default, there is no PT_TLS) is therefore never initialized,
// so the first __emutls_get_address faults (observed: SIGSEGV read at 0x70 on the first `t_current = s`,
// before any coroutine runs). The scheduler drives one coroutine at a time on a single thread (the
// runtime thread), so a plain global is equivalent here and avoids emulated TLS entirely. Keep real
// thread_local on every other platform, where the CRT sets TLS up.
Scheduler::Script* t_current = nullptr;
#else
thread_local Scheduler::Script* t_current = nullptr;
#endif

void RunBody(Scheduler::Script* s) {
    try {
        s->fn(s->user);
        s->state = State::Done;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[shvi] script %d threw: %s\n", s->id, e.what());
        s->state = State::Crashed;
    } catch (...) {
        std::fprintf(stderr, "[shvi] script %d threw a non-std exception\n", s->id);
        s->state = State::Crashed;
    }
}

#if defined(_WIN32)
void __stdcall FiberEntry(void* p);
#elif defined(SHVI_SCHED_STACKSWAP)
void StackEntry(Scheduler::Script* s);
#else
// makecontext passes int arguments: split the pointer in two.
void UcontextEntry(unsigned lo, unsigned hi);
#endif

}  // namespace

// Friend-free access: the entry trampolines only need the caller context, reached through sched.
struct SchedulerAccess {
#if defined(_WIN32)
    static void* CallerFiber(Scheduler::Script* s);
#elif defined(SHVI_SCHED_STACKSWAP)
    static void* CallerSp(Scheduler::Script* s);
#else
    static ucontext_t* CallerCtx(Scheduler::Script* s);
#endif
};

namespace {
#if defined(_WIN32)
void __stdcall FiberEntry(void* p) {
    auto* s = static_cast<Scheduler::Script*>(p);
    RunBody(s);
    for (;;) SwitchToFiber(SchedulerAccess::CallerFiber(s));  // a fiber proc must never return
}
#elif defined(SHVI_SCHED_STACKSWAP)
void StackEntry(Scheduler::Script* s) {
    RunBody(s);
    for (;;) shvi_stack_swap(&s->sp, SchedulerAccess::CallerSp(s));  // the stack is reaped, never resumed
}

// Lay out a fresh stack as if shvi_stack_swap had saved it: control state, r15..r12, rbx, rbp, then the
// return address shvi_stack_start. The return slot sits 8 below a 16-byte boundary, so shvi_stack_start
// runs with rsp 16-aligned and its call gives the entry the ABI's alignment.
void* PrimeStack(unsigned char* mem, std::size_t size, Scheduler::Script* s) {
    auto top = (reinterpret_cast<std::uintptr_t>(mem) + size) & ~std::uintptr_t(15);
    auto* slot = reinterpret_cast<std::uint64_t*>(top - 24);  // after `ret`, rsp = top - 16
    slot[1] = 0;                                                         // padding above the return slot
    slot[0] = reinterpret_cast<std::uint64_t>(&shvi_stack_start);       // ret target
    slot[-1] = 0;                                                        // rbp
    slot[-2] = 0;                                                        // rbx
    slot[-3] = reinterpret_cast<std::uint64_t>(s);                       // r12 -> rdi
    slot[-4] = reinterpret_cast<std::uint64_t>(&StackEntry);             // r13 -> call target
    slot[-5] = 0;                                                        // r14
    slot[-6] = 0;                                                        // r15
    slot[-7] = 0x1F80u | (std::uint64_t(0x037Fu) << 32);                 // MXCSR default, x87 CW default
    return &slot[-7];
}
#else
void UcontextEntry(unsigned lo, unsigned hi) {
    auto* s = reinterpret_cast<Scheduler::Script*>((static_cast<std::uintptr_t>(hi) << 32) | lo);
    RunBody(s);
    setcontext(SchedulerAccess::CallerCtx(s));
}
#endif
}  // namespace

Scheduler::Scheduler(Clock clock) : clock_(std::move(clock)), caller_(std::make_unique<Caller>()) {
    if (!clock_)
        clock_ = [] {
            using namespace std::chrono;
            return static_cast<std::uint64_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
        };
}

Scheduler::~Scheduler() {
#if defined(_WIN32)
    for (auto& s : scripts_)
        if (s->fiber) DeleteFiber(s->fiber);
#endif
}

int Scheduler::Add(void* owner, ScriptFn fn, void* user, std::size_t stackSize) {
    auto s = std::make_unique<Script>();
    std::lock_guard lock(mutex_);
    s->id = nextId_++;
    s->owner = owner;
    s->fn = fn;
    s->user = user;
    s->stack = stackSize ? stackSize : kDefaultStack;
    s->sched = this;
    int id = s->id;
    pending_.push_back(std::move(s));
    return id;
}

void Scheduler::RemoveOwner(void* owner) {
    std::lock_guard lock(mutex_);
    removals_.push_back(owner);
}

void Scheduler::KillAll() {
    std::lock_guard lock(mutex_);
    killAll_ = true;
}

void Scheduler::Tick() {
    {
        std::lock_guard lock(mutex_);
        for (auto& p : pending_) scripts_.push_back(std::move(p));
        pending_.clear();
        for (void* owner : removals_)
            for (auto& s : scripts_)
                if (s->owner == owner) s->state = State::Removed;
        removals_.clear();
        if (killAll_)
            for (auto& s : scripts_) s->state = State::Removed;
    }
#if defined(_WIN32)
    caller_->fiber = IsThreadAFiber() ? GetCurrentFiber() : ConvertThreadToFiber(nullptr);
    if (!caller_->fiber) return;
#endif
    const std::uint64_t now = clock_();
    for (std::size_t i = 0; i < scripts_.size(); ++i) {
        Script* s = scripts_[i].get();
        if (s->state != State::Ready || now < s->wakeAt) continue;
        if (!s->started) {
            s->started = true;
#if defined(_WIN32)
            s->fiber = CreateFiber(s->stack, &FiberEntry, s);
            if (!s->fiber) { s->state = State::Crashed; continue; }
#elif defined(SHVI_SCHED_STACKSWAP)
            s->stackMem.reset(new (std::nothrow) unsigned char[s->stack]);
            if (!s->stackMem) { s->state = State::Crashed; continue; }
            s->sp = PrimeStack(s->stackMem.get(), s->stack, s);
#else
            s->stackMem.reset(new (std::nothrow) unsigned char[s->stack]);
            if (!s->stackMem || getcontext(&s->ctx) != 0) { s->state = State::Crashed; continue; }
            s->ctx.uc_stack.ss_sp = s->stackMem.get();
            s->ctx.uc_stack.ss_size = s->stack;
            s->ctx.uc_link = &caller_->ctx;
            auto p = reinterpret_cast<std::uintptr_t>(s);
            makecontext(&s->ctx, reinterpret_cast<void (*)()>(&UcontextEntry), 2,
                        static_cast<unsigned>(p & 0xFFFFFFFFu), static_cast<unsigned>(p >> 32));
#endif
        }
        t_current = s;
#if defined(_WIN32)
        SwitchToFiber(s->fiber);
#elif defined(SHVI_SCHED_STACKSWAP)
        shvi_stack_swap(&caller_->sp, s->sp);
#else
        if (swapcontext(&caller_->ctx, &s->ctx) != 0) s->state = State::Crashed;
#endif
        t_current = nullptr;
    }
    Reap();
}

void Scheduler::Reap() {
    auto dead = [](const std::unique_ptr<Script>& s) { return s->state == State::Removed || s->state == State::Done; };
    for (auto& s : scripts_) {
        if (s->state == State::Ready) continue;
#if defined(_WIN32)
        if (s->fiber) { DeleteFiber(s->fiber); s->fiber = nullptr; }
#else
        s->stackMem.reset();
#endif
    }
    scripts_.erase(std::remove_if(scripts_.begin(), scripts_.end(), dead), scripts_.end());
}

void Scheduler::Wait(std::uint32_t ms) {
    Script* s = t_current;
    if (!s) return;
    s->wakeAt = s->sched->clock_() + ms;
#if defined(_WIN32)
    SwitchToFiber(s->sched->caller_->fiber);
#elif defined(SHVI_SCHED_STACKSWAP)
    shvi_stack_swap(&s->sp, s->sched->caller_->sp);
#else
    swapcontext(&s->ctx, &s->sched->caller_->ctx);
#endif
}

bool Scheduler::InScript() { return t_current != nullptr; }

std::size_t Scheduler::Live() const {
    std::lock_guard lock(mutex_);
    std::size_t n = pending_.size();
    for (auto& s : scripts_) n += s->state == State::Ready ? 1 : 0;
    return n;
}

std::size_t Scheduler::Crashed() const {
    std::size_t n = 0;
    for (auto& s : scripts_) n += s->state == State::Crashed ? 1 : 0;
    return n;
}

#if defined(_WIN32)
void* SchedulerAccess::CallerFiber(Scheduler::Script* s) { return s->sched->caller_->fiber; }
#elif defined(SHVI_SCHED_STACKSWAP)
void* SchedulerAccess::CallerSp(Scheduler::Script* s) { return s->sched->caller_->sp; }
#else
ucontext_t* SchedulerAccess::CallerCtx(Scheduler::Script* s) { return &s->sched->caller_->ctx; }
#endif

}  // namespace shvi::engine
