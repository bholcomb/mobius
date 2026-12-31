using System;
using System.Collections.Generic;

namespace Mobius;

public enum TaskStep { Yielded, Completed }

public sealed record TaskFrame(string Function, int Line);
public sealed record TaskCheckpoint(byte[] Data, IReadOnlyList<TaskFrame> Frames, string Locals);

public sealed unsafe partial class MobiusState
{
    private readonly List<ScriptTask> _tasks = new();
    private bool _resuming;

    /// <summary>Before loading source, retain register names at suspension points.</summary>
    public void EnableCheckpoints() => Native.mobius_enable_checkpoints(S);

    /// <summary>Start a host-driven task, or restore trusted bytes from the same revision.</summary>
    public ScriptTask CreateTask(string entry, string revision, byte[]? checkpoint = null)
    {
        ArgumentException.ThrowIfNullOrEmpty(entry);
        ArgumentException.ThrowIfNullOrEmpty(revision);
        if (entry.Contains('\0') || revision.Contains('\0') || checkpoint is { Length: 0 })
            throw new ArgumentException("Invalid task identity or empty checkpoint.");
        fixed (byte* bytes = checkpoint)
        {
            Check(Native.mobius_task_new(S, entry, revision, bytes, (nuint)(checkpoint?.Length ?? 0), out var task));
            var result = new ScriptTask(this, task);
            _tasks.Add(result);
            return result;
        }
    }

    public sealed class ScriptTask : IDisposable
    {
        private readonly MobiusState _state;
        private IntPtr _task;
        internal ScriptTask(MobiusState state, IntPtr task) => (_state, _task) = (state, task);

        /// <summary>Run until yield or return. Errors end the task.</summary>
        public TaskStep Resume()
        {
            ObjectDisposedException.ThrowIf(_task == IntPtr.Zero, this);
            if (_state._resuming) throw new InvalidOperationException("A task is already running.");
            _state._resuming = true;
            try
            {
                _state.Check(Native.mobius_task_resume(_task, out TaskStep step));
                return step;
            }
            finally { _state._resuming = false; }
        }

        /// <summary>Current location, or zero if unavailable. No frame allocation.</summary>
        public int Line(nuint depth = 0)
        {
            ObjectDisposedException.ThrowIf(_task == IntPtr.Zero, this);
            return Native.mobius_task_frame(_task, depth, out int line) == null ? 0 : line;
        }

        /// <summary>Inspect a suspended call, innermost first.</summary>
        public TaskFrame? Frame(nuint depth = 0)
        {
            ObjectDisposedException.ThrowIf(_task == IntPtr.Zero, this);
            var name = Native.Utf8(Native.mobius_task_frame(_task, depth, out int line));
            return name == null ? null : new TaskFrame(name, line);
        }

        /// <summary>Display local values without serializing or invoking user code.</summary>
        public string Locals()
        {
            ObjectDisposedException.ThrowIf(_task == IntPtr.Zero, this);
            return Native.Utf8(Native.mobius_task_locals(_task)) ?? "";
        }

        /// <summary>Copy a suspended task. The returned data survives interpreter disposal.</summary>
        public TaskCheckpoint Save()
        {
            ObjectDisposedException.ThrowIf(_task == IntPtr.Zero, this);
            _state.Check(Native.mobius_task_save(_task, out var cp));
            try
            {
                var bytes = Native.mobius_checkpoint_data(cp, out nuint size);
                var frames = new List<TaskFrame>();
                for (nuint i = 0; ; i++)
                {
                    var name = Native.Utf8(Native.mobius_checkpoint_frame(cp, i, out int line));
                    if (name == null) break;
                    frames.Add(new(name, line));
                }
                return new(new ReadOnlySpan<byte>(bytes, checked((int)size)).ToArray(), frames,
                           Native.Utf8(Native.mobius_checkpoint_locals(cp)) ?? "");
            }
            finally { Native.mobius_checkpoint_free(cp); }
        }

        public void Dispose()
        {
            if (_task == IntPtr.Zero) return;
            if (_state._resuming) throw new InvalidOperationException("A task is running.");
            Native.mobius_task_free(_task);
            _task = IntPtr.Zero;
            _state._tasks.Remove(this);
        }
    }
}
