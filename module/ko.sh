#!/system/bin/sh
# ko.sh - .ko 的 vermagic 读取与安装期重写（service.sh / customize.sh 共用）
#
# 单二进制支柱 3：加载前把 .ko 的 vermagic 改成正在运行的内核期望的串。
# .modinfo 里是 "vermagic=<release> <flags> aarch64" 这样的 NUL 结尾字符串，
# 字段长度固定，所以只能原地等长（或更短）替换；目标串更长就放弃，
# 由调用方回退到"每 KMI 一产物"，绝不半写。
#
# 只改传进来的那个文件，失败一律非 0。modversions 由打包期去掉（见
# tools/rewrite_ko.py --drop-versions），这里只管 vermagic。

# dsl_ko_vermagic <ko>：输出完整 vermagic（不含 "vermagic="），失败非 0。
dsl_ko_vermagic() {
    local off
    off=$(LC_ALL=C grep -abo -m1 'vermagic=' "$1" 2>/dev/null | cut -d: -f1)
    [ -n "$off" ] || return 1
    dd if="$1" bs=1 skip=$((off + 9)) count=128 2>/dev/null | tr '\0' '\n' | head -1
}

# dsl_ko_vermagic_want <ko> [release]：本机内核期望的完整 vermagic。
# release 默认 uname -r；flags 段照抄 .ko 自己的（SMP/preempt/mod_unload/
# modversions/aarch64 由内核配置决定，同一 KMI 家族里不会变）。
dsl_ko_vermagic_want() {
    local vm rel
    rel=${2:-$(uname -r)}
    vm=$(dsl_ko_vermagic "$1") || return 1
    case "$vm" in
        *" "*) printf '%s %s\n' "$rel" "${vm#* }" ;;
        *)     printf '%s\n' "$rel" ;;
    esac
}

# dsl_ko_vermagic_patch <ko> [release]：原地重写。
# 0 = 已经是目标值或改写成功；非 0 = 读不到、放不下或写后校验失败。
dsl_ko_vermagic_patch() {
    local ko="$1" old new off
    old=$(dsl_ko_vermagic "$ko") || return 1
    new=$(dsl_ko_vermagic_want "$ko" "${2:-}") || return 1
    [ "$old" = "$new" ] && return 0
    [ ${#new} -le ${#old} ] || return 1
    off=$(LC_ALL=C grep -abo -m1 'vermagic=' "$ko" 2>/dev/null | cut -d: -f1)
    [ -n "$off" ] || return 1
    printf '%s' "$new" | dd of="$ko" bs=1 seek=$((off + 9)) conv=notrunc 2>/dev/null || return 1
    # 用 NUL 填掉旧串剩下的部分（含原来的终止符），字段总长不变。
    dd if=/dev/zero of="$ko" bs=1 seek=$((off + 9 + ${#new})) \
        count=$(( ${#old} - ${#new} + 1 )) conv=notrunc 2>/dev/null || return 1
    [ "$(dsl_ko_vermagic "$ko")" = "$new" ]
}
