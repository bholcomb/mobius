/*
 * Mobius Scripting Language — Public Embedding API
 *
 * This is the only header needed to embed the Mobius interpreter in a C or
 * C++ application.  MobiusState is an opaque handle; all interaction goes
 * through the functions declared here.
 *
 * For writing native functions or plugins, also include <mobius/mobius_plugin.h>.
 */
#ifndef MOBIUS_H
#define MOBIUS_H

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

/* ====================================================================== */
/*  Shared-library export macro                                            */
/* ====================================================================== */

#ifndef MOBIUS_API
#  if defined(_WIN32) || defined(__CYGWIN__)
#    ifdef MOBIUS_BUILDING
#      define MOBIUS_API __declspec(dllexport)
#    else
#      define MOBIUS_API __declspec(dllimport)
#    endif
#  elif __GNUC__ >= 4
#    define MOBIUS_API __attribute__((visibility("default")))
#  else
#    define MOBIUS_API
#  endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ====================================================================== */
/*  Version                                                                */
/* ====================================================================== */

#define MOBIUS_VERSION_MAJOR  0
#define MOBIUS_VERSION_MINOR  3
#define MOBIUS_VERSION_PATCH  1
#define MOBIUS_VERSION_STRING "0.3.1"

/* ====================================================================== */
/*  Opaque state handle                                                    */
/* ====================================================================== */

typedef struct MobiusState MobiusState;

/* ====================================================================== */
/*  Error codes                                                            */
/* ====================================================================== */

#define MOBIUS_OK               0
#define MOBIUS_ERROR_SYNTAX     1
#define MOBIUS_ERROR_RUNTIME    2
#define MOBIUS_ERROR_TYPE       3
#define MOBIUS_ERROR_ARGUMENT   4
#define MOBIUS_ERROR_MEMORY     5
#define MOBIUS_ERROR_FILE       6
#define MOBIUS_ERROR_PLUGIN     7

/* ====================================================================== */
/*  Configuration                                                          */
/* ====================================================================== */

typedef enum {
    MOBIUS_OVERRIDE_ERROR,   /* Error on function name conflict (default) */
    MOBIUS_OVERRIDE_WARN,    /* Warn but allow */
    MOBIUS_OVERRIDE_QUIET    /* Silent override */
} MobiusOverrideBehavior;

typedef struct {
    size_t initial_stack_size;       /* Starting register slots per VM. Zero uses the default. */
    size_t max_stack_size;           /* Register slots per VM, including call scratch space.
                                       0 = no configured limit. Independent of max_call_depth. */
    size_t max_call_depth;
    bool   strict_mode;
    bool   warn_on_conversion;
    bool   debug_mode;
    MobiusOverrideBehavior override_behavior;

    /* -- Fiber configuration -- */

    size_t fiber_stack_size;         /* Per-fiber stack size in bytes for pooled
                                       worker fibers (spawned work).
                                       Default: 524288 (512 KiB).  Deep native
                                       calls (e.g. Vulkan drivers) can overflow a
                                       smaller per-fiber stack. */

    size_t main_fiber_stack_size;    /* Stack size in bytes for the top-level
                                       (main) script fiber, which hosts the whole
                                       script and any deep native calls it makes.
                                       Larger than fiber_stack_size so it behaves
                                       like a normal thread stack.
                                       Default: 8388608 (8 MiB). 0 = use
                                       fiber_stack_size. */

    size_t initial_fiber_pool_size;  /* Fibers pre-allocated on first spawn.
                                       Default: 16. Pool doubles on exhaustion. */

    size_t max_fiber_pool_size;      /* Hard cap on total fibers in the pool.
                                       Default: 256. */

    int    max_worker_threads;       /* Additional OS worker threads for this state.
                                       Default: hardware_concurrency() / 2 - 1,
                                       floor 1.
                                       Set to 0 for single-threaded cooperative mode.
                                       The calling thread always participates as a
                                       worker, so total workers = this value + 1. */

    /* -- Memory footprint tuning -- */

    size_t string_pool_buckets;      /* Initial hash buckets in the string intern
                                       pool. Rounded up to a power of two; the
                                       pool grows as needed. Default: 65536
                                       (sized for speed). Memory-tight embeddings
                                       can start much smaller, e.g. 1024. */

    size_t global_slot_capacity;     /* Preallocated global-variable slots.
                                       Default: 16384. This is currently a hard
                                       cap as well as a preallocation, so set it
                                       to the most globals (including stdlib
                                       registrations) the state may ever hold. */
} MobiusConfig;

/**
 * Return a MobiusConfig populated with sensible defaults.
 */
MOBIUS_API MobiusConfig mobius_default_config(void);

/**
 * The same defaults, written to *out: for bindings that can't receive a
 * struct returned by value (P/Invoke and other FFIs).
 */
MOBIUS_API void mobius_default_config_into(MobiusConfig* out);

/* ====================================================================== */
/*  Runtime Metrics                                                        */
/* ====================================================================== */

typedef struct {
    /* VM execution high-water marks */
    size_t   peak_call_depth;
    size_t   peak_registers;
    size_t   peak_upvalues;
    size_t   peak_try_depth;

    /* State-level high-water marks */
    size_t   peak_globals;
    size_t   peak_interned_strings;

    /* Fiber/threading high-water marks (zeroed until fibers land) */
    size_t   peak_fibers;
    size_t   peak_worker_threads;
    size_t   total_fibers_spawned;
    size_t   total_jobs_executed;
    size_t   peak_fiber_stack_bytes;
    size_t   avg_fiber_stack_bytes;

    /* Timing */
    uint64_t total_execution_time_ns;
} MobiusMetrics;

/**
 * Copy the current metrics snapshot into *out.
 */
MOBIUS_API void mobius_get_metrics(MobiusState* state, MobiusMetrics* out);

/**
 * Reset all metrics counters and high-water marks to zero.
 */
MOBIUS_API void mobius_reset_metrics(MobiusState* state);

/* ====================================================================== */
/*  Error handling                                                         */
/* ====================================================================== */

/**
 * Error information passed to the error handler callback.
 * The struct and all its string pointers are only valid for the duration
 * of the callback invocation — do not store them.  Copy if needed.
 */
typedef struct {
    int         code;
    const char* message;
    const char* suggestion;    /* may be NULL */
    const char* filename;      /* may be NULL */
    int         line;
    int         column;
    const char* function_name; /* may be NULL */
    const char* traceback;     /* may be NULL: the script calls that led to
                                  the error, innermost first, one per line
                                  ("called from <file>:<line> in <function>"),
                                  such as the call of a function that threw,
                                  or the statement that ran a metamethod. NULL
                                  when the error is in the outermost call. */
} MobiusError;

/**
 * Error handler callback signature.
 * @param state     The interpreter that raised the error.
 * @param error     Error details (valid only for the duration of the call).
 * @param userdata  The opaque pointer supplied to mobius_set_error_handler().
 */
typedef void (*MobiusErrorHandler)(MobiusState* state, const MobiusError* error,
                                   void* userdata);

/**
 * Set the error handler for this interpreter instance.
 *
 * A default handler that prints errors to stderr is installed automatically
 * by mobius_new_state().  Pass NULL to restore the default handler.
 *
 * The handler is not called for errors raised while a script `try` block
 * is active: those unwind to the script's `catch`.
 *
 * @param handler   New error handler, or NULL to restore the default.
 * @param userdata  Opaque pointer forwarded to the handler (may be NULL).
 * @return The previous handler, or NULL if it was the default.
 */
MOBIUS_API MobiusErrorHandler mobius_set_error_handler(MobiusState* state,
                                                      MobiusErrorHandler handler,
                                                      void* userdata);

/**
 * Clear the last error stored in the interpreter.
 */
MOBIUS_API void mobius_clear_error(MobiusState* state);

/* ====================================================================== */
/*  Output and exit                                                        */
/* ====================================================================== */

#define MOBIUS_STDOUT 1
#define MOBIUS_STDERR 2

/**
 * Receives text the interpreter writes: print() output on MOBIUS_STDOUT
 * (one call per print, including its newline), and on MOBIUS_STDERR
 * errors from the default error handler and warnings. `data` is valid
 * only during the call and is not NUL-terminated. May be called from any
 * worker thread running the state's fibers, concurrently.
 */
typedef void (*MobiusOutputHandler)(MobiusState* state, int stream,
                                    const char* data, size_t length,
                                    void* userdata);

/**
 * Route this state's output to `handler`; NULL restores the default
 * (the process's stdout and stderr).
 */
MOBIUS_API void mobius_set_output_handler(MobiusState* state,
                                          MobiusOutputHandler handler,
                                          void* userdata);

/**
 * Called when a script calls exit(code). The handler decides what that
 * means (the mobius command-line tool ends the process). When it returns,
 * the script continues after the exit() call. Without a handler, exit()
 * does nothing but write a warning to MOBIUS_STDERR.
 */
typedef void (*MobiusExitHandler)(MobiusState* state, int code, void* userdata);

MOBIUS_API void mobius_set_exit_handler(MobiusState* state,
                                        MobiusExitHandler handler,
                                        void* userdata);

/* ====================================================================== */
/*  Files                                                                  */
/* ====================================================================== */

/** Passed to a file-system callback to hand back data or an error. */
typedef struct MobiusFileRequest MobiusFileRequest;

/**
 * Host implementation of the files scripts can reach: readfile,
 * readlines, writefile, appendfile, file_exists, load(), and import of
 * .mob modules all go through it when it is set (a game can serve scripts
 * from its own archives). Paths are passed exactly as scripts wrote them.
 * Any member may be NULL: that operation is then not available.
 * Callbacks may run on any worker thread, concurrently.
 */
typedef struct {
    /* Read a whole file: call mobius_file_set_data(request, ...) and
       return MOBIUS_OK, or mobius_file_set_error(request, ...) and return
       any other value. */
    int (*read)(MobiusState* state, const char* path,
                MobiusFileRequest* request, void* userdata);
    /* Write (append = 0) or append (append = 1) `length` bytes. Return
       MOBIUS_OK, or an error as for read. */
    int (*write)(MobiusState* state, const char* path,
                 const char* data, size_t length, int append,
                 MobiusFileRequest* request, void* userdata);
    /* 1 if the file exists, 0 if not. */
    int (*exists)(MobiusState* state, const char* path, void* userdata);
} MobiusFileSystem;

/**
 * Use `fs` (copied) for this state's file access; NULL restores the
 * default (the real file system, unless the state is sandboxed).
 */
MOBIUS_API void mobius_set_file_system(MobiusState* state,
                                       const MobiusFileSystem* fs,
                                       void* userdata);

/** From a read callback: the file's contents (copied). */
MOBIUS_API void mobius_file_set_data(MobiusFileRequest* request,
                                     const char* data, size_t length);

/** From a read or write callback: why it failed (copied). */
MOBIUS_API void mobius_file_set_error(MobiusFileRequest* request,
                                      const char* message);

/* ====================================================================== */
/*  Sandbox                                                                */
/* ====================================================================== */

#define MOBIUS_CAP_OUTPUT 0x1u   /* print and error text to stdout/stderr */
#define MOBIUS_CAP_FILES  0x2u   /* the real file system (files, load, import) */

/**
 * Sandbox the state, before running untrusted scripts. Native plugins are
 * never loaded, and built-in modules (such as math) only once the host
 * allows each one (mobius_allow_module). Everything a script could use to
 * reach outside goes to the host's handlers (mobius_set_output_handler,
 * mobius_set_exit_handler, mobius_set_file_system); where the host set
 * none, the built-in behavior is used only if `allow` includes its
 * MOBIUS_CAP_ flag. Otherwise:
 *   - file functions, load() and imports of .mob files raise a catchable
 *     "not available" error (modules the host registered, and fiber, can
 *     still be imported);
 *   - print output and error text are discarded;
 *   - exit() only warns (as without a sandbox).
 * Calling it again changes `allow`; the allowed modules stay allowed.
 */
MOBIUS_API void mobius_sandbox(MobiusState* state, unsigned int allow);

/**
 * Let scripts in a sandboxed state import the built-in module `name`
 * (e.g. "math"). Built-in modules are compiled into the core: they have
 * no dependencies and reach nothing outside the script. Without a sandbox
 * every one can be imported; in a sandbox, none until allowed here. It
 * may be called before or after mobius_sandbox, and lasts for the state.
 * fiber is always importable.
 * @return MOBIUS_OK, or MOBIUS_ERROR_ARGUMENT if `name` is not a built-in
 *         module (a plugin's name included: plugins never load in a
 *         sandbox).
 */
MOBIUS_API int mobius_allow_module(MobiusState* state, const char* name);

/* ====================================================================== */
/*  Count hook: instruction budgets                                        */
/* ====================================================================== */

/**
 * Called when a script has executed more than `count` instructions
 * without waiting, at the next jump, call or return (see
 * mobius_set_count_hook). Return NULL to let it go on (it is called again
 * after another `count`), or a message to stop it: the script then fails
 * with the runtime error "instruction limit: <message>" at the instruction
 * it reached. The message is copied as soon as the hook returns.
 *
 * The error unwinds the whole script to the host: try/catch in the script
 * can't catch it. (A spawned fiber stopped this way fails its future,
 * which its awaiter can catch, as any fiber failure.)
 *
 * The hook is host code: it may run on any worker thread, concurrently
 * for different fibers, and must not run scripts.
 */
typedef const char* (*MobiusCountHook)(MobiusState* state, void* userdata);

/**
 * Stop runaway scripts and enforce instruction budgets: call `hook` after
 * every `count` instructions a script executes without waiting. `hook`
 * NULL or `count` 0 removes it.
 *
 * What is counted: every bytecode instruction the interpreter executes
 * (`mobius --debug` lists a script's), by the code words it takes: most
 * take one; a fused instruction (the compiler fuses some common pairs,
 * such as a global's lookup and its call) takes one per instruction it
 * fuses, and arithmetic with a 64-bit constant takes three. A call of a
 * native or host function is the one call instruction that invoked it,
 * however long the function runs; a script function it calls back counts
 * its own instructions.
 *
 * When it is counted: not instruction by instruction, but where control
 * flow changes -- at each jump taken (including a test that skips an
 * instruction and the integer for loop), call of a script function,
 * return and caught error -- which adds the instructions run since the
 * last such point and calls the hook if the count is exceeded. So the
 * hook may come a few instructions late: by at most one straight-line run
 * of instructions (no loop runs without a jump), and an instruction that
 * finishes a call from the host is not checked at all.
 *
 * Each fiber counts for itself, and its count starts again at zero:
 *   - when the host starts a script: mobius_exec_string and friends, and
 *     mobius_call_ref outside any running script;
 *   - when a spawned fiber starts;
 *   - each time a fiber waits (yield, await, fiber.sleep, channels, I/O;
 *     not waiting for an atomic block's lock).
 * A script called back from a host function (mobius_call_ref or
 * mobius_pcall inside it) counts on the calling fiber, without starting
 * again. So with a hook that always stops the script, a call from the
 * host runs at most `count` instructions and a straight-line run more,
 * and a fiber as much between two waits.
 *
 * The setting applies to scripts the host starts afterwards. A spawned
 * fiber takes its parent's setting (hook, count, userdata) when it is
 * spawned, so scripts can't escape it by spawning.
 */
MOBIUS_API void mobius_set_count_hook(MobiusState* state, MobiusCountHook hook,
                                      uint32_t count, void* userdata);

/* ====================================================================== */
/*  Lifecycle                                                              */
/* ====================================================================== */

/**
 * Create a new interpreter instance.
 * @param config  Configuration, or NULL for defaults.
 * @return  Opaque state handle, or NULL on failure.
 */
MOBIUS_API MobiusState* mobius_new_state(MobiusConfig* config);

/**
 * Initialise the standard library (print, math, string, etc.).
 * Call once after mobius_new_state().
 * @return MOBIUS_OK on success.
 */
MOBIUS_API int mobius_init_stdlib(MobiusState* state);

/**
 * Destroy the interpreter and free all resources.
 */
MOBIUS_API void mobius_free_state(MobiusState* state);

/* ====================================================================== */
/*  Execution                                                              */
/* ====================================================================== */

/**
 * Execute a string of Mobius source code.
 * @return MOBIUS_OK on success, or an error code.
 */
MOBIUS_API int mobius_exec_string(MobiusState* state, const char* code);

/**
 * Execute a Mobius source file.
 * @return MOBIUS_OK on success, or an error code.
 */
MOBIUS_API int mobius_exec_file(MobiusState* state, const char* filename);

/**
 * Execute source code under a name (e.g. its file path in the game's
 * archive), which errors and stack traces report instead of "<string>".
 */
MOBIUS_API int mobius_exec_string_named(MobiusState* state, const char* code,
                                        const char* name);

/* ====================================================================== */
/*  Module / plugin management                                             */
/* ====================================================================== */

/**
 * Add a directory to the plugin/module search path for this state.
 * Modules are loaded lazily on first import.
 */
MOBIUS_API void mobius_add_plugin_directory(MobiusState* state, const char* path);

/**
 * Clear all configured plugin/module search directories for this state.
 */
MOBIUS_API void mobius_clear_plugin_directories(MobiusState* state);

/* ====================================================================== */
/*  REPL                                                                   */
/* ====================================================================== */

/**
 * Start the interactive read-eval-print loop.
 * Blocks until the user exits.
 */
MOBIUS_API void mobius_start_repl(MobiusState* state);

/* Cooperative tasks. Enable checkpoint metadata before compiling code
 * whose suspended tasks will be saved. No effect on normal yield.
 * Load the same globals first. Pass NULL,0 to start, or trusted checkpoint
 * bytes to restore. revision identifies the exact source and environment.
 * Free each task before its state. See docs/embedding/tasks.md. */
typedef struct MobiusTask MobiusTask;
typedef struct MobiusCheckpoint MobiusCheckpoint;
MOBIUS_API void mobius_enable_checkpoints(MobiusState* state);
MOBIUS_API int mobius_task_new(MobiusState* state, const char* entry, const char* revision,
                              const unsigned char* data, size_t size, MobiusTask** out);
typedef enum { MOBIUS_TASK_YIELDED, MOBIUS_TASK_COMPLETED } MobiusTaskStep;
MOBIUS_API int mobius_task_resume(MobiusTask* task, MobiusTaskStep* step);
/* Inspect a suspended task without creating a checkpoint. Frame zero
 * yielded. A missing frame returns NULL. Borrowed strings last until the
 * next inspection, resume or disposal. Locals require checkpoint metadata. */
MOBIUS_API const char* mobius_task_frame(const MobiusTask* task, size_t index, int* line);
MOBIUS_API const char* mobius_task_locals(MobiusTask* task);
MOBIUS_API int mobius_task_save(MobiusTask* task, MobiusCheckpoint** out);
MOBIUS_API void mobius_task_free(MobiusTask* task);
MOBIUS_API const unsigned char* mobius_checkpoint_data(const MobiusCheckpoint* cp, size_t* size);
/* Frame zero is the yielding function, followed by its callers. NULL at end.
 * Returned pointers are borrowed until mobius_checkpoint_free. */
MOBIUS_API const char* mobius_checkpoint_frame(const MobiusCheckpoint* cp, size_t index, int* line);
MOBIUS_API const char* mobius_checkpoint_locals(const MobiusCheckpoint* cp);
MOBIUS_API void mobius_checkpoint_free(MobiusCheckpoint* cp);

#ifdef __cplusplus
}
#endif

#endif /* MOBIUS_H */
