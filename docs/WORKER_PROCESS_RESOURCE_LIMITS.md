# Worker Process Resource Limits

Workers launched through `run_worker_request` receive native resource limits in addition to the existing wall-clock deadline, bounded standard input, bounded captured output, cancellation, and child-process-tree cleanup. A caller may provide explicit `ProcessResourceLimits`; accepted values have hard ceilings enforced by the process layer.

The default worker policy caps memory at 2 GiB, CPU time at the request's wall timeout rounded up to whole seconds (at most ten minutes), each output file at 1 GiB, and open file descriptors at 256. The platform layer applies limits before executing the worker. Failure to install a supported requested limit prevents the worker executable from starting.

## Platform coverage

- Linux and other POSIX builds use `RLIMIT_AS` for virtual address space when available, falling back to `RLIMIT_DATA` where address-space limits are unavailable. The fallback bounds the data segment and heap, but does not cover all mappings. `RLIMIT_CPU`, `RLIMIT_FSIZE`, and `RLIMIT_NOFILE` bound CPU time, the maximum size of an individual file, and open descriptors. Existing lower hard limits are preserved.
- Windows places the worker and its descendants in a Job Object with per-process and aggregate committed-memory limits, per-process and aggregate user CPU-time limits, and kill-on-close behavior. The worker starts with an explicit standard-handle allowlist. Windows Job Objects do not provide per-process file-size or open-handle-count limits, so those two POSIX limits are not enforced there.
- The parent continues to enforce wall time and captured stdout/stderr bounds on both platforms and terminates/reaps the child process tree on cancellation, timeout, or communication failure.

These process controls reduce resource exposure for supported worker launches. They do not provide a complete operating-system sandbox: workers retain the launching user's filesystem and network permissions, and platform-specific limits have different coverage. Ordinary `run_process` calls do not receive worker resource defaults unless the caller explicitly supplies `ProcessRunOptions::resource_limits`.
