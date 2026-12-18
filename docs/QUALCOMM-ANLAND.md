# Running an anland desktop on Qualcomm devices

**English** | [简体中文](QUALCOMM-ANLAND.zh-CN.md)

Research conclusion based on reading the anland / Droidspaces / Desktop-builder
source and CI. **Not yet verified on real Qualcomm hardware** (the device
disconnected during testing).

> **This is a historical record, not the current state.** Statements like
> "5 LKMs" and "4 loaded fine" describe that earlier test, when there were only
> 5 modules. There are now **8**: `droid_lkm_pids` / `droid_lkm_cpu` /
> `uart_guard` were added, and `uart_guard` is exactly what guards against the
> tty-related vendor kernel bugs described here. For the current module list
> see [README.zh-CN.md](../README.zh-CN.md).

## Summary at a glance

| Item | Qualcomm (kgsl/turnip) | MediaTek (Mali, already verified) |
|------|-------------------|------------------------|
| render node | **native** `/dev/dri/renderD128` | needs `vkms.ko` to fill the gap |
| GPU driver | Turnip (Mesa's Vulkan) | llvmpipe software rendering |
| `DRI_PRIME`-style settings | `MESA_LOADER_DRIVER_OVERRIDE=kgsl` | must be removed, switch to `swrast` |
| image support | **existing images support it natively** | `/etc/environment` must be edited by hand |
| expected performance | better than Mali (real GPU acceleration) | 142% CPU software rendering |

**Qualcomm is actually the easier case** — the anland KDE backend comment
spells this path out directly:

```cpp
// anland_backend.cpp:70-71
 * backend does), then the standard render node — which on the kgsl/turnip stack
 * is the msm node exposed at /dev/dri/renderD128.
```

> Addendum (2026-11): `vkms` is now **not loaded by default**; drop an
> `enable_vkms` file into the module directory to install it when needed. So on
> Qualcomm even the question "would it be skipped automatically" no longer
> exists — it is never attempted at all. The analysis below explains **why
> Qualcomm never needed it**, and still holds.

## Why Qualcomm does not need vkms

The sole reason `vkms.ko` exists: a vendor kernel enabled only
`CONFIG_DRM_MALI_DISPLAY` (or similar), creating `card0` without a render
minor. Wayland compositors, however, hard-require a read-write render node.

On Qualcomm devices the Adreno kgsl driver **already creates both card and
render node**:

```
crw-rw-rw- root graphics 226,   0  card0        
crw-rw-rw- root graphics 226, 128  renderD128   ← 原生
```

So `vkms` on Qualcomm is **not only unnecessary, it can interfere** — it creates
an extra `card1` + `renderD129`, and if `ANLAND_DRM_DEVICE` points at the wrong
one, the compositor may open the wrong device.

### Recommendation

On Qualcomm devices, **do not load vkms**:

```bash
# 从 service.sh 里去掉这一行
# load_mod vkms ""
```

Or keep loading it but make sure `ANLAND_DRM_DEVICE=/dev/dri/renderD128` (the
Adreno one).

## Where the images come from: the three-layer architecture

This is the core answer to the question "fork the repo and change CI to publish
images".

```
第 1 层  droidspaces-package        (Goldzxcbug)
         └── build-anland-packages.yml
             产出: anland-hyprland-debian13-0.55.2+ds-arm64.tar.gz (5MB)
                   anland-hyprland-ubuntu2604-...tar.gz (6MB)
                   ...
             发布: Release tag = anland-hyprland-packages

第 2 层  Droidspaces-rootfs-Desktop-builder  (Goldzxcbug)
         ├── build-rootfs-all-wayland.yml   调度器（矩阵、cron）
         ├── build-rootfs-core.yml          可复用 workflow（真正干活）
         │    ├── docker buildx 用 *.Dockerfile
         │    ├── Dockerfile 里 install-anland-desktop 拉第 1 层的包
         │    └── upload-artifact → softprops/action-gh-release
         └── build-rootfs-releases{,-en}.yml
             产出: Debian-13-hyprland-Wayland-...-rootfs-aarch64-...tar.xz

第 3 层  Droidspaces-OSS
         └── 只有 ci.yml（测编译），**不产镜像**
```

**Key point: anland components and rootfs images are released separately.** If
you want to change anland itself (say, to patch Mali), there is no need to
rebuild images — just publish the layer-1 packages.

## How well the existing images support Qualcomm

This block in `Debian-13.Dockerfile` is written for Qualcomm:

```dockerfile
RUN if [ "$ENABLE_mesa_ARG" = "true" ] && [ "$DISPLAY_BACKEND" = "anland-wayland" ]; then \
        echo "MESA_LOADER_DRIVER_OVERRIDE=kgsl" >> /etc/environment; \
        echo "GALLIUM_DRIVER=kgsl" >> /etc/environment; \
        echo "FD_FORCE_KGSL=1" >> /etc/environment; \
    fi

# 修复骁龙8 Gen 2 设备在 Wayland 下的花屏问题
RUN if [ "$ENABLE_8gen2_wayland_ARG" = "true" ]; then \
        echo "FD_DEV_FEATURES=enable_tp_ubwc_flag_hint=1" >> /etc/environment; \
    fi
```

Parameters passed by `build-rootfs-all-wayland.yml`:

```yaml
enable_mesa: true              # → kgsl 三行会写入，高通开箱可用
enable_8gen2_wayland: false    # → 花屏修复默认关
```

**So the existing images run on Qualcomm as-is, with no changes needed.**

> These three kgsl lines are exactly what I removed for Find X7 — removing them
> was right (there is no kgsl node on Mali), but they were never wrong, just
> written for Qualcomm. "One image for every SoC" simply does not hold.

## Making it work across devices: two options

### Option A: runtime detection (recommended, smallest change)

Add a startup script in the rootfs that chooses the configuration by GPU type:

```sh
#!/bin/sh
# /usr/local/bin/detect-gpu-env.sh
if [ -e /dev/kgsl-3d0 ]; then
    # 高通 Adreno
    echo "MESA_LOADER_DRIVER_OVERRIDE=kgsl" >> /etc/environment
    echo "GALLIUM_DRIVER=kgsl"          >> /etc/environment
    echo "FD_FORCE_KGSL=1"              >> /etc/environment
elif ls /dev/mali0 >/dev/null 2>&1; then
    # ARM Mali
    echo "MESA_LOADER_DRIVER_OVERRIDE=swrast" >> /etc/environment
    echo "LIBGL_ALWAYS_SOFTWARE=1"            >> /etc/environment
fi
```

In the Dockerfile, write this script unconditionally + call it from
`start-desktop-session`. **Benefit: one image for everything, no second set to
maintain.**

### Option B: fork and add a matrix dimension

Add a `gpu_vendor` parameter to `with:` in `build-rootfs-all-wayland.yml`:

```yaml
strategy:
  matrix:
    gpu: [qualcomm, mali]
with:
  gpu_vendor: ${{ matrix.gpu }}
```

Add a `gpu_vendor` input in `build-rootfs-core.yml` and pass it to the
Dockerfile:

```dockerfile
RUN case "$GPU_VENDOR" in \
        qualcomm) echo "MESA_LOADER_DRIVER_OVERRIDE=kgsl"  > /etc/environment ;; \
        mali)     echo "MESA_LOADER_DRIVER_OVERRIDE=swrast" > /etc/environment ;; \
    esac
```

**Cost: twice as many images (each distro × 2), and twice the Release size.**

### My recommendation

**Option A.** Reasons:

1. The existing `ENABLE_mesa` switch already writes kgsl, so a detection script is cheap to add
2. The image count does not double (the current 20 assets are already a lot)
3. Users should not need to know which SoC they have — that is exactly what "one package for everything" should do
4. The detection condition is simple (`/dev/kgsl-3d0` vs `/dev/mali0`), so it is hard to get wrong

## Qualcomm device test checklist

Device: Qualcomm SoC (`pineapple` platform, SM8650 class)

```
内核       6.1.138-android14-11   → KMI android14-6.1
GPU        adreno, /dev/kgsl-3d0
render node /dev/dri/renderD128（原生）
Root       KernelSU（/system/bin/su）
```

### Confirmed

- ✅ `droidspaces check` → **All required features found!**
  (the PID/IPC namespace shim from `lkm4ctr` works, and so does devtmpfs from `devtmpfs_lkm`)
- ✅ 4 of the 5 LKMs load fine: `lkm4ctr` / `devtmpfs_lkm` / `ip6table_nat` / `vkms`
- ✅ Both the `anland-daemon` module and `com.anland.consumer` are installed

### Pending verification

- ⬜ Create the container + run Hyprland
- ⬜ anland handshake (producer/consumer)
- ⬜ Real Turnip GPU acceleration
- ⬜ `macvlan` loading (see below)

## macvlan fails to load on this device

```
$ insmod macvlan-android14-6.1.ko
insmod: failed: No such file or directory

$ dmesg
macvlan: Unknown symbol dev_uc_add_excl (err -2)
macvlan: Unknown symbol dev_mc_add_excl (err -2)
macvlan: Unknown symbol __dev_forward_skb (err -2)
macvlan: Unknown symbol ip_check_defrag (err -2)
macvlan: Unknown symbol ndo_dflt_fdb_dump (err -2)
```

**Cause: `CONFIG_TRIM_UNUSED_KSYMS=y`.** The vendor kernel never uses these 5
symbols, so their `EXPORT_SYMBOL` entries were trimmed.

Key point: **the 5 symbols themselves are still in the kernel** (they can be
found in `/proc/kallsyms`), just not exported:

```bash
$ grep -cw dev_uc_add_excl /proc/kallsyms
1
```

### Fix: reuse KallRecon

The `KallRecon` framework in `extra/net_ip6nat/kr/` is exactly the framework for
this problem — it recovers addresses from `kallsyms` and then redirects calls to
a shim with `-include` macros. `ip6table_nat` already uses it to self-resolve 9
symbols:

```
[ip6t-nat-shim] self-resolved 9/9 symbols
```

Apply the same approach to macvlan. The 5 function signatures the shim needs:

```c
int  dev_uc_add_excl(struct net_device *dev, const unsigned char *addr);
int  dev_mc_add_excl(struct net_device *dev, const unsigned char *addr);
int  __dev_forward_skb(struct net_device *dev, struct sk_buff *skb);
int  ip_check_defrag(struct net *net, struct sk_buff *skb, u8 user);
void ndo_dflt_fdb_dump(struct sk_buff *skb, struct netlink_callback *cb,
                       struct net_device *dev, struct net_device *filter_dev,
                       int *idx);
```

`macvlan` is an optional capability needed only for `--net=macvlan`; lacking it
does not affect container startup or desktop display.

## TODO

1. Once the device reconnects, test anland in the order below
2. If Turnip works, consider adding a Qualcomm branch to `service.sh` in `droidspaces-lkm`
   (Qualcomm does not load vkms)
3. Apply KallRecon to macvlan (optional)

### Test steps

```bash
# 1) 解压 rootfs
su -c 'mkdir -p /data/local/Droidspaces/rootfs-hypr'
su -c 'cd /data/local/Droidspaces/rootfs-hypr && busybox tar xJf /sdcard/Download/qc-rootfs.tar.xz'

# 2) 高通上不要加载 vkms，避免多出一个 renderD129
su -c 'rmmod vkms'

# 3) 建容器
su -c '/data/local/Droidspaces/bin/droidspaces --name=qc \
    --rootfs=/data/local/Droidspaces/rootfs-hypr \
    --anland --gpu --net=host --init=/usr/lib/systemd/systemd start'

# 4) 验证 socket 一致（inode 必须相同）
S=$(su -c 'ls /data/local/Droidspaces/Net/anland-*.sock | head -1')
su -c "stat -c '%F inode=%i' $S"
su -c "stat -c '%F inode=%i' /data/local/Droidspaces/rootfs-hypr/run/display.sock"

# 5) 起 Hyprland
su -c '/data/local/Droidspaces/bin/droidspaces --name=qc run -- /bin/sh /root/hnx.sh'

# 6) 连 app（KernelSU 下同样需要 anlandproxy 转发）
su -c 'nohup /data/local/tmp/anlandproxy /data/local/tmp/anland_bridge.sock "$S" &'
su -c 'am start -n com.anland.consumer/.MainActivity'

# 7) 看 daemon 日志确认握手
su -c 'tail -f /data/local/Droidspaces/Logs/qc/anland'
```

Expected output:

```
daemon: producer connected
daemon: consumer connected
daemon: fds delivered to producer
daemon: screen info <宽>x<高> fmt=1
```

Then `hyprctl monitors` should show `ANLAND-1`, and `GL_RENDERER` should be
Turnip/Adreno rather than llvmpipe.
