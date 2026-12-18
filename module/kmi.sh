#!/system/bin/sh
# kmi.sh - KMI 标签推导（service.sh 与 customize.sh 共用）
#
# 同一个内核必须得到同一个标签：安装器用它选 lkm/ 候选并试加载，
# 开机时 service.sh 用同一份逻辑从 ko/ 里选模块。两份实现分叉时会出现
# "安装时说 android14-6.1、开机却按 android13-5.10 加载"这种谁也不报错的
# 错配，所以逻辑只留在这里一份。
#
# dsl_detect_kmi：stdout 输出一行 KMI 标签（例如 android14-6.1），
# 识别失败输出空行。KREL 环境变量可覆盖（service.sh 已算过时直接复用，
# 省一次 uname）。

dsl_detect_kmi() {
    _dsl_krel="${KREL:-$(uname -r)}"
    _dsl_kmi=""

    for _dsl_tag in android12-5.10 android13-5.10 android13-5.15 android14-5.15 \
                    android14-6.1 android15-6.6 android16-6.12 android17-6.18; do
        case "$_dsl_krel" in
            *"${_dsl_tag%-*}"*"-${_dsl_tag#*-}"*|*"-$_dsl_tag"*) _dsl_kmi="$_dsl_tag"; break ;;
        esac
    done

    # 识别失败时不要放弃，也不要把系统属性当第一依据。
    #
    # 内核主版本才是硬约束：6.1 只可能是 android14，6.6 只可能是 android15。
    # 有些 ROM 会伪造 ro.build.version.release（本机实测报 17、sdk 37，而内核是
    # 6.1），拿属性当主依据会推出 android17-6.1 这种根本不存在的组合。
    #
    # 所以先用内核版本定候选，只有 5.10（12 或 13）、5.15（13 或 14）这种真的
    # 有两代共用的才用属性消歧。
    if [ -z "$_dsl_kmi" ]; then
        _dsl_major=$(echo "$_dsl_krel" | grep -oE '^[0-9]+[.][0-9]+' | head -1)
        _dsl_android=$(echo "$_dsl_krel" | grep -oE 'android[0-9]+' | head -1)

        if [ -z "$_dsl_android" ]; then
            case "$_dsl_major" in
                5.10) _dsl_android="android12 android13" ;;
                5.15) _dsl_android="android13 android14" ;;
                6.1)  _dsl_android="android14" ;;
                6.6)  _dsl_android="android15" ;;
                6.12) _dsl_android="android16" ;;
                6.18) _dsl_android="android17" ;;
                *)    _dsl_android="" ;;
            esac

            # 有多个候选时才看系统属性；取不到就保持第一个（较老的那一代）
            if [ "$(echo $_dsl_android | wc -w)" -gt 1 ]; then
                # 判代际要用**出厂** API level，不能用 ro.build.version.release。
                #
                # release 会跟着 OTA 升级走，而 KMI 固定在设备出厂那一代。
                # 典型故障：一台 android13-5.15 的设备升到 Android 16 之后，
                # release=16，映射出来的 android16 在候选集 {android13,android14}
                # 里根本不存在，于是一路匹配失败。
                #
                # ro.board.first_api_level 是出厂 API level，OTA 不会改它。
                _dsl_api=$(getprop ro.board.first_api_level 2>/dev/null | grep -oE "^[0-9]+")
                [ -z "$_dsl_api" ] && _dsl_api=$(getprop ro.product.first_api_level 2>/dev/null | grep -oE "^[0-9]+")
                case "$_dsl_api" in
                    31|32) _dsl_pick=android12 ;;
                    33)    _dsl_pick=android13 ;;
                    34)    _dsl_pick=android14 ;;
                    35)    _dsl_pick=android15 ;;
                    36)    _dsl_pick=android16 ;;
                    37)    _dsl_pick=android17 ;;
                    # 厂商有时把 first_api_level 写成 YYYYMM，按 2009 偏移折算
                    [0-9][0-9][0-9][0-9][0-9][0-9])
                        _dsl_pick="android$(( ${_dsl_api:0:4} - 2009 ))" ;;
                    *)     _dsl_pick="" ;;
                esac
                # 拿不到出厂 level 时才退回 release/sdk —— 它们会漂，但比没有强
                if [ -z "$_dsl_pick" ]; then
                    _dsl_rel=$(getprop ro.build.version.release 2>/dev/null | grep -oE "^[0-9]+")
                    [ -z "$_dsl_rel" ] && _dsl_rel=$(getprop ro.build.version.sdk 2>/dev/null)
                    case "$_dsl_rel" in
                        31|32|12) _dsl_pick=android12 ;;
                        33|13)    _dsl_pick=android13 ;;
                        34|14)    _dsl_pick=android14 ;;
                        35|15)    _dsl_pick=android15 ;;
                        36|16)    _dsl_pick=android16 ;;
                        37|17)    _dsl_pick=android17 ;;
                        *)        _dsl_pick="" ;;
                    esac
                fi
                # 只接受候选集里有的那一代
                for _dsl_c in $_dsl_android; do
                    [ "$_dsl_c" = "$_dsl_pick" ] && { _dsl_android="$_dsl_pick"; break; }
                done
            fi
            _dsl_android=$(echo "$_dsl_android" | cut -d" " -f1)
        fi
        [ -n "$_dsl_android" ] && [ -n "$_dsl_major" ] && _dsl_kmi="$_dsl_android-$_dsl_major"
    fi

    echo "$_dsl_kmi"
}
