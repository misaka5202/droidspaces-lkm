# Inline-hook exceptions

The v3 default mechanism is the kprobe jump: a `pre_handler` rewrites `regs->pc`
to a replacement function, which then runs in the original context (it may
sleep, take `GFP_KERNEL`, and so on). `hk_redir_install()`
(`src/hk/hk_redir.c:234`) picks the mechanism from `enum hk_redir_how`:
`HK_REDIR_TEXT` goes to the inline entry writer (`hk_inline_hook`,
`src/hk/hk_redir.c:259`), every other route arms a kretprobe when a pin is
requested (`src/hk/hk_redir.c:213`) and a kprobe on the entry
(`src/hk/hk_redir.c:223`).

This file lists every hook that does **not** follow that default, and why.

## Inline hooks

| Target | Site | Why inline |
|---|---|---|
| `device_add` | `src/devtmpfs_lkm/devtmpfs.c:859` | The replacement takes over the whole function: it decides whether the device node is created at all (`devtmpfs` is the only source of `/dev` nodes in the container). A `pre_handler` would have to rewrite the return value and skip the body for every call, and the call site is hot (every device in the system). Inline is installed only when `devtmpfs_lkm` is enabled. |
| `device_del` | `src/devtmpfs_lkm/devtmpfs.c:868` | Same as `device_add`: the replacement owns the whole teardown path so the node accounting stays symmetric. |
| `cgroup_can_fork` | `src/cgrouplimits/pids_mod.c:1009` | Hot path (every fork), and the hook must be able to *return* its own verdict: the inline replacement's return value becomes the function's return value, which is how the pids limit refuses a fork. |
| `cgroup_post_fork` | `src/cgrouplimits/pids_mod.c:1034` | Hot path (every fork); the replacement runs the original and updates the per-cgroup accounting. |
| `cgroup_exit` | `src/cgrouplimits/pids_mod.c:1059` | Hot path (every task exit); same reason as `cgroup_post_fork`. |

The cgroup hooks are tried inline first and fall back to kprobe when the entry
writer cannot patch the function (`ctl_route` in `src/cgrouplimits/pids_mod.c`:
`0` = auto, `1` = inline only, `2` = kprobe only). The fallback exists because
inline hooking needs writable text and an exact entry sequence, which some
vendor kernels refuse.

## kprobe hooks

| Target | Site | Why kprobe |
|---|---|---|
| `setup_rt_frame` | `src/hk/hk_sighook.c:183` | Best-effort observation hook: the `pre_handler` adjusts the signal frame and does not need to replace the body. The symbol is resolved at install time and the hook disables itself when the KMI does not expose it - a failed kprobe registration costs nothing else. |
| `ksys_unshare` | `src/kprobe_probe/main.c:131` | PoC only (`kprobe_probe.ko`): proves that a redirected replacement can sleep (`msleep(poc_sleep_ms)`), gated by `KPROBE-POC redirects=1` in QEMU. |

## Known limitation

The inline route has no exit point, so a per-CPU `in_hook` recursion guard
cannot be cleared reliably there; a correct guard needs a trampoline. The
kprobe route gets the return path for free through the kretprobe that a pinned
redirect arms. This is tracked in `droidspaces-lkm-v3-todo.md` (P2).
