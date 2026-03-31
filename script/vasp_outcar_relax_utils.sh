#!/usr/bin/env bash
#
# 用途：
#   1. 作为函数库被其他脚本 source
#   2. 也可以直接执行，对指定 OUTCAR 做判断
#
# 返回码约定（主函数 vasp_outcar_relax_status）：
#   0 -> 是结构优化 OUTCAR，且已经收敛，并向标准输出打印能量值
#   1 -> 是结构优化 OUTCAR，但没有收敛
#   2 -> 已收敛，但没有提取到能量值
#   3 -> 不是结构优化 OUTCAR
#   说明：如果文件不存在，会向 stderr 打印错误，并返回 1
#
# 说明：
#   - 这里将“结构优化”定义为：NSW > 0 且 IBRION 属于 1/2/3。
#     这对应 VASP 中常见的离子弛豫/结构优化算法。
#   - IBRION=5/6/7/8 一般用于振动/声子相关计算，不视为结构优化。
#   - 收敛判据采用 OUTCAR 中的官方结束语：
#       reached required accuracy - stopping structural energy minimisation
#   - 能量优先提取最后一个 "free  energy   TOTEN"；
#     若 TOTEN 未找到，则回退到最后一个 "energy(sigma->0)"。


# 读取 OUTCAR 中某个标签最后一次出现的值。
# 例如：
#   vasp_outcar_get_last_tag_value OUTCAR IBRION
#   vasp_outcar_get_last_tag_value OUTCAR NSW
vasp_outcar_get_last_tag_value() {
    local outcar="$1"
    local tag="$2"

    [[ -f "$outcar" ]] || return 1

    awk -v tag="$tag" '
        $1 == tag && $2 == "=" {
            value = $3
        }
        END {
            if (value != "") {
                print value
                exit 0
            }
            exit 1
        }
    ' "$outcar"
}


# 判断是否为结构优化 OUTCAR。
# 规则：
#   - NSW 必须大于 0
#   - IBRION 必须是 1/2/3
vasp_outcar_is_relax_outcar() {
    local outcar="$1"
    local ibrion nsw

    [[ -f "$outcar" ]] || return 1

    ibrion="$(vasp_outcar_get_last_tag_value "$outcar" "IBRION" 2>/dev/null)" || return 1
    nsw="$(vasp_outcar_get_last_tag_value "$outcar" "NSW" 2>/dev/null)" || return 1

    case "$ibrion" in
        1|2|3)
            ;;
        *)
            return 1
            ;;
    esac

    [[ "$nsw" =~ ^[0-9]+$ ]] || return 1
    (( nsw > 0 )) || return 1

    return 0
}


# 判断结构优化是否已经收敛。
# 这里只认结构优化的标准结束语，避免把“电子步收敛”误判成“结构优化收敛”。
vasp_outcar_relax_is_converged() {
    local outcar="$1"

    [[ -f "$outcar" ]] || return 1

    grep -Fq "reached required accuracy - stopping structural energy minimisation" "$outcar"
}


# 提取结构优化收敛时的最终能量。
# 提取策略：
#   1. 从文件开头向后扫描
#   2. 不断更新最近一次出现的 TOTEN 和 energy(sigma->0)
#   3. 一旦遇到结构优化收敛语句，立刻输出当前保存的最后一个能量
#   4. 优先输出 TOTEN；若 TOTEN 没有，再回退到 energy(sigma->0)
#
# 返回码：
#   0 -> 成功输出能量
#   1 -> 没有发现结构优化收敛语句
#   2 -> 发现收敛语句，但没有找到能量
vasp_outcar_get_relax_final_energy() {
    local outcar="$1"

    [[ -f "$outcar" ]] || return 1

    awk '
        BEGIN {
            toten = ""
            sigma0 = ""
            converged = 0
        }

        match($0, /TOTEN[[:space:]]*=[[:space:]]*([-+0-9.Ee]+)/, m) {
            toten = m[1]
        }

        match($0, /energy\(sigma->0\)[[:space:]]*=[[:space:]]*([-+0-9.Ee]+)/, m) {
            sigma0 = m[1]
        }

        index($0, "reached required accuracy - stopping structural energy minimisation") {
            converged = 1

            if (toten != "") {
                print toten
                exit 0
            }

            if (sigma0 != "") {
                print sigma0
                exit 0
            }

            exit 2
        }

        END {
            if (!converged) {
                exit 1
            }
        }
    ' "$outcar"
}


# 主函数：
#   判断 OUTCAR 是否为结构优化、是否收敛、以及输出收敛能量
#
# 用法：
#   energy="$(vasp_outcar_relax_status OUTCAR)"
#   rc=$?
#
# 返回值说明：
#   0 -> 已收敛，且 stdout 输出能量值
#   1 -> 是结构优化，但没有收敛
#   2 -> 已收敛，但没有提取到能量
#   3 -> 不是结构优化 OUTCAR
vasp_outcar_relax_status() {
    local outcar="${1:-OUTCAR}"
    local energy
    local energy_rc

    [[ -f "$outcar" ]] || {
        echo "错误：找不到 OUTCAR 文件: $outcar" >&2
        return 1
    }

    if ! vasp_outcar_is_relax_outcar "$outcar"; then
        return 3
    fi

    if ! vasp_outcar_relax_is_converged "$outcar"; then
        return 1
    fi

    energy="$(vasp_outcar_get_relax_final_energy "$outcar")"
    energy_rc=$?

    if [[ $energy_rc -eq 0 ]]; then
        printf '%s\n' "$energy"
        return 0
    fi

    if [[ $energy_rc -eq 2 ]]; then
        return 2
    fi

    return 2
}


# 将返回码转成可读文本，方便脚本外层打印日志。
vasp_outcar_relax_status_text() {
    local rc="$1"

    case "$rc" in
        0) printf '%s\n' "结构优化已收敛，并成功提取到能量" ;;
        1) printf '%s\n' "结构优化未收敛" ;;
        2) printf '%s\n' "结构优化已收敛，但没有提取到能量" ;;
        3) printf '%s\n' "该 OUTCAR 不是结构优化任务" ;;
        *) printf '%s\n' "未知返回码: $rc" ;;
    esac
}


# 直接执行本脚本时，提供一个简单的命令行入口。
if [[ "${BASH_SOURCE[0]}" == "$0" ]]; then
    outcar="${1:-OUTCAR}"
    energy="$(vasp_outcar_relax_status "$outcar")"
    rc=$?

    if [[ $rc -eq 0 ]]; then
        printf '收敛能量: %s eV\n' "$energy"
        exit 0
    fi

    printf '%s\n' "$(vasp_outcar_relax_status_text "$rc")" >&2
    exit "$rc"
fi
