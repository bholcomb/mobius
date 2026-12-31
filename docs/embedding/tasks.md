# Host-driven tasks

A task runs on the thread that calls it. It has its own script stack and shares
globals with its interpreter. No worker or wall clock schedules the next step.
Use this for a simulation, interactive tutorial or workflow that the host drives.
The normal scheduler still handles ordinary scripts and spawned fibers.

```csharp
using var vm = new MobiusState(workerThreads: 0);
vm.EnableCheckpoints();
vm.Execute("""
    func work() {
        var count = 0
        while (count < 3) {
            count = count + 1
            yield
        }
    }
    """, "example.mob");
using var task = vm.CreateTask("work", "example-v1");
if (task.Resume() == TaskStep.Yielded) {
    TaskCheckpoint saved = task.Save();
    Console.WriteLine(saved.Locals);
    using var copy = vm.CreateTask("work", "example-v1", saved.Data);
    copy.Resume();
}
```

## Execution

* Create a task from a global named zero-argument script function without
  captures. Its body runs only on Resume. A yield in a helper suspends its
  whole chain of script callers. The next Resume continues after the yield.
* Each Resume starts a new instruction budget under the state's count hook.
  Return ends execution with Completed. Send results through host functions.
  A script error ends execution and raises MobiusException in C#.
* Serialize host calls on the owning thread. Never resume from a callback.
  A yield cannot cross native callbacks or atomic regions. Scheduler operations
  spawn and await are unavailable. A blocking native function will block the host.
* Dispose tasks before the interpreter. Disposal drops frames without executing
  script cleanup. The C# state also disposes any remaining tasks. The host owns
  cancellation of external operations and resources.

## Inspection

While suspended, `task.Line(depth)` reads a source line without allocating a
frame. `task.Frame(depth)` also returns the function name. Frame zero is the
innermost call. A missing frame returns zero or null respectively.
`task.Locals()` uses the compiler metadata enabled by `EnableCheckpoints`
to display a short summary. Non-scalar values display their type.
Inspection works independently of Save. In C use `mobius_task_frame` and
`mobius_task_locals`, copying borrowed strings before the next inspection,
resume or disposal.

## Persistence

Saving is optional. Enable checkpoint metadata before compiling any scripts
you will save. Save only at a yield. A failed save leaves live execution
intact. Frame zero is the innermost call. Locals is a diagnostic string,
which may contain duplicate names or shortened strings.

Load the same program, host bindings and configuration before restoring.
Use a revision that changes with the source, its dependencies, the host API
and the interpreter release. The checkpoint includes that revision, entry,
a format identifier, code layout checks, return locations and scalar registers.
The host must also restore all relevant globals, external operations and their
effects. Initializing a fresh VM runs top-level statements again. Keep
initialization free of external effects. A restored task never replays steps
before the checkpoint. Restoring the same checkpoint twice forks execution.

Checkpoints support named global script frames and live nil, bool, signed or
unsigned integer, float, character and string registers. Keep tables, arrays,
closures, handles and pending work in host storage and refer to them by ID.
Open try blocks and captured variables cannot be saved. Limits are 256 frames
and 1 MiB. Treat checkpoint bytes as private, trusted data for the same build.
A checksum detects accidental changes. Never take checkpoint bytes from
untrusted scripts, clients or files. There is no cross-version migration.

## C API

Enable metadata with `mobius_enable_checkpoints`. Pass NULL and zero to
`mobius_task_new` for a new task, or a saved byte span to restore. Check
each return code for MOBIUS_OK before reading its output. Use
`mobius_task_resume` to get MOBIUS_TASK_YIELDED or MOBIUS_TASK_COMPLETED.
`mobius_task_save` returns a separate immutable MobiusCheckpoint. Copy
`mobius_checkpoint_data` before `mobius_checkpoint_free`. Frame names
and local text are also borrowed from the checkpoint. Checkpoints can
outlive their interpreter. Release the task with `mobius_task_free`.
