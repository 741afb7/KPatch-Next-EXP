# Syscall Hook

KPatch provides dedicated APIs for hooking Linux system calls. These are built
on the inline hook framework and handle kernels with and without syscall
wrappers.

## Overview

Two direct strategies are available:

| Strategy | API prefix | Description |
|----------|-----------|-------------|
| Inline hook | `inline_hook_syscalln` | Patches the syscall handler function's code directly |
| Function pointer hook | `fp_hook_syscalln` | Replaces the function pointer in the syscall table |

Both strategies support multiple hooks on the same syscall through a chain.

## Accessing Syscall Arguments

Some kernels wrap syscalls with a `pt_regs` parameter. Always use the helpers
below instead of reading `fargs->argN` directly:

```c
#include <syscall.h>

uint64_t value = syscall_argn(args, 0);
set_syscall_argn(args, 0, new_value);
```

## Inline Syscall Hook

```c
hook_err_t inline_hook_syscalln(int nr, int narg, void *before, void *after, void *udata);
void inline_unhook_syscalln(int nr, void *before, void *after);
hook_err_t inline_hook_compat_syscalln(int nr, int narg, void *before, void *after, void *udata);
void inline_unhook_compat_syscalln(int nr, void *before, void *after);
```

## Function Pointer Syscall Hook

```c
hook_err_t fp_hook_syscalln(int nr, int narg, void *before, void *after, void *udata);
void fp_unhook_syscalln(int nr, void *before, void *after);
hook_err_t fp_hook_compat_syscalln(int nr, int narg, void *before, void *after, void *udata);
void fp_unhook_compat_syscalln(int nr, void *before, void *after);
```

## Generic Hook and Dispatcher

```c
hook_err_t hook_syscalln(int nr, int narg, void *before, void *after, void *udata);
void unhook_syscalln(int nr, void *before, void *after);
hook_err_t hook_compat_syscalln(int nr, int narg, void *before, void *after, void *udata);
void unhook_compat_syscalln(int nr, void *before, void *after);
```

These APIs select the best per-syscall mechanism (`fp_hook_syscalln` or
`inline_hook_syscalln`) for the current kernel. They preserve full
`skip_origin` support and do not depend on a UID gate.

For hooks that should use the shared dispatcher, use the gated variants:

```c
hook_err_t hook_syscalln_gated(int nr, int narg, void *before, void *after, void *udata);
void unhook_syscalln_gated(int nr, void *before, void *after);
hook_err_t hook_compat_syscalln_gated(int nr, int narg, void *before, void *after, void *udata);
void unhook_compat_syscalln_gated(int nr, void *before, void *after);
```

The API names are retained for upstream compatibility. This project does not
include the upstream SU compatibility layer or its UID gate, so these APIs do
not perform UID filtering here.

After `syscall_dispatch_init()` has run, kernels with syscall wrappers route
these registrations through one shared dispatcher hook. The target search order is:

1. `invoke_syscall`, at syscall-handler granularity.
2. A compiler-generated suffixed `invoke_syscall` symbol.
3. `el0_svc_common`, at the common entry granularity.
4. A compiler-generated suffixed `el0_svc_common` symbol.
5. The existing per-syscall function-pointer or inline fallback.

With a dispatcher, registrations are kept in a bounded slot table. Native and
compat32 registrations are separate, the syscall tables are not modified, and
all dispatched syscalls use the same trampoline. If syscall wrappers are
unavailable, the target cannot be resolved, or installation fails, gated
registration falls back to the per-syscall mechanism.

`syscall_hook_global_enabled()` reports whether the shared dispatcher is active.
`syscall_hook_dispatch_can_skip()` reports whether it is hooked at
`invoke_syscall` granularity, where `skip_origin` is supported. KPatch initializes
the dispatcher after syscall discovery; KPMs normally only call registration APIs.

## Callback Signature

Callbacks use the same `hook_fargs*_t` types as inline hooks:

```c
void before_openat(hook_fargs4_t *args, void *udata)
{
    int dfd = (int)syscall_argn(args, 0);
    const char __user *filename = (typeof(filename))syscall_argn(args, 1);
    char buf[256];
    compat_strncpy_from_user(buf, filename, sizeof(buf));
    pr_info("openat: dfd=%d, path=%s\n", dfd, buf);
}

void after_openat(hook_fargs4_t *args, void *udata)
{
    pr_info("openat returned: %ld\n", (long)args->ret);
    args->ret = (uint64_t)-EPERM;
}
```

The after callback observes the return value through `args->ret`; changes to it
are written back to the syscall's return register.

## Skipping the Original Syscall

Set `args->skip_origin = 1` in a before callback and provide a return value:

```c
void before_openat(hook_fargs4_t *args, void *udata)
{
    args->skip_origin = 1;
    args->ret = (uint64_t)-EPERM;
}
```

`hook_syscalln()` and the direct per-syscall APIs support `skip_origin`.
`hook_syscalln_gated()` supports it only when
`syscall_hook_dispatch_can_skip()` is non-zero (the dispatcher is hooked at
`invoke_syscall` granularity). In that case only the real syscall handler is
skipped while `el0_svc_common` still performs syscall entry and exit processing.
At `el0_svc_common` granularity the dispatcher cannot honor `skip_origin`;
callers requiring it use the ordinary per-syscall API. If the dispatcher is
unavailable, the gated API falls back to per-syscall hooks, which retain their
normal `skip_origin` support. The magic supercall uses the shared dispatcher
only when it can skip safely; otherwise it uses the ordinary per-syscall API.

## Notes

- Use `syscall_argn()` and `set_syscall_argn()` rather than `args->argN` when
  accessing syscall parameters.
- Always call the matching unhook function from the KPM exit callback.
- The shared dispatcher has 64 registration slots and dispatches at most 16
  matching callbacks for one syscall; per-syscall hooks keep their own chain limits.
- Use `compat_strncpy_from_user` and `compat_copy_to_user` for userspace memory
  access inside hooks.