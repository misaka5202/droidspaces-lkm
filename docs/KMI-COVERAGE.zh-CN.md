# 模块 × KMI 覆盖

[English](KMI-COVERAGE.md) | **简体中文**

**8 个模块 × 7 个 KMI = 56/56，全部齐全。**

| 模块 | 12-5.10 | 13-5.10 | 13-5.15 | 14-5.15 | 14-6.1 | 15-6.6 | 16-6.12 |
|------|:---:|:---:|:---:|:---:|:---:|:---:|:---:|
| `lkm4ctr` | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| `devtmpfs_lkm` | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| `macvlan` | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| `ip6table_nat` | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| `vkms` | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| `droid_lkm_cg` | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| `uart_guard` (in `droid_lkm_cg`) | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| `mali_nsfix` | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |

下载全 KMI 合并包 `droidspaces-lkm-arm64-<version>.zip`（开机按 `osrelease` 自动选）；
`vkms` 单独发布为 `droidspaces-lkm-vkms-arm64-<version>.zip`。

> **不要只看 CI job 状态。** 从 v0.1.20 起，九个模块缺任何一个构建都会失败，
> 但在此之前，残缺的构建也可能是绿的。权威的检查方式是看产物列表 —— 见
> [判断覆盖度的方法](#判断覆盖度的方法)。

## 构建方式

每个 KMI 用**它自己内核树里的**驱动源码（DDK 镜像的 `/opt/ddk/src/<kmi>`），
不是跨版本共用一份副本：

| 模块 | 源码来源 |
|------|---------|
| `vkms` | `drivers/gpu/drm/vkms/` + `DRIVER_RENDER` 补丁 + 裁掉 CRC/DEBUG_FS 依赖 |
| `macvlan` | `drivers/net/macvlan.c` |
| `lkm4ctr` | 上游仓库（已自带版本适配） |
| `devtmpfs_lkm` | 本仓库实现 |
| `ip6table_nat` | 本仓库实现（含 5.10/5.15/6.1+ 三套签名分支） |
| `droid_lkm_pids` / `droid_lkm_cpu` | `src/cgrouplimits/`（含共用布局探测 `common.c`） |
| `uart_guard` | `src/cgrouplimits/uart_guard.c`（kprobe，不依赖内核版本差异） |
| `mali_nsfix` | `src/mali_nsfix/`（kprobe，不依赖内核版本差异；仅 Mali 平台自动加载；装钩子前自校验 `struct module` 布局） |
| `vkms` | 内核树源码 + 补丁；**默认不加载**，需在模块目录放 `enable_vkms` |

## vkms 的 DRIVER_RENDER 补丁

上游 vkms 的 `driver_features` 是 `MODESET | ATOMIC | GEM`，没有
`DRIVER_RENDER`。而 `drm_dev_register()` 只有看到这个标志才分配 render
minor —— 于是未打补丁的 vkms 只创建 card，没有 `/dev/dri/renderD<N>`：

```
crw-rw-rw- 226,   1  card1          ← 有
                                     ← renderD128 没有
```

Wayland 合成器走 `gbm_create_device()` + `drmOpenRender()`，要的正是 render
node，缺它就会停在：

```
CRIT: Couldn't open a gbm device   (OpenGL.cpp:351)
```

补上后同一个模块同时提供两半：

```
crw-rw----  system system   226,   0  card0        (厂商显示控制器)
crw-rw-rw-  root   graphics 226,   1  card1        ← vkms KMS 管线
crw-rw-rw-  root   graphics 226, 128  renderD128   ← vkms render node
```

`DRIVER_RENDER` 只允许创建 render minor，不改变 vkms 的 ioctl 集合。

补丁由 `scripts/patch_vkms_driver_features.py` 完成，`build_modules.sh` 在
编译前会**二次校验**文件里确实有 `DRIVER_RENDER`，没有就不出货。

### 第二个 vkms 补丁：CRC / DEBUG_FS

上游 `vkms_composer.c` 会调用 `drm_crtc_add_crc_entry()`，它位于
`drivers/gpu/drm/drm_debugfs_crc.o`，而该目标文件在 DRM 的 Makefile 里受
`drm-$(CONFIG_DEBUG_FS)` 控制。**GKI 的 `gki_defconfig` 从不开启 `DEBUG_FS`**，
所以这个符号根本不存在：

```
insmod: failed to load vkms.ko: Unknown symbol drm_crtc_add_crc_entry (err -2)
```

`scripts/patch_vkms_debugfs.py` 负责删掉这些调用点。脚本对每个版本是
*宽容的*：目标版本的 vkms 源码里没有这类代码也算成功（5.10），匹配到就改写，
匹配不上则跳过该模块，而不是强行打一个坏补丁。

## 5.10 与 5.15+ 的 API 差异

`ip6table_nat` 需要三套分支，分界线在两个位置：

| API | 5.10 | 5.15+ | 6.1+ |
|-----|:---:|:---:|:---:|
| `ip6t_do_table` | `(skb,state,table)` | 同 5.10 | `(priv,skb,state)` |
| `ip6t_register_table` | 5 参数（+`**res`） | 4 参数 | 4 参数 |
| `ip6t_unregister_table_exit` | `(net,table)` | `(net,name)` | `(net,name)` |
| `xt_register_template` | **不存在** | 有 | 有 |
| `xt_find_table` | **不存在** | 有 | 有 |

5.10 上表存在 `net->ipv6.ip6table_nat`，注册时直接从那个字段取回，不需要
`xt_find_table`；module_init 也只对 `init_net` 建一次表，不走 template 机制。

## 构建陷阱

调试过程中踩到的，都已在脚本里处理：

| 现象 | 原因 |
|------|------|
| 全部 KMI「成功」但 vkms 产物 0 个 | `build_modules.sh` 记录失败后 `exit 0`（故意，为了不让一个 KMI 阻断其他），所以**矩阵全绿不代表产物齐全** |
| `vkms` 能加载但无 renderD128 | 补丁用的内联 heredoc 正则被 shell 转义吃掉（`[^,\n]` 变成真实换行），补丁静默失效 |
| `Circular <mod>.o <- <mod>.o dependency dropped` | 单文件模块写了 `<mod>-y := <mod>.o`，源码名等于模块名时 kbuild 自己推导，多写一行就是自依赖 |
| `'LINUX_VERSION_CODE' is not defined` | 缺 `<linux/version.h>`，`-Werror,-Wundef` 直接失败 |
| `unknown type name 'u8'` | 补声明写进了被 `-include` 强制前置的头文件，那时 `u8` 还没定义 |
| `-Wgcc-compat` 报 `for (int i = ...)` | 老 KMI 的 Makefile 用 `-std=gnu89` + `-Werror` |
| `linux/mnt_idmapping.h: No such file` | 该头 6.3 才引入；compat 层已把 `nop_mnt_idmap` 映射到 `init_user_ns`，include 加版本判断即可 |
| `No such file or directory` 但看不到缺什么 | 把 `if_macvlan.h` 复制进模块目录不满足 `#include <linux/if_macvlan.h>`，要从内核 include 路径解析 |

## 判断覆盖度的方法

**不要看 CI job 状态。** 解压 Release 里的合并包，按模块名数实际的 `.ko`：

```bash
unzip -l droidspaces-lkm-arm64-<version>.zip | grep -oE '[a-z_0-9]+-android[0-9]+-[0-9.]+\\.ko' \
  | sed 's/-android.*//' | sort | uniq -c
```

`vkms` 不在合并包里：它单独发布在 `droidspaces-lkm-vkms-arm64-<version>.zip`。

## QEMU 验证

`.github/workflows/qemu.yml` 会在 QEMU 里启动某个 KMI 的模块：从 DDK 的
`vmlinux` 取出可启动的 `Image`，由一个 freestanding init 逐个加载模块，并记录
`kprobe-coverage.txt`（哪些 hook 目标能用 kprobe 挂、哪些在黑名单里、哪些必须走
inline 路线）。核心模块集在每个 KMI 上都要求加载成功；`ip6table_nat`、
`uart_guard`、`vkms`、`mali_nsfix` 依赖内核配置或厂商符号，只作记录。

## 真机验证记录

`android14-6.1`（MTK SoC，GKI 6.1）实测通过：

```
$ insmod vkms-android14-6.1.ko
[drm] Initialized vkms 1.0.0 20180514 for vkms on minor 1

$ ls -la /dev/dri/
crw-rw-rw-  root graphics 226,   1  card1
crw-rw-rw-  root graphics 226, 128  renderD128

$ droidspaces --name=vtest --anland --gpu start
Container: vtest (RUNNING)   HW access: GPU   Anland: enabled
容器内: crw-rw---- root droidspaces-gpu 226, 128 renderD128
```

`ip6table_nat` 加载时自解析符号：

```
[ip6t-nat-shim] self-resolved 9/9 symbols
```

## 单二进制的构件：`tools/rewrite_ko.py`

加载器逐字节比较 `vermagic`、并校验 `__versions` 里的 CRC，所以为一个 KMI 构建的 `.ko`
不能原样在另一个 KMI 上加载。`tools/rewrite_ko.py` 负责这两处机械改动：

```sh
py -3 tools/rewrite_ko.py --print foo.ko
py -3 tools/rewrite_ko.py --vermagic '<目标 vermagic>' --drop-versions foo.ko -o foo.single.ko
```

- `vermagic` 是 `.modinfo` 里的 NUL 结尾字符串，原地覆盖。字段长度由构建决定，比原串更长的
  目标串会被拒绝。`devtmpfs_lkm-android14-6.1.ko` 实测字段 56 字节
  （`6.1.166-dirty SMP preempt mod_unload modversions aarch64`），5.15 串（80 字节）与
  5.10 串（57 字节）都放不进去。要按最长的目标串规划构建。
- 目标串必须与目标内核的 vermagic 逐字节一致，包括 `modversions` 记号：去掉 `__versions`
  段删掉的是 CRC 表，不是加载器要比较的字符串。
- `__versions` 的处理是把段头改成 `SHT_NULL`、size 置 0，其余字节一律不动，所以所有偏移和
  重定位都保持有效。
- 其余内容与构建产物逐字节相同：目标内核的布局是否真的匹配，仍由运行期 ABI 自校验
  （`ds_abi` 哨兵 / `ABI-CHECK`）证明。
- `--locate` 打印 `VERMAGIC_OFFSET` / `VERMAGIC_FIELD`，没有 Python 的安装脚本可以用
  `dd conv=notrunc` 直接改串（字段有 NUL 填充，短串安全）。
- `--selftest` 在内存里构造合成 ELF 并检查 14 项不变量，不需要内核。

## 每个 KMI 一个二进制，加一张兜底表

每个 KMI 只发布**一个** `droidspaces_core.ko`（模块 zip 按内核 release 选择），同一份源码树构建所有 KMI。代码要遍历的结构
（`task_struct`、`signal_struct`、`pid`、`mm_struct` ……）在不同 KMI 间并不相同，所以 `ds_abi` 在加载期解析：

- **优先 BTF。** `/sys/kernel/btf/vmlinux` 可读时，按名字从 BTF 读取偏移、大小与成员类型。布局与构建树不一致的内核也能处理，不需要重新构建。
- **兜底表。** BTF 缺失或不可读时，`src/abi/fallback.c` 为每个 KMI 保留一张表
  （`ds_abi_fallback_6_1`、`_5_15`、`_5_10` ……），由已验证运行输出的 `ABI-OFFSET` 行经
  `scripts/abi/make-fallback.py` 生成。表不完整的 KMI 直接**拒绝激活**，而不是猜一个偏移。
- **每次加载一行摘要：**
  `ABI ... btf=present|absent types=N match=N mismatch=N fallback=<kmi> missing=N`。
  `mismatch=0` 是判定条件；`fallback` 是实际使用的表，`missing` 是从表里取了几个偏移。
- **版本边界精确匹配**（`6.1` 不会匹配 `6.12`），新内核小版本会用自己的表，而不是邻居的表。

## 运行期 ABI 解析：优先 BTF，其次兜底表

`src/abi/` 让同一份源码在启动时（而不是编译时）获知每个内核的结构布局：

- `btf.c` 解析内核自带的 BTF（`/sys/kernel/btf/vmlinux` 或模块自身的 BTF），把 `(struct, field)` 解析成字节偏移。内核带 BTF 的 KMI 都走这条路，所以通常换一个新厂商内核不需要改源码。
- `fallback.c` 每个 KMI 家族一张表（`5.10`、`5.15`、`6.1`、`6.6`、`6.12`），按 `uname -r` 前缀加边界匹配选表（所以 `6.1` 不会匹配 `6.12.x`）。只有 BTF 缺失或不可读时才用它，条目是 DDK 自己的编译期偏移，由 ABI 探针的 `ABI-OFFSET` 行经 `scripts/abi/make-fallback.py` 生成。
- 每次探针启动都打印一行汇总：`ABI-SUMMARY btf=<present|absent> kmi=<table> checks=39 match=39 missing=0 mismatch=0`。带 BTF 的内核出现 mismatch、或不带 BTF 的内核在表里缺条目，QEMU 门禁都会判失败。

新增 KMI：在该 KMI 上启动 `abi_probe`，保存控制台，运行 `scripts/abi/make-fallback.py <console>`，把条目粘进新表并加上对应的 `TABLE("<kmi>", ...)` 行。
