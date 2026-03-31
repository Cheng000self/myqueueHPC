#!/bin/bash

# ===== 1. 容器环境检查 =====
if [ -f /.dockerenv ]; then 
    echo "✅ 当前在Docker容器中"
else 
    echo "❌ 错误：当前不在Docker容器中，请通过 Docker 启动本脚本！" >&2
    exit 1
fi

# ===== 2. 检查传入的变量 =====
MISSING_VARS=""
[ -z "$MYQUEUE_GPUS" ]    && MISSING_VARS="${MISSING_VARS} MYQUEUE_GPUS"
[ -z "$MYQUEUE_CPUS" ]    && MISSING_VARS="${MISSING_VARS} MYQUEUE_CPUS"
[ -z "$MYQUEUE_WORKDIR" ] && MISSING_VARS="${MISSING_VARS} MYQUEUE_WORKDIR"
[ -z "$MYQUEUE_BIN_DIR" ] && MISSING_VARS="${MISSING_VARS} MYQUEUE_BIN_DIR"

if [ -n "${MISSING_VARS}" ]; then
    echo "❌ 容器内部错误：缺少以下环境变量:${MISSING_VARS}" >&2
    exit 1
fi

# ===== 3. 初始化计算参数 =====
GPU="$MYQUEUE_GPUS"
CPU="$MYQUEUE_CPUS"
# 统计GPU数量
GPU_NUM=$(echo "$GPU" | tr ',' '\n' | wc -l)
# 沿用宿主机映射的OMP_NUM_THREADS，未设置则默认为1
export OMP_NUM_THREADS="${OMP_NUM_THREADS:-1}"

# ===== 4. 切换到工作目录 =====
cd "$MYQUEUE_WORKDIR" || { echo "❌ 错误: 无法切换到目录 $MYQUEUE_WORKDIR" >&2; exit 1; }

echo "----------------------------------------"
echo "工作目录: $(pwd)"
echo "分配GPU:  $GPU (共 $GPU_NUM 张)"
echo "分配CPU:  $CPU"
echo "OMP线程:  $OMP_NUM_THREADS"
echo "----------------------------------------"

# ===== 5. 加载外部工具脚本 =====
source "$MYQUEUE_BIN_DIR/script/mod_kg.sh" || { echo "❌ 错误: 无法 source mod_kg.sh" >&2; exit 1; }
source "$MYQUEUE_BIN_DIR/script/modify_incar.sh" || { echo "❌ 错误: 无法 source modify_incar.sh" >&2; exit 1; }

# 如果设置了NSIM，则修改INCAR
if [[ -n "$NSIM" ]]; then
    modify_incar mod_add "NSIM" "$NSIM"
fi

# ===== 6. 环境变量配置 =====
export NVHPC_DIR="/Ubuntu22/nvidia/hpc_sdk/Linux_x86_64/23.9"
export PATH="$NVHPC_DIR/compilers/bin:$PATH"
export PATH="$NVHPC_DIR/comm_libs/mpi/bin:$PATH"
export LD_LIBRARY_PATH="$NVHPC_DIR/compilers/extras/qd/lib:$LD_LIBRARY_PATH"

source /Ubuntu22/intel/mkl/2024.1/env/vars.sh
export LD_LIBRARY_PATH=/Ubuntu22/hdf5/hdf5-1.12.3-nvhpc-parallel/lib:$LD_LIBRARY_PATH
export LD_LIBRARY_PATH=/Ubuntu22/wannier90/3.1.0.nv/lib:$LD_LIBRARY_PATH

vaspkit_cmd="/Ubuntu22/vaspkit/vaspkit.1.5.1/bin/vaspkit"
VASPPATH="/Ubuntu22/vasp/normal.i.h.w/bin"

# 定义K点判断函数
kp() { 
    [[ ! -f "KPOINTS" || -z "$1" ]] && return 2
    [[ ! $(sed -n '3p' KPOINTS) =~ ^G ]] && return 3
    read -r s1 s2 s3 <<< "$(sed -n '4p' KPOINTS)"
    read -r p1 p2 p3 <<< "$1"
    [[ "$s1 $s2 $s3" == "$p1 $p2 $p3" ]] && return 0 || return 1
}

if kp "1 1 1"; then 
    echo "🎯 检测到 KPOINTS 网格为 1 1 1, 使用 vasp_gam"
    vaspgpu="$VASPPATH/vasp_gam"
else
    echo "🎯 使用标准版本 vasp_std"
    vaspgpu="$VASPPATH/vasp_std"
fi

echo "mpirun命令： $(which mpirun)"

# ===== 7. 执行第一次 VASP 计算 =====
START_TS=$(date +%s)
echo "🚀 开始时间: $(date '+%Y-%m-%d %H:%M:%S')"

# 将 VASP 运行命令封装为一个可重用的变量或直接运行
CUDA_VISIBLE_DEVICES="$GPU" mpirun -np "$GPU_NUM" --bind-to core --cpu-set "$CPU" "$vaspgpu" > stdout
re=$?

END_TS=$(date +%s)
echo "🛑 结束时间: $(date '+%Y-%m-%d %H:%M:%S')"

DURATION=$((END_TS - START_TS))
H=$((DURATION / 3600))
M=$(( (DURATION % 3600) / 60 ))
S=$((DURATION % 60))
printf "\n⏱️ VASP任务耗时: %02d:%02d:%02d (%d 秒)\n\n" "$H" "$M" "$S" "$DURATION" | tee -a stdout

# ===== 8. 错误检查与自动重启逻辑 =====
if [ $re -ne 0 ]; then
    echo "⚠️ 警告：VASP计算非正常退出 (返回值: $re)，进入错误分析阶段..." | tee -a stdout 
    
    if grep -q "please rerun with smaller EDIFF, or copy CONTCAR" stdout; then
        echo "🔍 发现电子步不收敛关键字，准备使用 IBRION=1 重新计算..."
        
        # 将复杂的单行命令拆分为多行，提高可读性并确保每一步都成功
        if cp POSCAR POSCAR_O && \
           cp OUTCAR OUTCAR_small && \
           cp CONTCAR POSCAR && \
           rm -f CONTCAR OUTCAR && \
           modify_incar mod_add IBRION 1; then
            
            echo "✅ 文件备份及 INCAR 修改完成，开始第二次计算..."
            
            CUDA_VISIBLE_DEVICES="$GPU" mpirun -np "$GPU_NUM" --bind-to core --cpu-set "$CPU" "$vaspgpu" > stdout
            ret=$?
            
            if [[ $ret -eq 0 ]]; then
                echo "🎉 第二次 VASP 计算成功完成！"
            else
                echo "❌ 错误: 第二次 VASP 计算仍失败 (返回值: $ret)" >&2
                exit $ret
            fi
        else
            echo "❌ 错误: 文件替换或 INCAR 修改失败，无法进行二次计算！" >&2
            exit 1
        fi
    else
        echo "❌ 错误: 未发现已知可恢复的关键字，脚本终止。"
        exit $re
    fi
else
    echo "🎉 VASP 计算成功完成  !!"
fi