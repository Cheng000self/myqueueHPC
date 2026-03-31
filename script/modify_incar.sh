#!/bin/bash

: '
函数的使用：
modify_incar mod/add/del/mod_add "NAME" "VLUE" "INCAR_FILENAME"

返回代码：
 - 0 : 正确执行
 - 1, 2, 3 : 未提供功能参数; 未提供参数名称; 文件不存在;
 - 4 : 不支持的操作类型
 - 5 : mod -> 参数不存在
 - 6 : add -> 已经存在了参数
 - 7 : del -> 不存在参数

'
: '
INCAR文件示例：
ENCUT  =  500                                      
NELM   =  100; #maximum of electronic step         
EDIFF  = 1E-5                           
LREAL  = Auto                          
EDIFFG = -1E-2                                   
NSW    = 600  # number of ioinc step              
IBRION =  2  # optimization                        
ISIF   =  2                                        
ISMEAR =0                                         
SIGMA  = 0.2                                       
#ISYM=0                   
LCHARG=F
LWAVE=F

INCAR文件的特点
- 1. [参数名字] = [参数值] 
- 2. # 是注释
- 3. ; 是参数分隔   例如: ENCUT=500;NELM=100;EDIFF=1E-5;  
'

: ' 
函数的调用：source modify_incar.sh
modify_incar函数的功能
参数
	-i : 读取INCAR文件名字，默认是"INCAR"。 例如 -i "INCAR_ex"; -i "~/bin/INCAR"

- mod: 是修改INCAR文件中的参数内容, 如果不存在指定的参数就返回错误。命令示例：modify_incar mod LWAVE F
- add: 在INCAR文件中添加参数，添加的参数是占据一行。如果已经存在了蚕食就返回错误。命令示例：modify_incar mod LREAL "Auto" 
- del: 在INCAR文件中删除指定的参数，可以删除多个参数，例如：modify_incar del LWAVE LCHARG ISMEAR 。如果没有参数就返回警告，正确执行。
- mod_add: 这个功能是先执行mod的功能去修改INCAR文件中的参数，如果不存在指定的参数就执行add的功能在INCAR文件中添加指定的参数。命令示例：modify_incar mod_add LWAVE ".True."
'

#=================================== 修改INCAR参数的通用函数 ==================================
modify_incar() {
    # 确定系统类型以兼容不同sed版本
    case "$(uname -s)" in
        Darwin)  SED_INPLACE=(-i "") ;;  # macOS处理
        *)       SED_INPLACE=(-i)    ;;  # Linux及其他系统
    esac

    # 参数校验和初始化
    local action=$1  # 功能（必填）
    local param_name=$2  # 参数名称
    local param_value=$3  # 参数值
    local incar_file=${4:-"INCAR"}  # 文件名（可选，默认为INCAR）
    local exit_code=0

    # 基础校验
    [[ -z "$action" ]] && { echo "错误: 未提供功能参数" >&2; return 1; }
    [[ -z "$param_name" ]] && { echo "错误: 未提供参数名称" >&2; return 2; }
    [[ ! -f "$incar_file" ]] && { echo "错误: $incar_file 文件不存在" >&2; return 3; }

    # 主逻辑分支
    case "$action" in
        "mod")   _modify_existing_param ;;
        "add")   _add_new_param ;;
        "del")   _delete_param ;;
        "mod_add")  _modify_or_add_param ;;
        *)          echo "错误: 不支持的操作类型 $action" >&2; return 4 ;;
    esac

    return $exit_code
}

#=================================== 内部工具函数 ============================================
# 核心修改函数（保留缩进格式）
_modify_existing_param() {
    if grep -q "^[[:space:]]*$param_name[[:space:]]*=" "$incar_file"; then
        local indent=$(grep "^[[:space:]]*$param_name[[:space:]]*=" "$incar_file" | sed 's/[^[:space:]].*//')
        sed "${SED_INPLACE[@]}" "s/^[[:space:]]*$param_name[[:space:]]*=.*/$indent$param_name = $param_value/" "$incar_file"
        echo "已修改参数: $param_name = $param_value"
    else
        echo "警告: $param_name 不存在于 $incar_file" >&2
        exit_code=5
    fi
}

# 添加新参数（正确处理换行符）
_add_new_param() {
    if grep -q "^[[:space:]]*$param_name[[:space:]]*=" "$incar_file"; then
        echo "警告: $param_name 已存在于 $incar_file" >&2
        exit_code=6
    else
        # 检查文件末尾是否有换行符
        if [[ -s "$incar_file" ]] && [[ $(tail -c1 "$incar_file" | wc -l) -eq 0 ]]; then
            # 文件末尾没有换行符，先添加一个换行符
            echo "" >> "$incar_file"
        fi
        # 追加新参数
        echo "$param_name = $param_value" >> "$incar_file"
        echo "已添加参数: $param_name = $param_value"
    fi
}

# 删除参数
_delete_param() {
    if grep -q "^[[:space:]]*$param_name[[:space:]]*=" "$incar_file"; then
        sed "${SED_INPLACE[@]}" "/^[[:space:]]*$param_name[[:space:]]*=/d" "$incar_file"
        echo "已删除参数: $param_name"
    else
        echo "警告: $param_name 不存在于 $incar_file" >&2
        exit_code=7
    fi
}

# 修改或添加参数
_modify_or_add_param() {
    if grep -q "^[[:space:]]*$param_name[[:space:]]*=" "$incar_file"; then
        _modify_existing_param
    else
        _add_new_param
    fi
}