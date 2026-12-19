# Module × KMI coverage

**English** | [简体中文](KMI-COVERAGE.zh-CN.md)

**4 modules × 7 KMIs = 28/28, all present.**

| Module | 12-5.10 | 13-5.10 | 13-5.15 | 14-5.15 | 14-6.1 | 15-6.6 | 16-6.12 |
|------|:---:|:---:|:---:|:---:|:---:|:---:|:---:|
| `lkm4ctr` | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| `droidspaces_core` (`devtmpfs`, `ip6nat`, `macvlan`, `pids`, `cpu`, `uart_guard`) | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| `vkms` | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| `mali_nsfix` | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |

Download the combined `droidspaces-lkm-arm64-<version>.zip` (picks the right build at boot
from the kernel release). `vkms` ships separately as `droidspaces-lkm-vkms-arm64-<version>.zip`.

> **Do not trust the CI job status alone.** Since v0.1.20 the build fails the job
> when any required module is missing, but before that a partial build could
> still show green. The authoritative check is the artifact list — see
> [How to verify coverage](#how-to-verify-coverage).

## How each module is built

Every KMI is compiled against **its own kernel tree** (the DDK image's
`/opt/ddk/src/<kmi>`), never a copy shared across versions:

| Module | Source |
|--------|--------|
| `vkms` | `drivers/gpu/drm/vkms/` + the `DRIVER_RENDER` patch + CRC/DEBUG_FS stubbing |
| `lkm4ctr` | upstream repo (carries its own version adaptation) |
| `droidspaces_core` | `src/core/` + `src/cgrouplimits/` (pids + cpu + uart_guard) + `src/devtmpfs_lkm/` + `src/net_ip6nat/` (three signature branches: 5.10 / 5.15 / 6.1+) + `drivers/net/macvlan.c` (copied from the kernel tree, rewritten by `scripts/patch_macvlan.py`) + `src/hk/` |
| `mali_nsfix` | `src/mali_nsfix/` (kprobe, no version-dependent code; auto-loads on Mali only; self-checks the `struct module` layout before arming) |
| `vkms` | kernel-tree source + patch; **not loaded by default**, needs `enable_vkms` |

## The vkms `DRIVER_RENDER` patch

Upstream vkms declares `driver_features = MODESET | ATOMIC | GEM` — no
`DRIVER_RENDER`. `drm_dev_register()` only allocates a render minor when that
flag is present, so an unpatched vkms creates a card but **no**
`/dev/dri/renderD<N>`:

```
crw-rw-rw- 226,   1  card1          <- present
                                     <- renderD128 missing
```

Wayland compositors go through `gbm_create_device()` + `drmOpenRender()`, which
need exactly that render node. Without it they stop at:

```
CRIT: Couldn't open a gbm device   (OpenGL.cpp:351)
```

With the flag, the same module provides both halves:

```
crw-rw----  system system   226,   0  card0        (vendor display controller)
crw-rw-rw-  root   graphics 226,   1  card1        <- vkms KMS pipeline
crw-rw-rw-  root   graphics 226, 128  renderD128   <- vkms render node
```

`DRIVER_RENDER` only permits creating the render minor; it does not change
vkms's ioctl set.

The patch is applied by `scripts/patch_vkms_driver_features.py`, and
`build_modules.sh` **re-checks** that `DRIVER_RENDER` is actually present in the
file before compiling — if it is not, no artifact is shipped.

### The second vkms patch: CRC / DEBUG_FS

Upstream `vkms_composer.c` calls `drm_crtc_add_crc_entry()`, which lives in
`drivers/gpu/drm/drm_debugfs_crc.o` — and that object is gated by
`drm-$(CONFIG_DEBUG_FS)` in the DRM Makefile. **GKI's `gki_defconfig` never
enables `DEBUG_FS`**, so the symbol simply does not exist:

```
insmod: failed to load vkms.ko: Unknown symbol drm_crtc_add_crc_entry (err -2)
```

`scripts/patch_vkms_debugfs.py` removes those call sites. The script is
*tolerant per version*: a target whose vkms source has no such code counts as
success (5.10), a match is rewritten, and a mismatch skips the module rather
than forcing a bad patch.

## API differences between 5.10 and 5.15+

`ip6table_nat` needs three branches, split at two points:

| API | 5.10 | 5.15+ | 6.1+ |
|-----|:---:|:---:|:---:|
| `ip6t_do_table` | `(skb,state,table)` | same as 5.10 | `(priv,skb,state)` |
| `ip6t_register_table` | 5 args (+`**res`) | 4 args | 4 args |
| `ip6t_unregister_table_exit` | `(net,table)` | `(net,name)` | `(net,name)` |
| `xt_register_template` | **absent** | present | present |
| `xt_find_table` | **absent** | present | present |

On 5.10 the table already lives in `net->ipv6.ip6table_nat`, so registration
retrieves it from that field instead of calling `xt_find_table`; `module_init`
also builds the table once for `init_net` rather than going through the
template mechanism.

## Build traps

All of these were hit during development and are handled in the scripts:

| Symptom | Cause |
|---------|-------|
| Every KMI "succeeds" but zero vkms artifacts | `build_modules.sh` recorded the failure and still `exit 0` (deliberately, so one KMI cannot block the others) — **a green matrix does not mean complete artifacts** |
| `vkms` loads but there is no renderD128 | the patch's inline-heredoc regex was eaten by shell escaping (`[^,\n]` became a real newline), so the patch silently did nothing |
| `Circular <mod>.o <- <mod>.o dependency dropped` | a single-file module wrote `<mod>-y := <mod>.o`; when the source name equals the module name kbuild infers it, and the extra line becomes a self-dependency |
| `'LINUX_VERSION_CODE' is not defined` | missing `<linux/version.h>`; `-Werror,-Wundef` fails the build |
| `unknown type name 'u8'` | the forward declaration landed in a header force-included via `-include`, before `u8` is defined |
| `-Wgcc-compat` complains about `for (int i = ...)` | older KMI Makefiles use `-std=gnu89` together with `-Werror` |
| `linux/mnt_idmapping.h: No such file` | that header only appeared in 6.3; the compat layer maps `nop_mnt_idmap` to `init_user_ns`, so a version guard on the include is enough |
| `No such file or directory` without saying what is missing | copying `if_macvlan.h` into the module directory does not satisfy `#include <linux/if_macvlan.h>`; it must resolve from the kernel include path |

## How to verify coverage

**Do not look at the CI job status.** Unpack the combined package from the
release and count the actual `.ko` files per module:

```bash
unzip -l droidspaces-lkm-arm64-<version>.zip | grep -oE '[a-z_0-9]+-android[0-9]+-[0-9.]+\\.ko' \
  | sed 's/-android.*//' | sort | uniq -c
```

`vkms` is not in the combined package: it ships in
`droidspaces-lkm-vkms-arm64-<version>.zip`.

## QEMU verification

`.github/workflows/qemu.yml` boots the built modules for one KMI in QEMU: it
derives a bootable `Image` from the DDK `vmlinux`, loads every module through a
freestanding init and records `kprobe-coverage.txt` (which hook targets can be
attached with a kprobe, which are blacklisted and which need the inline route).
The required module set (`lkm4ctr`, `droidspaces_core`) must load on
every KMI; `vkms` and `mali_nsfix` depend on the kernel configuration or vendor
symbols and are only recorded. Components inside `droidspaces_core` (`pids`,
`cpu`, `uart_guard`, `devtmpfs`, `ip6nat`, `macvlan`) degrade independently, so a loaded
module does not prove every component initialized.

## On-device verification

`android14-6.1` (MediaTek SoC, GKI 6.1) verified on real hardware:

```
$ insmod vkms-android14-6.1.ko
[drm] Initialized vkms 1.0.0 20180514 for vkms on minor 1

$ ls -la /dev/dri/
crw-rw-rw-  root graphics 226,   1  card1
crw-rw-rw-  root graphics 226, 128  renderD128

$ droidspaces --name=vtest --anland --gpu start
Container: vtest (RUNNING)   HW access: GPU   Anland: enabled
inside the container: crw-rw---- root droidspaces-gpu 226, 128 renderD128
```

`ip6table_nat` resolves its own symbols at load time:

```
[ip6t-nat-shim] self-resolved 9/9 symbols
```

## Single-binary building block: `tools/rewrite_ko.py`

The loader compares `vermagic` byte for byte and checks `__versions` CRCs, so a
`.ko` built for one KMI cannot load on another unchanged. `tools/rewrite_ko.py`
performs the two mechanical edits:

```sh
py -3 tools/rewrite_ko.py --print foo.ko
py -3 tools/rewrite_ko.py --vermagic '<target vermagic>' --drop-versions foo.ko -o foo.single.ko
```

- `vermagic` lives in `.modinfo` as a NUL-terminated string and is overwritten
  in place. The field length is fixed by the build, so a target string LONGER
  than the built one is refused. Measured on a `6.1` build
  (`devtmpfs_lkm-android14-6.1.ko` in 2026):
  the field holds 56 bytes (`6.1.166-dirty SMP preempt mod_unload modversions aarch64`),
  while the 5.15 string (`5.15.202-android13-5.15.202_r00-dirty ...`, 80 bytes)
  and the 5.10 string (`5.10.252-dirty ...`, 57 bytes) do not fit. Build with
  the longest target in mind: the string must match the target kernel's
  vermagic byte for byte, `modversions` token included -- dropping `__versions`
  removes the CRC table, not what the loader compares.
- `__versions` is neutralized by turning its section header into `SHT_NULL`
  with size 0; nothing else moves, so every offset and relocation stays valid.
- Everything else stays byte for byte as built: the runtime ABI check
  (`ds_abi` sentinels / `ABI-CHECK`) is still what proves the target kernel's
  layout matches.
- `--locate` prints `VERMAGIC_OFFSET` / `VERMAGIC_FIELD`, so an installer
  without Python can patch the string with `dd conv=notrunc` (the field is
  NUL padded, so a shorter string is safe).
- `--selftest` builds a synthetic ELF in memory and checks 14 invariants, no
  kernel needed.
Verified in QEMU with `qemu.yml` input `drop_versions=1` (every module's
`__versions` neutralized before loading, vermagic untouched): all required
modules load on android14-6.1 (run 50481943806), android13-5.15
(50481948973) and android12-5.10 (50481954713), with the kprobe and ABI
gates still passing. So shipping without `__versions` is viable; the
vermagic is the remaining loader check.

## Single build per KMI, with a fallback ABI table

Each KMI ships its own set of modules (the package picks the right build by
kernel release) and the same source tree builds every KMI. The structures the code
walks - `task_struct`, `signal_struct`, `pid`, `mm_struct`, ... - differ between
KMIs, so `ds_abi` resolves them at load time:

- **BTF first.** When `/sys/kernel/btf/vmlinux` is readable, offsets, sizes and
  member types are read from BTF by name. A kernel whose layout drifted from the
  build tree is still handled, without a rebuild.
- **Fallback table.** When BTF is missing or unreadable, `src/abi/fallback.c`
  holds one table per KMI (`ds_abi_fallback_6_1`, `_5_15`, `_5_10`, ...),
  generated from a verified run's `ABI-OFFSET` lines with
  `scripts/abi/make-fallback.py`. A KMI whose table is incomplete is **refused**
  instead of guessing an offset.
- **One summary line per load:**
  `ABI ... btf=present|absent types=N match=N mismatch=N fallback=<kmi> missing=N`.
  `mismatch=0` is the pass condition; `fallback` names the table in use and
  `missing` counts the offsets taken from it.
- **KMI selection is exact at the version boundary** (`6.1` never matches
  `6.12`), so a new kernel minor picks its own table, not the neighbouring one.

## Runtime ABI resolution: BTF first, fallback table second

`src/abi/` is how one source learns each kernel's struct layout at boot instead of
at compile time:

- `btf.c` parses the kernel's own BTF (`/sys/kernel/btf/vmlinux`, or the module's
  BTF) and resolves a `(struct, field)` pair to its byte offset. Every KMI whose
  kernel ships BTF takes this path, so a new vendor kernel usually needs no
  source change at all.
- `fallback.c` holds one table per KMI family (`5.10`, `5.15`, `6.1`, `6.6`,
  `6.12`), selected by prefix plus boundary match on `uname -r` (so `6.1` never
  matches `6.12.x`). It is used only when BTF is missing or unreadable, and its
  entries are the DDK's own compile-time offsets, generated from the ABI probe's
  `ABI-OFFSET` lines with `scripts/abi/make-fallback.py`.
- Every probe boot prints one summary line:
  `ABI-SUMMARY btf=<present|absent> kmi=<table> checks=39 match=39 missing=0 mismatch=0`.
  The QEMU gate fails a run when a BTF-present kernel reports a mismatch, or when
  a BTF-absent kernel is missing entries from its table.

Adding a KMI: boot `abi_probe` on it, save the console, run
`scripts/abi/make-fallback.py <console>`, paste the entries into a new table and
add the matching `TABLE("<kmi>", ...)` row.
