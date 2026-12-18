# Worker Process Resource Limits

Workers launched through `run_worker_request` receive native resource limits in addition to the existing wall-clock deadline, bounded standard input, bounded captured output, cancellation, and child-process-tree cleanup. A caller may provide explicit `ProcessResourceLimits`; accepted values have hard ceilings enforced by the process layer.

The default worker policy caps memory at 2 GiB, CPU time at the request's wall timeout rounded up to whole seconds (at most ten minutes), each output file at 1 GiB, and open file descriptors at 256. Ordinary `run_process` calls do not receive these defaults; only `run_worker_request` fills them in, and only when the caller supplied no explicit `ProcessResourceLimits`.

## Exactly what is enforced

### POSIX (Linux, macOS, BSD)

Applied by `setrlimit` in the forked child before `exec`:

- `RLIMIT_AS` for virtual address space when available, `RLIMIT_DATA` where address-space limits are unavailable (the fallback bounds the data segment and heap but not all mappings).
- `RLIMIT_CPU` for CPU seconds. The soft and hard limits are set to the same value.
- `RLIMIT_FSIZE` for the maximum size of an individual file the worker writes.
- `RLIMIT_NOFILE` for open descriptors.

Existing lower soft or hard limits are preserved; a limit is never raised. These are fail-closed: if a requested limit cannot be installed, the child exits with code 126 and the worker executable never runs.

Descriptor inheritance is controlled as well. Before `exec`, the child closes every descriptor above stdin/stdout/stderr: `close_range` on Linux where the kernel supports it, `F_CLOSEM` on platforms that provide it (macOS, BSD), otherwise a bounded loop up to `RLIMIT_NOFILE`. Only descriptors the worker protocol needs (the three standard streams, already duplicated into place) survive.

The worker runs in its own process group. On cancellation, timeout, communication failure, or worker exit, the group receives `SIGTERM` and then `SIGKILL`, and the child is reaped.

### Windows

The worker and all descendants are placed in a Job Object:

- Always: `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`, so the tree dies with the parent's job handle.
- For worker launches: `JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION`, per-process and per-job committed-memory limits, per-process and per-job user CPU-time limits, and an active-process limit of 64 processes in the job.
- For worker launches: Job UI restrictions blocking desktop switching, display settings, `ExitWindowsEx`, global atoms, USER handles owned outside the job, clipboard read/write, and system-parameter changes. A headless worker needs none of these, and they do not affect stdin/stdout/stderr pipes.

The worker starts suspended, is assigned to the job, receives the UI restrictions, and is then resumed. Its inherited handles are an explicit allowlist: the three standard streams only (`PROC_THREAD_ATTRIBUTE_HANDLE_LIST`).

Extended job limits and UI restrictions are best-effort. If Windows rejects the extended limit configuration, the worker still starts under a kill-on-close job without memory, CPU, or process-count caps. If the UI restrictions are rejected, they are simply not applied. The kill-on-close boundary itself is mandatory: a worker is not started if it cannot be established.

The Windows Job Object API has no per-process file-size limit and no open-handle-count limit, so `maximum_file_size_bytes` and `maximum_open_files` are validated but not enforced there.

### Both platforms

The parent enforces wall time and captured stdout/stderr bounds, and terminates/reaps the child process tree on cancellation, timeout, or communication failure.

## What this is not

These controls reduce resource exposure; they are not an operating-system sandbox.

- The worker runs with the launching user's token and permissions. It can read and write anything that user can, and it has the same network access.
- No filesystem, network, or syscall filtering is applied (no AppContainer or low integrity token on Windows; no namespaces, `seccomp`, or `pledge` on POSIX).
- Limits differ per platform: file-size and descriptor-count caps exist only on POSIX; the active-process cap and UI restrictions exist only on Windows.
- Windows memory limits cap committed memory, not every kind of address-space reservation; POSIX `RLIMIT_AS` caps address space, and the `RLIMIT_DATA` fallback covers less.
- Whether each limit is actually enforced by a given OS build is not verified by the test suite beyond checking that the limits are visible in the child. No sandbox claim should be made without separate verification.
