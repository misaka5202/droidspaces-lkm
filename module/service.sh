#!/system/bin/sh
# service.sh - late_start 阶段加载模块
#
# 按 KernelSU 文档，service.sh 在 late_start service 阶段执行，非阻塞，
# 是"跑开机脚本"的推荐阶段。本模块只往内核里 insmod，不碰系统分区，
# 因此不需要 post-fs-data.sh（那个阶段是阻塞的，能不用就不用）。
#
# 目录约定（打包时生成）：
#   ko/<模块名>-<kmi>.ko
#
# MODDIR 用规范写法取，不硬编码 /data/adb/modules/droidspaces_lkm。

# ---- 以下为各模块的加载顺序与原因 ----
# 加载顺序有讲究:
#   1) lkm4ctr          - PID/UTS/IPC namespace, Droidspaces 的硬性前提
#   2) droidspaces_core - devtmpfs + IPv6 NAT + pids/cpu/uart_guard 组件
#   3) macvlan          - 容器独立局域网 IP
#   4) vkms             - 虚拟 DRM 设备, 提供 /dev/dri/renderD128
#   5) mali_nsfix       - Mali GPU context 的 PID 命名空间修复
#
# vkms 的定位（2026-11 实测后修正）
# ---------------------------------
# 原先认为 vkms 是 anland / wayland 桌面的前提：Hyprland 和 KWin 的 Wayland
# 后端要一个能 gbm_create_device() 的 DRM render node，而厂商内核没开
# CONFIG_DRM_VGEM / CONFIG_DRM_VKMS，只有 card0（display controller）。
#
# 实测（OPPO PHZ110 / MT6989 / 6.1.157）推翻了这个前提：卸掉 vkms 之后，
# /dev/dri/renderD128 消失，GL 客户端仍然渲染成功并正常上屏；合成器
# waylandbridge 映射的是 libGLES_mali.so、打开的是 /dev/mali0，
# /dev/dri/renderD128 的 fd 数是 0 —— 它从来没被打开过。
#
# 所以 Mali 平台（有 /dev/mali0 或 mali_kbase）不再加载 vkms，见下方平台
# 判定段。非 Mali 且没有 render node 的平台仍然加载，那是它还有意义的地方。
#
# 为什么是 vkms 而不是 vgem: Mesa 的 GBM 后端按 DRM driver 名字找 dri
# 驱动, 有 vkms_dri.so 却**没有** vgem_dri.so。用 vgem 时 Hyprland 停在
#     openRenderNode got drm device /dev/dri/renderD128
#     CRIT: Couldn't open a gbm device   (OpenGL.cpp:351)
#
# 本仓库对 vkms 打了一个补丁: 上游 driver_features 只有
# MODESET|ATOMIC|GEM, 不建 render node; 加上 DRIVER_RENDER 后才会生成
# /dev/dri/renderD128。补丁见 scripts/patch_vkms_debugfs.py（同一处改的是
# 上游 drm_crtc_add_crc_entry 依赖 DEBUG_FS 的问题）。
#
# 注意 vkms 背后没有 GPU：它提供的 render node 上 Mesa 只能落回 llvmpipe
# （CPU 软件渲染）。因此它不该被当作「mali_nsfix 失败时的性能 fallback」——
# 那条路会把用户静默降级到软件渲染，界面上看不出异常。
#
# droidspaces_core 的 devtmpfs 组件必须带 devtmpfs_probe=2:
#   默认 probe=0 会启动 kthread 并安装 device_add/device_del inline hook,
#   那套代码会改写内核只读段。实测在开机阶段用默认参数加载会导致卡开机。
#   probe=2 只注册文件系统, 不碰 hook —— 这正是 Droidspaces 需要的全部,
#   因为它只检查 /proc/filesystems 里有没有 devtmpfs。

MODDIR=${0%/*}
# 模块目录的绝对路径。多处需要判断模块目录下的开关文件（enable_vkms /
# disable_pids / disable_cpu），而 $0 可能以相对路径传入，所以固定成绝对值。
DSM_DIR="/data/adb/modules/droidspaces_lkm"
[ "$MODDIR" = "$0" ] && MODDIR=.
# ---------------------------------------------------------------------------
# 日志：三处同时落
#
# 为什么不能只写 /data/local/tmp：
#   KernelSU 的 bugreport 只抓 /data/adb 的**文件名列表**（ls -l），
#   /data/local/tmp 根本不抓；dmesg 才是按内容导出进 bootlog.tar.gz 的。
#   所以日志必须同时进 kernel log，否则用户报上来的报告里一行都看不到。
#
#   /data/adb/droidspaces_lkm.log   持久化，跨重启保留，可 adb pull
#   /dev/kmsg                      进 dmesg，被 bugreport 按内容抓走
#
# 不截断而是轮转：卡开机重启后，上一次的证据必须还在。
# ---------------------------------------------------------------------------
STATE_DIR=/data/adb/droidspaces_lkm.d
LOG=/data/adb/droidspaces_lkm.log
SNAP=$STATE_DIR/snapshot.txt
PREV=$STATE_DIR/prev-boot.txt
HANG=$STATE_DIR/hang-report.txt
mkdir -p "$STATE_DIR" 2>/dev/null
chmod 755 "$STATE_DIR" 2>/dev/null

# 超过 256KB 就轮转一份，避免长期占空间
if [ -f "$LOG" ] && [ "$(wc -c < "$LOG" 2>/dev/null || echo 0)" -gt 262144 ]; then
    mv -f "$LOG" "$LOG.old" 2>/dev/null
fi

dlog() {
    _line="[$(date '+%m-%d %H:%M:%S')] $*"
    printf '%s
' "$_line" >> "$LOG" 2>/dev/null
    # 进 kernel log，bugreport 就是从这里按内容导出的
    printf '<6>droidspaces_lkm: %s
' "$*" > /dev/kmsg 2>/dev/null
    # 必须返回 0：dlog 被用在 `test && dlog ... || dlog ...` 里，
    # /dev/kmsg 不可写时返回非 0 会把成功误报成失败
    return 0
}

# 文案语言目录：必须在任何中文输出之前 source（dlog 里的人读部分按系统语言）。
# [OK]/[FAIL]/[MISS] 这类标记与符号名不翻译。
[ -f "$MODDIR/i18n.sh" ] && . "$MODDIR/i18n.sh"

dlog "=== Droidspaces LKM ==="
dlog "kernel: $(uname -r)"
dlog "moddir: $MODDIR"

# 从内核版本推导 KMI 标签, 例如 android14-6.1
# 6.1.157-android14-11-o-g... -> android14-6.1
#
# 推导逻辑在 kmi.sh 里：安装器 customize.sh 也要用同一份（它按同一个
# 标签选 lkm/ 候选并试加载）。两份实现分叉时会出现「安装时按 A 选、
# 开机时按 B 加载」这种谁也不报错的错配。
#
# The derivation lives in kmi.sh: customize.sh uses the same function to pick
# the lkm/ candidates it tries to load. Two copies would drift apart silently.
KREL=$(uname -r)
[ -f "$MODDIR/kmi.sh" ] && . "$MODDIR/kmi.sh"
[ -f "$MODDIR/ko.sh" ] && . "$MODDIR/ko.sh"
KMI=$(dsl_detect_kmi 2>/dev/null)
dlog "kmi:     ${KMI:-unknown}"


# ---------------------------------------------------------------------------
# 显示路线（route）：auto / anland6 / desktop5
#
#   auto      现状：Mali 自动装 mali_nsfix；vkms 仅 enable_vkms 存在时装
#   anland6   Anland 6.x / waylandbridge：装 mali_nsfix，强制不装 vkms
#   desktop5  自带标准合成器的桌面（Anland 5.x 路线）：Mali 强制装 vkms，
#             不装 mali_nsfix；高通不装 vkms（Adreno 有原生 render node）
#
# 配置文件 module/route 由安装器写入；老安装缺失时回落 auto。
# ---------------------------------------------------------------------------
ROUTE=$(cat "$MODDIR/route" 2>/dev/null)
case "$ROUTE" in
    auto|anland6|desktop5) ;;
    *)
        [ -n "$ROUTE" ] && dlog "$(msg "$M_ROUTE_INVALID" "$ROUTE")"
        ROUTE=auto
        ;;
esac
dlog "route:   $ROUTE"

# ---------------------------------------------------------------------------
# 逐模块加载开关（ko_switch）
#
# 文件 $MODDIR/ko_switch 由 WebUI「模块」页写入（每行一条 <name>=<0|1>）。
# 可用 DSL_KO_SWITCH 覆盖，CI 拿 fixture 测解析逻辑 —— 与 action.sh 里的
# DSL_KERNEL_CONFIG 同模式。
#
# 优先级（从高到低）：
#   1. ko_switch 里的显式值（1=加载 / 0=不加载）
#   2. 旧的单文件开关（disable_pids / disable_cpu /
#      disable_mali / enable_vkms / mali_nsfix_dryrun）—— 向后兼容，仅在
#      ko_switch 没有该键时生效
#   3. route 逻辑与各模块默认（默认都加载）
#
# 文件缺失 / 为空 / 全畸形 = 全部走默认，启动不受任何影响。未知模块名、值
# 不是 0/1、缺 = 的行一律忽略并 WARN 一次，绝不因为一行坏数据把别的模块带崩。
# ---------------------------------------------------------------------------
# BEGIN_KO_SWITCH_HELPERS  （scripts/ci_static_check.sh 会抽这一段单独跑真值测试，
#                           改动下面的函数时不要动这一对标记）
DSL_KO_NAMES="lkm4ctr droidspaces_core macvlan mali_nsfix vkms"
# 旧版本的 ko_switch 键：不报未知模块，映射到 droidspaces_core 的组件黑名单。
DSL_KO_LEGACY="devtmpfs_lkm ip6table_nat droid_lkm_cg"
DSL_KO_SWITCH=${DSL_KO_SWITCH:-/data/adb/modules/droidspaces_lkm/ko_switch}
_ko_warned=0

ko_known() {
    local n
    for n in $DSL_KO_NAMES $DSL_KO_LEGACY; do
        [ "$n" = "$1" ] && return 0
    done
    return 1
}

# ko_switch_val <name>：打印 1 / 0；未设置或值非法时打印空串（=走默认）。
# 畸形行只在首次解析时 WARN 一次（_ko_warned 去重）。用 < 重定向而非管道，
# 保证 while 循环里的赋值不会跑进子 shell 而丢掉。
ko_switch_val() {
    local want="$1" line key val out=""
    [ -r "$DSL_KO_SWITCH" ] || return 0
    if [ "$_ko_warned" = "0" ]; then
        _ko_warned=1
        while IFS= read -r line || [ -n "$line" ]; do
            case "$line" in ''|'#'*) continue ;; esac
            case "$line" in
                *=*) : ;;
                *) dlog "[WARN] ko_switch: ${M_KO_NOEQ} $line"; continue ;;
            esac
            key=${line%%=*}; val=${line#*=}
            ko_known "$key" || dlog "[WARN] ko_switch: ${M_KO_UNKNOWN} $key"
            case "$val" in
                0|1) : ;;
                *) dlog "[WARN] ko_switch: ${M_KO_BADVAL} $key=$val" ;;
            esac
        done < "$DSL_KO_SWITCH"
    fi
    while IFS= read -r line || [ -n "$line" ]; do
        case "$line" in ''|'#'*) continue ;; esac
        case "$line" in *=*) : ;; *) continue ;; esac
        key=${line%%=*}; val=${line#*=}
        [ "$key" = "$want" ] || continue
        case "$val" in 0|1) out="$val" ;; esac
    done < "$DSL_KO_SWITCH"
    [ -n "$out" ] && printf '%s' "$out"
    return 0
}

# ko_gate <base> [legacy_disable_file]：综合 ko_switch 与旧开关给出是否加载。
# 返回 0=加载，1=跳过（并打日志说明原因）。
ko_gate() {
    local base="$1" legacy="$2" v
    v=$(ko_switch_val "$base")
    case "$v" in
        0) dlog "[SKIP] $base ${M_KO_OFF_SWITCH}"; return 1 ;;
        1) return 0 ;;
    esac
    if [ -n "$legacy" ] && [ -f "$legacy" ]; then
        dlog "[SKIP] $base ${M_KO_OFF_LEGACY} ($(basename "$legacy"))"
        return 1
    fi
    return 0
}
# END_KO_SWITCH_HELPERS

# 选 ko: 优先精确 KMI, 否则退回目录里唯一的一组
# 读 .ko 的 vermagic，和 uname -r 比"主版本.次版本"。只在无法确定 KMI
# 时用，作为最后一道防线 —— 版本对不上的模块 insmod 必然失败。
ko_vermagic_ok() {
    local ko="$1"
    local vm kmaj
    # grep -ao 在所有 Android 上都有；strings 不一定。
    vm=$(grep -ao 'vermagic=[^ ]*' "$ko" 2>/dev/null | head -1 | sed 's/^vermagic=//')
    [ -z "$vm" ] && return 1
    kmaj=$(echo "$(uname -r)" | grep -oE '^[0-9]+[.][0-9]+')
    case "$vm" in
        *" $kmaj "*|"$kmaj "*|*" $kmaj."*|"$kmaj."*) return 0 ;;
    esac
    return 1
}


# 5.10 / 5.15 各有两代共用同一个内核版本号：
#   5.10 → android12-5.10 与 android13-5.10
#   5.15 → android13-5.15 与 android14-5.15
# 内核串里没有 androidNN 字样时（例如 5.10.269-gki-g...），我们只能猜。
# 猜错了不会炸机——insmod 会因 vermagic 不符失败——但用户看到的是"模块装不上"。
# 所以这里用 ko 自带的 vermagic 去认，而不是靠猜：两代都试，谁对得上用谁。
find_sibling_ko() {
    local base="$1" cur="$2" sib n
    case "$cur" in
        android12-5.10) sib=android13-5.10 ;;
        android13-5.10) sib=android12-5.10 ;;
        android13-5.15) sib=android14-5.15 ;;
        android14-5.15) sib=android13-5.15 ;;
        *) return 1 ;;
    esac
    n="$MODDIR/ko/$base-$sib.ko"
    [ -f "$n" ] || return 1
    ko_vermagic_ok "$n" || return 1
    dlog "[KMI] $base: vermagic mismatch on $cur, using $sib"
    echo "$n"
}

find_ko() {
    local base="$1"
    local f="$MODDIR/ko/$base-$KMI.ko"
    if [ -n "$KMI" ] && [ -f "$f" ]; then
        # 5.10/5.15 这种双代的组合，vermagic 说了算
        if ko_vermagic_ok "$f"; then
            echo "$f"; return 0
        fi
        if f2=$(find_sibling_ko "$base" "$KMI"); then
            echo "$f2"; return 0
        fi
        dlog "[MISS] $base: ${M_LOG_VERMAGIC} $(uname -r) ${M_LOG_VERMAGIC_TAIL}"
        return 1
    fi
    # 不再"随便挑一个 KMI 的 ko"。之前 KMI 没识别出来时，ls | head -1 会
    # 挑到别的 KMI，insmod 必然 unknown symbol，用户看到"所有模块都装不上"，
    # 真正原因却被掩盖了（见 issues/1）。
    #
    # 仅当这个模块在目录里只有一份、且 vermagic 与本机内核一致时才用它。
    local all
    all=$(ls "$MODDIR/ko/$base"-*.ko 2>/dev/null)
    [ -z "$all" ] && return 1
    if [ "$(echo "$all" | wc -l)" -ne 1 ]; then
        dlog "[MISS] $base: $(msg "$M_LOG_KMI_AMBIG" "${KMI:-?}")"
        return 1
    fi
    # 单文件回退还要核对**代际**。5.10/5.15 有两代共用同一个内核版本号，
    # vermagic 只比到 5.10 这一层，所以拿错代的包也能装；装错代不会报错，
    # 但模块在 namespace 路径上卡死（issue #1 的两位报告者都是拿了
    # android12 包装到出厂 API level=33 的 android13 设备上）。
    case "$KMI" in
        android*-*)
            f_android=$(echo "$all" | sed -E 's/.*-(android[0-9]+)-.*/\1/')
            kmi_android=${KMI%%-*}
            if [ -n "$f_android" ] && [ "$f_android" != "$kmi_android" ]; then
                dlog "[MISS] $base: generation mismatch (package=$f_android device=$kmi_android)"
                return 1
            fi
            ;;
    esac
    if ! ko_vermagic_ok "$all"; then
        dlog "[MISS] $base: $(basename "$all") ${M_LOG_VERMAGIC} != $(uname -r)"
        return 1
    fi
    echo "$all"
    return 0
}

# 参数是否真的被这个 .ko 支持。
#
# insmod 报 "unknown parameter" 的唯一成因就是传了模块没声明的参数。
# 设备上不一定有 modinfo，所以直接在 .ko 里找参数名——模块参数会以字符串
# 形式留在 __param / .modinfo 段里，能找到就说明支持。
ko_has_param() {
    local ko="$1" name="$2"
    grep -aq "$name" "$ko" 2>/dev/null
}

# 从内核日志里捞出 insmod 失败的具体原因。
#
# "unknown symbol in module" 只是个笼统结论，真正缺哪个符号在内核日志里：
#   lkm4ctr: Unknown symbol foo_bar (err -2)
# 把它抄进模块日志，用户报问题时一眼能看到缺什么，不用再去猜。
ko_load_error() {
    local mod="$1"
    dmesg 2>/dev/null | grep -E "Unknown symbol|unknown parameter|disagrees about version"         | tail -3 | while read -r _l; do dlog "  [kernel] $_l"; done

    # 上面的 dmesg 抓取不是所有设备都能用：issue #2 里 Meizu 那台抓到了具体符号，
    # 另一台 6.1.75 的设备一条都没抓到，用户只能看到笼统的 "unknown symbol in module"。
    #
    # 所以构建期已经把每个 .ko 的未定义符号导成 ko/symcheck-<kmi>.txt 打进包里，
    # 这里拿清单逐条查 /proc/kallsyms 的 __ksymtab_ 条目 —— 不依赖 dmesg，
    # 也不依赖设备上有 nm。查不到的就是这个内核没导出的符号。
    local f="$MODDIR/ko/symcheck-${KMI:-}.txt"
    if [ ! -f "$f" ]; then
        return 0
    fi
    local miss="" m sym
    # /proc/kallsyms 只读一次再比对。
    # 逐条 grep 整个文件的写法在 CONFIG_KALLSYMS_ALL=y 的设备上要扫二十多万行，
    # 一个模块就是上百次全表扫描 —— 开机阶段这么干会明显拖慢。
    local have
    have=$(mktemp 2>/dev/null) || have=""
    if [ -n "$have" ]; then
        grep -a '__ksymtab_' /proc/kallsyms 2>/dev/null \
            | sed 's/.*__ksymtab_//' | sort -u > "$have"
        miss=$(awk -v m="$mod" '
            FNR == NR { have[$1] = 1; next }
            $1 == m && NF >= 2 && !($2 in have) { printf " %s", $2 }
        ' "$have" "$f" 2>/dev/null)
        rm -f "$have"
    fi
    if [ -n "$miss" ]; then
        dlog "  [SYM] $mod ${M_LOG_MISSING_SYM}$miss"
        dlog "           ${M_LOG_MISSING_SYM_TAIL}"
    fi
}

# 判断是否已加载: 用模块名而不是文件名, 因为文件名带 KMI 后缀。
#
# /proc/modules 里的名字把 '-' 换成 '_'。按带连字符的 base 或文件名去 grep
# 会漏判, 而漏判的后果是重复 insmod（内核拒绝, 日志里多一条假失败）。
mod_loaded() {
    local n
    n=$(echo "$1" | tr '-' '_')
    grep -q "^${n} " /proc/modules 2>/dev/null
}

# 有界重试加载。给"依赖别的模块先就绪"的模块用（vkms 依赖 drm.ko 导出,
# mali_nsfix 依赖 find_get_pid 可解析）。每趟之间 sleep, 日志沿用 load_mod
# 的 [OK]/[TRY]/[FAIL] 标记; tries<=0 时退化成一次, 等同 load_mod。
load_mod_retry() {
    local base="$1" params="$2" tries="${3:-1}" i=1
    while [ "$i" -le "$tries" ]; do
        if load_mod "$base" "$params"; then
            return 0
        fi
        [ "$i" -lt "$tries" ] && sleep 2
        i=$((i + 1))
    done
    return 1
}

load_mod() {
    local base="$1" params="$2"
    local ko
    if ! ko=$(find_ko "$base"); then
        dlog "[MISS] $base (KMI=${KMI:-?})"
        return 1
    fi
    local name
    name=$(basename "$ko" .ko)

    # 单二进制：先把 vermagic 改成本机内核的 release（.modinfo 字段等长
    # 就地替换）。放不下或读不到就保持原样，下面的 KMI 检查照旧把关。
    if type dsl_ko_vermagic_patch >/dev/null 2>&1; then
        if dsl_ko_vermagic_patch "$ko" 2>/dev/null; then
            :
        else
            dlog "[WARN] $base: vermagic kept as packaged"
        fi
    fi

    # 先验 vermagic：KMI 选错时 insmod 只会报 "unknown symbol in module"，
    # 把"模块对不上内核"这条真因埋掉（issues/1 就是这么被误判的）。
    if ! ko_vermagic_ok "$ko"; then
        local vm
        vm=$(grep -ao 'vermagic=[^ ]*' "$ko" 2>/dev/null | head -1 | sed 's/^vermagic=//')
        dlog "[FAIL] $base: $(basename "$ko") ${M_LOG_VERMAGIC} (${vm:-?}) != $(uname -r), skipped"
        return 1
    fi

    # 只传这个 .ko 真支持的参数，否则内核会回 "unknown parameter"
    if [ -n "$params" ]; then
        local kept="" pname
        for p in $params; do
            pname=${p%%=*}
            if ko_has_param "$ko" "$pname"; then
                kept="$kept $p"
            else
                dlog "[WARN] $base: unsupported param $pname ignored"
            fi
        done
        params=${kept# }
    fi

    # 判断是否已加载: 用模块名而不是文件名, 因为文件名带 KMI 后缀
    if mod_loaded "$base"; then
        dlog "[SKIP] $base already loaded"
        return 0
    fi

    # 黑名单：上一次开机死在加载这个模块上，就不再试。
    # 宁可少一个功能，也不要让设备再卡一次开机。
    if [ -f "$STATE_DIR/blacklist" ] && grep -qx "$base" "$STATE_DIR/blacklist" 2>/dev/null; then
        dlog "[SKIP] $base is blacklisted from last boot (it hung), skipped"
        return 1
    fi

    local out rc _sib _tryko
    # 5.10 / 5.15 各有两代共用同一个内核版本（android12-5.10 与 android13-5.10、
    # android13-5.15 与 android14-5.15）。内核串里没有 androidNN 时 KMI 只能猜，
    # 猜错时代的 vermagic 只到 5.10 这个粒度、分辨不出来，insmod 会因符号版本
    # 不符失败。这里换另一代的 ko 再试一次。
    #
    # 不能用 bash 的数组（cands=(...)）：Android 的 sh 是 mksh，不支持 `=()`，
    # 会直接 syntax error，而 bash -n 查不出来。用两次顺序尝试代替循环。
    case "$KMI" in
        android12-5.10) _sib=android13-5.10 ;;
        android13-5.10) _sib=android12-5.10 ;;
        android13-5.15) _sib=android14-5.15 ;;
        android14-5.15) _sib=android13-5.15 ;;
        *)              _sib="" ;;
    esac

    _try_load() {
        local k="$1" o
        printf '%s
' "${base}" > "$STATE_DIR/loading" 2>/dev/null
        sync
        if [ -n "$params" ]; then
            o=$(insmod "$k" $params 2>&1)
        else
            o=$(insmod "$k" 2>&1)
        fi
        out="$o"
        mod_loaded "$base"
    }

    if _try_load "$ko"; then
        rm -f "$STATE_DIR/loading" 2>/dev/null
        dlog "[OK]   $base  ($(basename "$ko"))${params:+ $params}"
        return 0
    fi

    if [ -n "$_sib" ] && [ -f "$MODDIR/ko/$base-$_sib.ko" ]; then
        _tryko="$MODDIR/ko/$base-$_sib.ko"
        dlog "[TRY] $base: $(basename "$ko") failed, retry with $_sib"
        if _try_load "$_tryko"; then
            rm -f "$STATE_DIR/loading" 2>/dev/null
            dlog "[KMI] $base: ${KMI} mismatch, actually used $(basename "$_tryko")"
            dlog "[OK]   $base  ($(basename "$_tryko"))${params:+ $params}"
            return 0
        fi
    fi
    rm -f "$STATE_DIR/loading" 2>/dev/null
    # 把内核日志里的具体缺符号抄下来，避免用户只能看到一个笼统报错
    ko_load_error "$base"
    return 1
}

dlog "${M_LOG_LOADING}"
# lkm4ctr 有两个变体：
#   lkm4ctr-<kmi>.ko       带 vendored overlayfs
#   lkm4ctr-lite-<kmi>.ko  不带（给裁了 VFS 导出表的厂商内核）
# 先试完整版；失败且 lite 存在时回退。lite 至少保住 PID/IPC/UTS namespace，
# 也就是 Droidspaces 的硬性前提。
#
# lite 只是完整版的内部回退，不是给用户单独选的开关；所以 ko_switch 只认
# lkm4ctr 这一个键。关掉它 = 两个变体都不加载，并在日志里显著提示后果。
if ko_gate lkm4ctr ""; then
    _v=$(ko_switch_val lkm4ctr)
    [ "$_v" = "1" ] && dlog "[INFO] lkm4ctr ${M_KO_ON_SWITCH}"
    # 安装时从 /proc/kallsyms 抓到的地址（P3 第二条解析路径），没有就不传。
    # The address captured at install time (second resolution path), if any.
    _klp_param=""
    [ -s "$MODDIR/klp_addr" ] && _klp_param="klp_addr=$(cat "$MODDIR/klp_addr" 2>/dev/null)"
    load_mod lkm4ctr "$_klp_param"
    if ! mod_loaded lkm4ctr; then
        if [ -f "$MODDIR/ko/lkm4ctr-lite-$KMI.ko" ]; then
            dlog "$M_LITE_FALLBACK"
            load_mod lkm4ctr-lite ""
            if mod_loaded lkm4ctr-lite; then
                dlog "$M_LITE_OK"
            else
                dlog "$M_LITE_FAIL"
            fi
        else
            dlog "$M_LITE_ABSENT"
        fi
    fi
else
    # 用户显式关掉 lkm4ctr：尊重选择，但它是容器 namespace 的前提，
    # 后果必须在日志里说清楚（这是唯一关掉会废掉核心功能的模块）。
    [ "$(ko_switch_val lkm4ctr)" = "0" ] && dlog "[WARN] ${M_KO_LKM4CTR_WARN}"
fi
# ---------------------------------------------------------------------------
# droidspaces_core —— 仓库自有组件合并模块
#   pids / cpu / uart_guard / devtmpfs / ip6nat
#
# 组件级开关统一汇总成 component_blacklist= 参数：
#   - ko_switch 旧键 devtmpfs_lkm=0 / ip6table_nat=0 / droid_lkm_cg=0
#   - 旧文件 disable_pids / disable_cpu / disable_uart_guard
#   - 文件 $MODDIR/component_blacklist（逗号分隔组件名）
# 文件不存在且旧开关未触发时全部组件启用；组件初始化失败只降级。
# ---------------------------------------------------------------------------
_core_bl=""
_add_bl() {
    [ -n "$1" ] || return 0
    case ",$_core_bl," in
        *",$1,"*) ;;
        *) _core_bl="${_core_bl:+$_core_bl,}$1" ;;
    esac
}
[ "$(ko_switch_val devtmpfs_lkm)" = "0" ] && _add_bl devtmpfs
[ "$(ko_switch_val ip6table_nat)" = "0" ] && _add_bl ip6nat
if [ "$(ko_switch_val droid_lkm_cg)" = "0" ]; then
    _add_bl pids
    _add_bl cpu
    _add_bl uart_guard
fi
[ -e "$DSM_DIR/disable_pids" ] && _add_bl pids
[ -e "$DSM_DIR/disable_cpu" ] && _add_bl cpu
[ -e "$DSM_DIR/disable_uart_guard" ] && _add_bl uart_guard
if [ -r "$DSM_DIR/component_blacklist" ]; then
    _fbl=$(tr -d ' \t\r\n' < "$DSM_DIR/component_blacklist" 2>/dev/null)
    if [ -n "$_fbl" ]; then
        _old_ifs=$IFS
        IFS=,
        for _c in $_fbl; do _add_bl "$_c"; done
        IFS=$_old_ifs
    fi
fi
[ -n "$_core_bl" ] && dlog "[INFO] droidspaces_core component_blacklist=$_core_bl"
if ko_gate droidspaces_core ""; then
    load_mod droidspaces_core "devtmpfs_probe=2${_core_bl:+ component_blacklist=$_core_bl}"
fi
ko_gate macvlan "" && load_mod macvlan ""
# ---------------------------------------------------------------------------
# 平台判定
#
# 这里只判定一件事：有没有 Mali GPU。判据用可观测的事实（/dev/mali0 或
# mali_kbase 模块），不写死厂商名 —— 三星 Exynos、Google Tensor、海思麒麟
# 都是 Mali，走的也是同一条路。
#
# mali_nsfix 只在 Mali 平台上加载：它修的本来就是 mali_kbase 的 find_get_pid，
# 没有 Mali 的设备装上纯属浪费。
#
# vkms 不参与这个判定，见下面那段 —— 它已改成默认不加载、由用户显式开启。
# ---------------------------------------------------------------------------
GPU_HAS_MALI=0
if [ -e /dev/mali0 ] || lsmod 2>/dev/null | grep -q '^mali_kbase'; then
    GPU_HAS_MALI=1
fi

dlog "platform: mali=${GPU_HAS_MALI} renderD128=$([ -e /dev/dri/renderD128 ] && echo present || echo absent)"
dlog "$(msg "$M_ROUTE_DEFAULT" "$ROUTE" "$([ -f "$MODDIR/route" ] || msg "$M_ROUTE_DEFAULT_MARK")")"

# vkms —— 默认不加载，需要者显式开启
# ------------------------------------
# 判断依据从「有没有 render node」改成「用户要不要」。
#
# 实测（OPPO PHZ110 / MT6989 / 6.1.157）：
#   卸掉 vkms -> /dev/dri/renderD128 消失 -> GL 客户端仍然渲染成功并正常上屏
#   合成器 waylandbridge: libGLES_mali.so 已映射、/dev/mali0 fd=1、
#                        /dev/dri/renderD128 fd=0 —— 从来没打开过
#
# 也就是说 anland 在 Mali 平台上直接用 /dev/mali0，不需要 renderD128。
#
# 为什么不按平台自动判断：能观测到的事实只有「有没有 /dev/mali0」和
# 「有没有 renderD128」，而「某个第三方合成器 / 某个容器内程序是否要求
# renderD128 存在」观测不到。高通有原生节点所以本来就不会走到这里；其余
# 平台几乎都是 Mali，同样不需要。少数例外的代价是不对称的：
#
#   猜「需要」-> 多加载一个无 GPU 的虚拟设备，Mesa 落回 llvmpipe（CPU 软件
#               渲染），用户会觉得卡但看不出原因
#   猜「不需要」-> 依赖它的程序起不来，报错明确
#
# 后者更容易排查，所以默认不加载。
#
# 启用方式：在模块目录放一个空文件
#   touch /data/adb/modules/droidspaces_lkm/enable_vkms
# 然后重启设备或重启容器。
#
# vkms 依赖 drm.ko 导出的 drm_crtc_add_crc_entry。5.10 里这个符号是导出的，
# 但它属于 drm.ko 的**模块依赖**：drm 还没加载时 insmod 只会报
# "Unknown symbol"，而这里跑在 late_start，drm 未必已经就绪。所以失败后
# 重试几次。
#
# 注意卸载行为：容器运行期间 rmmod vkms，容器的 bind mount 会留下指向已删除
# inode 的节点 —— ls 看得见、open() 报 EPERM。只做「节点是否存在」判断的程序
# 会通过检查再失败。这也是不该把它做成运行时自动决策的理由。
# 用绝对路径：此处 MODDIR 还是 ${0%/*} 的相对形式，脚本被以相对路径调用时
# 会解析错；下面 L499 那处也重新赋成了绝对值，这里保持一致。
_vks=$(ko_switch_val vkms)
if [ "$_vks" = "0" ]; then
    # 显式关闭：覆盖所有路线（包括 desktop5 的强制加载）
    dlog "[SKIP] vkms ${M_KO_OFF_SWITCH} ${M_KO_OV_ROUTE}($ROUTE)"
elif [ "$_vks" = "1" ]; then
    # 显式开启：覆盖所有路线（包括 anland6/auto 的默认不加载）
    dlog "[INFO] vkms ${M_KO_ON_SWITCH} ${M_KO_OV_ROUTE}($ROUTE)"
    load_mod_retry vkms "" 6 || true
else
    case "$ROUTE" in
        anland6)
            dlog "$M_VKMS_ANLAND6"
            ;;
        desktop5)
            if [ "$GPU_HAS_MALI" = "1" ]; then
                dlog "$M_VKMS_FORCE"
                load_mod_retry vkms "" 6 || true
            else
                dlog "$M_VKMS_ADRENO"
            fi
            ;;
        *)
            # auto：沿用 enable_vkms 开关
            if [ -f "$DSM_DIR/enable_vkms" ]; then
                # 原来是 load_mod + for 1..5 重试（共 6 次）。改用统一的有界重试，
                # 次数保持一致（tries=6），日志标记不变。
                load_mod_retry vkms "" 6 || true
            else
                dlog "[SKIP] ${M_SKIP_VKMS_OFF}"
            fi
            ;;
    esac
fi

# uart_guard：串口 sysfs 属性会去锁一个可能已损坏的 tty_port mutex，
# 容器里的 udev 扫一遍 /sys/class/tty 就能把宿主打 panic。已作为
# droidspaces_core 的组件初始化，dmesg 里仍打印 [uart_guard] 行。

# mali_nsfix：把 mali_kbase 的 find_get_pid 重定向到 group leader。
# 只在 Mali 平台上加载 —— 它在 find_get_pid 这个热点函数上挂 kprobe，
# 没有 mali_kbase 的设备装上纯属浪费。
# 它在 GPU context 创建路径上，失败不影响容器本身。
if [ "$GPU_HAS_MALI" = "1" ]; then
    _ms=$(ko_switch_val mali_nsfix)
    case "$ROUTE" in
        desktop5)
            # desktop5 默认不装 mali_nsfix；ko_switch=1 时用户显式要求覆盖
            if [ "$_ms" = "0" ]; then
                dlog "[SKIP] mali_nsfix ${M_KO_OFF_SWITCH}"
            elif [ "$_ms" = "1" ]; then
                dlog "[INFO] mali_nsfix ${M_KO_ON_SWITCH} ${M_KO_OV_ROUTE}(desktop5)"
                load_mod mali_nsfix ""
            else
                dlog "$M_MALI_NS_FIX"
            fi
            ;;
        *)
            if [ "$_ms" = "0" ]; then
                dlog "[SKIP] mali_nsfix ${M_KO_OFF_SWITCH}"
            elif [ -f "$MODDIR/disable_mali" ]; then
                dlog "[SKIP] ${M_SKIP_MALI_DISABLE}"
            elif [ -f "$MODDIR/mali_nsfix_dryrun" ]; then
                # 干跑：模块留在内核里但不挂钩，用来在没验证过的设备上先回答
                # 「这里能不能生效」。判据看 nshf_active / nshf_probe_ok /
                # nshf_layout_valid，见 src/mali_nsfix/README.md。
                if load_mod mali_nsfix "nshf_activate=0"; then
                    dlog "[INFO] mali_nsfix dry-run: ${M_MALI_DRYRUN_OK}"
                fi
            else
                load_mod mali_nsfix ""
            fi
            ;;
    esac
else
    dlog "[SKIP] ${M_SKIP_MALI}"
fi

# mali_nsfix 的状态面：armed / 干跑 / 探针可用性 / 绑定的驱动。
# 只报事实，不替用户下结论。
if mod_loaded mali_nsfix; then
    _ns_act=$(cat /sys/module/mali_nsfix/parameters/nshf_active 2>/dev/null)
    _ns_probe=$(cat /sys/module/mali_nsfix/parameters/nshf_probe_ok 2>/dev/null)
    _ns_drv=$(cat /sys/module/mali_nsfix/parameters/nshf_driver 2>/dev/null)
    case "$_ns_act" in
        1) dlog "[OK]   mali_nsfix armed (driver=${_ns_drv:-?})" ;;
        *) dlog "[WARN] mali_nsfix loaded, not armed ${M_MALI_NOT_ARMED} (probe_ok=${_ns_probe:-?}, driver=${_ns_drv:-?})" ;;
    esac
else
    dlog "[--]   mali_nsfix not loaded"
fi

# 注意：这里**不清零**开机计数器。
# service.sh 只代表"模块加载流程跑完"，不代表系统能正常起来 —— 加载成功后
# 卡死的情况真实发生过。清零交给 boot-completed.sh，那是 Android 真正启动
# 完成的信号。

dlog "--- lsmod ---"
lsmod 2>/dev/null | grep -E '^(lkm4ctr|droidspaces_core|macvlan|vkms|mali_nsfix)' | while read -r _l; do dlog "  $_l"; done

dlog "${M_LOG_CAPS}"
unshare -pf true 2>/dev/null \
    && dlog "[OK] PID namespace" \
    || dlog "[FAIL] PID namespace"
unshare -i true 2>/dev/null \
    && dlog "[OK] IPC namespace" \
    || dlog "[FAIL] IPC namespace"
grep -q devtmpfs /proc/filesystems 2>/dev/null \
    && dlog "[OK] devtmpfs" \
    || dlog "[--] ${M_CAP_DEVTMPFS_NO}"
mod_loaded droidspaces_core \
    && dlog "[OK] pids + cpu.max emulation" \
    || dlog "[--] pids / cpu.max emulation not loaded"

# /dev/dri/renderD128 的状态。
#
# 不能说「缺失 = 有问题」：vkms 现在默认不加载，Mali 平台又不需要它，所以
# absent 是正常状态。只在用户显式开了 enable_vkms 却没拿到节点时才算失败。
if [ -e /dev/dri/renderD128 ]; then
    dlog "[OK] /dev/dri/renderD128"
elif [ -f "$DSM_DIR/enable_vkms" ]; then
    dlog "[FAIL] /dev/dri/renderD128 ${M_CAP_VKMS_NO} (enable_vkms is set)"
else
    dlog "[--] /dev/dri/renderD128 absent (vkms off by default, not required on Mali)"
fi

# ---------------------------------------------------------------------------
# 后台快照守卫
#
# 卡开机是"没有 panic 的卡死"：pstore 里什么都不会有，重启后 dmesg 也被冲掉。
# 唯一能留下现场的办法是**在卡死之前**就把状态反复落盘。
#
# 这个后台循环跑 10 分钟（40 次 × 15 秒），每次把
#   uptime / 负载 / 我们模块的引用计数 / dmesg 尾部
# 写进 snapshot.txt 并 sync。真卡死时，最后一份 snapshot.txt 就是现场。
#
# sync 每次都要做：不 sync 的话数据可能还在 page cache 里，
# 卡死重启就丢了。
#
# 上一次启动的快照在 post-fs-data.sh 里已经被复制成 prev-boot.txt，
# 所以这里直接覆盖 snapshot.txt。
# ---------------------------------------------------------------------------
snapshot_once() {
    {
        printf '=== %s ===\n' "$(date '+%m-%d %H:%M:%S')"
        printf -- '-- uptime: %s\n' "$(cut -d' ' -f1 /proc/uptime 2>/dev/null)"
        printf -- '-- load  : %s\n' "$(cut -d' ' -f1-3 /proc/loadavg 2>/dev/null)"
        printf -- '%s\n' "$M_DOC_MOD"
        grep -E '^(lkm4ctr|droidspaces_core|macvlan|vkms|mali_nsfix) ' \
            /proc/modules 2>/dev/null \
            | awk '{printf "   %-16s ref=%-4s size=%s\n", $1, $3, $2}'
        printf -- '%s\n' "$(msg "$M_DOC_R128" "$([ -e /dev/dri/renderD128 ] && msg "$M_DOC_YES" || msg "$M_DOC_NO")")"
        printf -- '%s\n' "$M_DOC_DMESG"
        dmesg 2>/dev/null | tail -40

        #
        # 自家日志单独再放一份：dmesg 尾部很容易被充电/蓝牙/CCCI 刷屏挤满，
        # 真正要看的"service.sh 走到哪一步"反而被冲掉。快照自带这一段，
        # 事后只看 hang-report.txt 一个文件就够。
        printf -- '%s\n' "$M_DOC_MLOG"
        tail -30 "$LOG" 2>/dev/null
    } > "$SNAP.tmp" 2>/dev/null
    mv -f "$SNAP.tmp" "$SNAP" 2>/dev/null
    sync
}

snapshot_watchdog() {
    local i=0
    snapshot_once
    while [ "$i" -lt 40 ]; do
        sleep 15
        i=$((i + 1))
        snapshot_once
    done
}

# 立刻做一份"加载完成时"的快照（在后台跑，不挡退出）
( snapshot_watchdog ) >/dev/null 2>&1 &

dlog "${M_LOG_DONE}${M_LOG_DONE_HINT}"
exit 0
