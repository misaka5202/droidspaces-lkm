## v0.2.3 - 2026-12-26

### 修复

- **setgroups 仿真**：安装组前检查 `USERNS_SETGROUPS_ALLOWED`；`groups_alloc()`
  返回 `ERR_PTR(-EINVAL)` 而非 NULL，改用 `IS_ERR_OR_NULL` 判定；通过
  `__nocfi` 包装调用 `put_group_info()` 而非 `groups_free()` 以平衡引用。
  修复无 `CONFIG_USER_NS` 内核上 `proc_pid_status` 的内核 panic。
- **fget_raw**：procfs id-map 路径和 idmap-mount 路径在内核不导出 `fget_raw`
  时 fallback 到 `file_lock` 保护下的 fdtable 直接查找，模块可正常加载，
  `bwrap` 和 idmapped mount 在厂商内核上可用（issue #15, #17）。

### 变更

- VM 测试 `procns` 增加 dirfd 相对的 id-map 打开用例
  （`openat(dirfd, "uid_map" / "gid_map")`）。

---

## 0.2.3 - 2026-12-26

### Fixed

- setgroups emulation: check `USERNS_SETGROUPS_ALLOWED` before installing
  groups; use `IS_ERR_OR_NULL` for `groups_alloc()` (which returns
  `ERR_PTR(-EINVAL)` for size 0, not NULL); call `put_group_info()` via a
  `__nocfi` wrapper instead of `groups_free()` to balance the reference
  taken by `set_current_groups()`. Fixes the kernel panic in
  `proc_pid_status` on kernels without `CONFIG_USER_NS`.
- fget_raw: both the procfs id-map path and the idmap-mount path now fall
  back to a direct fdtable lookup (under `file_lock`) when the kernel does
  not export `fget_raw`, so the module loads and `bwrap`/idmapped mounts
  work on vendor kernels (issue #15, #17).

### Changed

- VM test `procns` covers dirfd-relative id-map opens
  (`openat(dirfd, "uid_map" | "gid_map")`).
