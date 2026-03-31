#!/bin/bash
mod_kg() {
  local filename="KPOINTS" # 默认 KPOINTS 文件名
  local new_kpoints_data=""

  # 解析参数
  while [[ "$#" -gt 0 ]]; do
    case "$1" in
      -k)
        if [[ -n "$2" && ! "$2" =~ ^- ]]; then # 确保 -k 后面有文件名且不是另一个选项
          filename="$2"
          shift # 消耗文件名参数
        else
          echo "错误: -k 选项需要一个文件名。"
          return 1
        fi
        ;;
      *)
        # 收集剩余的非选项参数作为新的 KPOINTS 数据
        new_kpoints_data="$1"
        ;;
    esac
    shift # 消耗当前参数
  done

  # 检查 KPOINTS 数据是否提供
  if [[ -z "$new_kpoints_data" ]]; then
    echo "使用方法: mod_kg [-k <文件名>] \"新的KPOINTS数据\""
    echo "示例: mod_kg \"5 5 1\""
    echo "示例: mod_kg -k KPOINTS_2 \"1 1 1\""
    return 1
  fi

  # 检查文件是否存在
  if [[ ! -f "$filename" ]]; then
    echo "错误: 文件 '$filename' 不存在。"
    return 1
  fi

  # 使用 sed 命令修改第四行
  # '4c' 命令表示改变第四行 (change line 4)
  # "$new_kpoints_data" 是要替换的新内容
  sed -i "4c $new_kpoints_data" "$filename"

  echo "文件 '$filename' 的第四行已成功修改为: $new_kpoints_data"
}