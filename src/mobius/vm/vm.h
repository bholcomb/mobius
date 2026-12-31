#ifndef MOBIUS_VM_VM_H
#define MOBIUS_VM_VM_H

#include "vm/bytecode.h"
#include "data/value.h"
#include <mobius/mobius.h>

#include <vector>
#include <cstdint>
#include <limits>
#include <new>
#include <string>

class MobiusState;
class ExecutionContext;
class FutureValue;
struct InternalError;

#include "state/mobius_state.h"
#include "fiber/fiber_mutex.h"

// ============================================================================
// Upvalue — runtime representation of a captured variable
// ============================================================================

// Reference counted: an Upvalue is legitimately shared — between sibling
// closures capturing the same variable, between a closure and the frame that
// tracks it for closing, and across fibers when a closure is spawned. Before
// refcounting, nothing ever freed these: every captured variable leaked its
// Upvalue plus whatever the closed Value pinned. Atomic because closures
// cross fiber worker threads.
struct Upvalue {
    Value* location;
    Value  closed;
    bool   is_open;
    std::atomic<int> refcount;
    GcHeader gc_;   // tracing-GC registry link

    // `heap`: the owning state's (state->gcHeap()).
    explicit Upvalue(GcHeap* heap) : location(nullptr), is_open(true), refcount(1) {
        gc_track(heap, &gc_, GC_UPVALUE, this);
    }
    ~Upvalue() { gc_untrack(&gc_); }

    // Pool-backed allocation; definitions in vm.cpp (core).
    static void* operator new(size_t sz);
    static void* operator new(size_t sz, const std::nothrow_t&) noexcept;
    static void  operator delete(void* p, size_t sz) noexcept;
    static void  operator delete(void* p) noexcept;
    static void  operator delete(void* p, const std::nothrow_t&) noexcept;

    void retain() { refcount.fetch_add(1, std::memory_order_relaxed); }
    void release() {
        if (refcount.fetch_sub(1, std::memory_order_acq_rel) <= 1) {
            // Acyclic zero: free now. During a sweep the collector owns any
            // tracked object whose count hits zero (it is in the dead list).
            if (!gc_is_sweeping()) delete this;
        }
    }
};

// ============================================================================
// CallInfo — one per active function invocation in the VM
//
// Uses pointer+count for upvalues instead of std::vector to eliminate
// heap allocation on every function call.
// ============================================================================

static constexpr int CALLINFO_INLINE_UPVALS = 4;

struct CallInfo {
    Prototype*  proto;
    uint32_t*   ip;
    int         base;
    int         nresults;

    Upvalue**   upvalues;
    int         upvalue_count;
    int         upvalue_capacity;
    Upvalue*    inline_upvals[CALLINFO_INLINE_UPVALS];

    CallInfo() : proto(nullptr), ip(nullptr), base(0), nresults(0),
                 upvalues(inline_upvals), upvalue_count(0),
                 upvalue_capacity(CALLINFO_INLINE_UPVALS) {}

    CallInfo(const CallInfo&) = delete;
    CallInfo& operator=(const CallInfo&) = delete;

    // The list owns one reference to each entry: retained on insertion
    // (pushUpvalue / setUpvaluesFrom), released whenever entries are dropped.

    void releaseEntries() {
        for (int i = 0; i < upvalue_count; i++)
            if (upvalues[i]) upvalues[i]->release();
    }

    void initUpvalues() {
        releaseEntries();
        if (upvalues != inline_upvals) delete[] upvalues;
        upvalues = inline_upvals;
        upvalue_count = 0;
        upvalue_capacity = CALLINFO_INLINE_UPVALS;
    }

    // ip is deliberately NOT initialized here: every reader (the return
    // path's refreshFrame, error backtraces) consumes ci->ip only after a
    // call site (f.ci->ip = f.ip) or VM_ERROR stored it. Nor are upvalues
    // touched: every slot above the live depth is clean — callStackPop
    // clears on the way down, slots are born clean, and growCallStack
    // copies only live frames (guarded by tests/basic/test_deep_recursion).
    void reset(Prototype* p, int b, int nr) {
        proto = p; base = b; nresults = nr;
    }

    bool setUpvaluesFrom(Upvalue** src, int count) {
        releaseEntries();
        if (upvalues != inline_upvals) delete[] upvalues;
        upvalue_count = 0;
        if (count <= CALLINFO_INLINE_UPVALS) {
            upvalues = inline_upvals;
            upvalue_capacity = CALLINFO_INLINE_UPVALS;
        } else {
            upvalues = new (std::nothrow) Upvalue*[count];
            if (!upvalues) {
                upvalues = inline_upvals;
                upvalue_capacity = CALLINFO_INLINE_UPVALS;
                return false;
            }
            upvalue_capacity = count;
        }
        for (int i = 0; i < count; i++) {
            upvalues[i] = src[i];
            if (src[i]) src[i]->retain();
        }
        upvalue_count = count;
        return true;
    }

    bool pushUpvalue(Upvalue* uv) {
        if (upvalue_count >= upvalue_capacity) {
            if (upvalue_capacity > std::numeric_limits<int>::max() / 2) {
                return false;
            }
            int new_cap = upvalue_capacity * 2;
            Upvalue** new_buf = new (std::nothrow) Upvalue*[new_cap];
            if (!new_buf) {
                return false;
            }
            for (int i = 0; i < upvalue_count; i++) new_buf[i] = upvalues[i];
            if (upvalues != inline_upvals) delete[] upvalues;
            upvalues = new_buf;
            upvalue_capacity = new_cap;
        }
        upvalues[upvalue_count++] = uv;
        uv->retain();
        return true;
    }

    void clearUpvalues() {
        releaseEntries();
        if (upvalues != inline_upvals) delete[] upvalues;
        upvalues = inline_upvals;
        upvalue_count = 0;
        upvalue_capacity = CALLINFO_INLINE_UPVALS;
    }

    ~CallInfo() {
        releaseEntries();
        if (upvalues != inline_upvals) delete[] upvalues;
    }
};

// ============================================================================
// MobiusVM — register-based bytecode virtual machine
// ============================================================================



struct VMFrame;

class MobiusVM {
public:
    // Call a native function value with `nargs` arguments on the native
    // stack. Built-in natives (aux 0) are called directly, with no userdata;
    // host functions (mobius_register_function / mobius_stack_pushFunction)
    // go through invokeHostFunction for their userdata and threading.
    MOBIUS_FORCEINLINE int invokeNative(const Value& func, int nargs) {
        if (MOBIUS_LIKELY(func.aux == 0)) return func.as.native_function(state_, nargs, nullptr);
        return invokeHostFunction(func, nargs);
    }
    int invokeHostFunction(const Value& func, int nargs);

    explicit MobiusVM(MobiusState* state);
    ~MobiusVM();

    int execute(Prototype* proto);
    int executeDirect(Prototype* proto);
    MOBIUS_FORCEINLINE void refreshFrame(VMFrame& f);

    static inline int64_t  vm_extract_int64(const Value& v);
    static inline uint64_t vm_extract_uint64(const Value& v);
    static inline double   vm_extract_double(const Value& v);
    static inline bool     vm_use_unsigned(const Value& l, const Value& r);

    void runtimeError(const char* fmt, ...);
    int currentLine() const;
    // The script calls that led to the running frame, innermost first,
    // one per line: "called from <file>:<line> in <function>". Empty in
    // the outermost frame.
    std::string callerTraceback() const;

    int callMetamethod(const Value& table_val, MobiusString* mm_name,
                       const Value& lhs, const Value& rhs, Value& out);
    int callTernaryMetamethod(const Value& table_val, MobiusString* mm_name,
                              const Value& a, const Value& b, const Value& c);
    // Call the Mobius function `fn` with `nargs` arguments in fresh
    // registers above the current frame, putting its result in *out. Used
    // for metamethods implemented in Mobius; installs the closure's
    // upvalues and enforces the call depth limit like an ordinary call.
    int callScriptMetamethod(const Value& fn, MobiusString* mm_name,
                             const Value* args, int nargs, Value* out);

    // The VM running on this thread (the running fiber's), or null: a
    // thread_local, reached only through these (see platform/fiber_tls.h).
    static MobiusVM* current();
    static void setCurrent(MobiusVM* vm);

    MobiusState* state_;
    MobiusMetrics* metrics_;

    bool strict_mode_;
    bool warn_on_conversion_;

    NativeCallContext native_ctx_;
    InternalError* last_error_;
    // The value thrown by the error currently propagating, when it came from
    // `throw` (or was rethrown by await): catch blocks receive this original
    // value rather than its text. Any new error clears it (setError).
    // Without it, a thrown table reached a catch as a string whenever it
    // crossed a run() boundary (callbacks, metamethods) or a fiber.
    Value error_value_;
    // Raise a rejected future's error in this VM as the original value.
    void rethrowFutureError(FutureValue* future);
    const char* source_code_;
    ExecutionContext* exec_context_;
    FutureValue* future_ = nullptr;

    std::vector<Value> registers_;
    std::vector<ValueType> type_tags_;
    int        register_capacity_;
    // Raw base pointers of the two vectors above, refreshed on grow. Frame
    // transitions (call/return) recompute regs/tags windows; going through
    // vector::data() re-loads the control block every time because handlers
    // may reallocate, while these members are plain loads.
    Value*     regs_data_ = nullptr;
    ValueType* tags_data_ = nullptr;

    CallInfo*  call_stack_;
    size_t     call_depth_;
    size_t     call_stack_capacity_;

    CallInfo& callStackTop() { return call_stack_[call_depth_]; }
    const CallInfo& callStackTop() const { return call_stack_[call_depth_]; }
    size_t callStackSize() const { return call_depth_ + 1; }

    MOBIUS_FORCEINLINE CallInfo& callStackPush(Prototype* proto, int base, int nresults) {
        call_depth_++;
        if (MOBIUS_UNLIKELY(call_depth_ >= call_stack_capacity_)) growCallStack();
        CallInfo& ci = call_stack_[call_depth_];
        ci.reset(proto, base, nresults);
        return ci;
    }

    MOBIUS_FORCEINLINE void callStackPop() {
        CallInfo& ci = call_stack_[call_depth_];
        if (MOBIUS_UNLIKELY(ci.upvalue_count > 0)) ci.clearUpvalues();
        call_depth_--;
    }

    // Pop the frames above call depth `depth`, closing their upvalues: what
    // a call from native code into a script that failed leaves behind.
    void popFramesTo(size_t depth) {
        while (call_depth_ > depth) {
            if (MOBIUS_UNLIKELY(callStackTop().upvalue_count > 0)) closeUpvalues(callStackTop(), 0);
            callStackPop();
        }
    }

    int callFunction(CallInfo& caller, int func_reg, int nargs, int nresults);
    void closeUpvalues(CallInfo& ci, int from_reg);

    struct AtomicLock {
        FiberMutex* mutex = nullptr;
    };
    std::vector<AtomicLock> atomic_locks_;

    // Heap strings pinned on behalf of native code. mobius_stack_asString and
    // friends hand out borrowed `const char*` pointers; plugins routinely pop
    // the Value and keep using the pointer, which was safe when every string
    // was interned (immortal) but dangles for refcounted heap strings. Each
    // borrowed heap string is retained here and released when the enclosing
    // native call returns (callNative trims to its entry size, handling
    // nesting).
    std::vector<MobiusString*> native_keepalive_;

    // Depth of in-flight native (C) calls on this VM. Nonzero means C++
    // locals may hold heap values invisible to precise root enumeration, so
    // the shadow verifier (and later the collector) must not run.
    int native_depth_ = 0;

    // Script call nesting limit (MobiusConfig::max_call_depth; 0 = none).
    // Frames live on the heap, so without it unbounded recursion ran until
    // the process ran out of memory.
    size_t max_call_depth_ = 0;
    bool callDepthExceeded() const { return call_depth_ >= max_call_depth_; }

    // The count hook (mobius_set_count_hook), this VM's own copy: each
    // fiber has its own VM, so each counts for itself and no counter is
    // shared between threads. The count limit is where the count runs out,
    // as a code address in the running frame's code (in bytes: the hook is
    // due once ip passes it); run() moves it with ip wherever ip jumps,
    // calls or returns, so running straight on counts itself.
    // count_run_ is the innermost run() going on, if any: it is on that
    // run()'s stack, holds the limit while the run goes on (`limit`), and
    // where the run enclosing it had got to (`outer`, in the enclosing
    // run's code, or 0 for the host), which the limit moves back to when
    // it ends. While no run() is going on, the limit is count_limit_: the
    // count left, in bytes (an address in no code). countLimit() is
    // wherever it is now.
    static constexpr uintptr_t kCountUnlimited = (uintptr_t)1 << 62;   // no hook
    MobiusCountHook count_hook_ = nullptr;
    void* count_hook_userdata_ = nullptr;
    uint32_t count_hook_count_ = 0;
    uintptr_t count_limit_ = kCountUnlimited;
    struct CountRun {
        uintptr_t outer;
        CountRun* enclosing;
        uintptr_t limit;
    };
    CountRun* count_run_ = nullptr;
    uintptr_t& countLimit() { return count_run_ ? count_run_->limit : count_limit_; }
    // Set when the hook stopped the script: no try block catches errors
    // until the host gets the error back (and arms the VM again).
    bool count_aborted_ = false;
    std::string count_abort_message_;   // the hook's, to stop it with again
    void armCountHook(MobiusCountHook hook, uint32_t count, void* userdata) {
        count_hook_ = count ? hook : nullptr;
        count_hook_count_ = count_hook_ ? count : 0;
        count_hook_userdata_ = count_hook_ ? userdata : nullptr;
        restartCount();
        count_aborted_ = false;
    }
    // The host starts a script on this VM: take the state's setting.
    void armCountHookFromState() {
        armCountHook(state_->countHook(), state_->countHookCount(), state_->countHookUserdata());
    }
    // `count` instructions, in bytes of code, or kCountUnlimited without a hook.
    uintptr_t countBytes() const {
        return count_hook_ ? (uintptr_t)count_hook_count_ * sizeof(uint32_t) : kCountUnlimited;
    }
    // The count starts again (the host starts a script, the fiber waits):
    // the hook is due once more than `count` instructions have run. In a
    // run, from the running frame's ip, which the instruction that waits
    // saved.
    void restartCount() {
        countLimit() = (count_run_ ? (uintptr_t)callStackTop().ip : 0) + countBytes();
    }
    // run()'s count ran out at `ip`: call the hook, or, once it stopped the
    // script, stop it again. Returns false if the script must stop, with
    // the error set at the running frame's ip.
    bool countRanOut(const uint32_t* ip);
    // Drop the try blocks registered within the run at `base_depth`
    // (an error none of them may catch is leaving it).
    void discardTryBlocks(size_t base_depth);

    // True when the C stack of the running fiber is nearly used up. Native
    // code that calls back into script (metamethods, map/sort callbacks,
    // __tostring) nests run() on the C stack, so recursion through it used
    // to overflow the stack and segfault.
    bool cStackExhausted() const;
    void pinForNative(MobiusString* s) {
        if (s && !s->isImmortal()) { s->retain(); native_keepalive_.push_back(s); }
    }
    void trimNativeKeepalive(size_t keep) {
        while (native_keepalive_.size() > keep) {
            native_keepalive_.back()->release();
            native_keepalive_.pop_back();
        }
    }

    struct TryBlock {
        size_t call_stack_depth;
        uint32_t* catch_ip;
        int catch_reg;
        int base;
        // atomic_locks_.size() at TRY_BEGIN: locks acquired inside the try
        // must be released when an exception unwinds to this handler,
        // otherwise a caught error inside atomic(){} leaves the cell mutex
        // held and the next atomic on another fiber deadlocks.
        size_t atomic_depth;
    };
    std::vector<TryBlock> try_stack_;

    // Only the outer host task may hand its continuation back at yield.
    bool host_task_ = false;
    int run(size_t base_depth);

    void growCallStack();
    // Cold path shared by every VM_HANDLER label: a handler reported an
    // error. If an in-scope try handler exists, unwind the call stack to it
    // and return 0 (the label then refreshes its frame mirror and dispatch
    // continues at the catch ip); otherwise return -1. Takes no VMFrame& so
    // the label's frame mirror never has its address escape into a call.
    int handleHandlerError(size_t base_depth);

    int register_limit_;
    bool ensureRegisters(int needed) {
        if (MOBIUS_LIKELY(needed >= 0 && needed <= register_capacity_)) return true;
        if (needed < 0 || needed > register_limit_) {
            state_->setError(MOBIUS_ERROR_RUNTIME, "Register stack limit exceeded",
                             "Increase max_stack_size", 0, 0, nullptr);
            return false;
        }
        growRegisters(needed);
        return true;
    }
    void growRegisters(int needed);   // rebases open upvalues on reallocation

private:
    int callNative(Value func, int func_reg, int nargs, int nresults);   // by value: registers may move


    inline const Value& RK(const CallInfo& ci, uint8_t field) const {
        if (IS_CONSTANT(field))
            return ci.proto->constants[RK_AS_CONSTANT(field)];
        return registers_[ci.base + field];
    }

    inline Value& R(const CallInfo& ci, int idx) {
        return registers_[ci.base + idx];
    }
    inline const Value& R(const CallInfo& ci, int idx) const {
        return registers_[ci.base + idx];
    }
};

#endif // MOBIUS_VM_VM_H
