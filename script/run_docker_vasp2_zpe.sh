#!/usr/bin/env bash

# =========================================================================
# 一体化 VASP 容器作业脚本 (MyQueue 专用)
# 
# 机制说明：
# 本脚本同时处理宿主机逻辑和 Docker 容器内逻辑。
# 当你在计算节点执行 myqueue sb script/run_docker_vasp.sh 时：
# 1. 宿主机会跳过容器部分，拉起 Docker 环境，并将此脚本的绝对路径挂载过去。
# 2. Docker 启动后，会在容器内部携带 --inside-docker 参数重新调用它自己。
# 3. 此时进入容器内逻辑分支，正式调用 mpirun 运算 VASP。
# =========================================================================

# 获取当前脚本自己的绝对物理路径，确保容器内外路径完全一致
SCRIPT_ABS_PATH="$(readlink -f "$0")"

# -------------------------------------------------------------------------
# 【阶段 A】 位于 Docker 容器内部时的实际 VASP 运算执行区
# -------------------------------------------------------------------------
if [[ "$1" == "--inside-docker" ]] || [[ -f /.dockerenv ]]; then
    # 容器环境执行部分开始
    echo "✅ 成功进入 Docker 容器内，开始 VASP 初始化与计算..."

    # 1. 检查环境变量
    MISSING_VARS=""
    [ -z "$MYQUEUE_GPUS" ]    && MISSING_VARS="${MISSING_VARS} MYQUEUE_GPUS"
    [ -z "$MYQUEUE_CPUS" ]    && MISSING_VARS="${MISSING_VARS} MYQUEUE_CPUS"
    [ -z "$MYQUEUE_WORKDIR" ] && MISSING_VARS="${MISSING_VARS} MYQUEUE_WORKDIR"
    [ -z "$MYQUEUE_BIN_DIR" ] && MISSING_VARS="${MISSING_VARS} MYQUEUE_BIN_DIR"

    if [ -n "${MISSING_VARS}" ]; then
        echo "❌ 容器内部错误：缺少以下环境变量:${MISSING_VARS}" >&2
        exit 1
    fi

    # 2. 初始化计算参数
    GPU="$MYQUEUE_GPUS"
    CPU="$MYQUEUE_CPUS"
    GPU_NUM=$(echo "$GPU" | tr ',' '\n' | wc -l)
    export OMP_NUM_THREADS="${OMP_NUM_THREADS:-1}"

    # 3. 切换到工作目录
    cd "$MYQUEUE_WORKDIR" || { echo "❌ 错误: 无法切换工作目录" >&2; exit 1; }

    echo "----------------------------------------"
    echo "工作目录: $(pwd)"
    echo "分配GPU:  $GPU (共 $GPU_NUM 张)"
    echo "分配CPU:  $CPU"
    echo "OMP线程:  $OMP_NUM_THREADS"
    echo "----------------------------------------"

    # 4. 加载外部工具脚本
    source "$MYQUEUE_BIN_DIR/script/mod_kg.sh" || { echo "❌ 错误: 缺少 mod_kg.sh" >&2; exit 1; }
    source "$MYQUEUE_BIN_DIR/script/modify_incar.sh" || { echo "❌ 错误: 缺少 modify_incar.sh" >&2; exit 1; }
    source "$MYQUEUE_BIN_DIR/script/vasp_outcar_relax_utils.sh" || { echo "❌ 错误: 缺少 vasp_outcar_relax_utils.sh" >&2; exit 1; }

    # 如果设置了NSIM，则修改INCAR
    if [[ -n "$NSIM" ]]; then
        modify_incar mod_add "NSIM" "$NSIM"
    fi

    # 5. 环境变量与库配置
    export NVHPC_DIR="/Ubuntu22/nvidia/hpc_sdk/Linux_x86_64/23.9"
    export PATH="$NVHPC_DIR/compilers/bin:$PATH"
    export PATH="$NVHPC_DIR/comm_libs/mpi/bin:$PATH"
    export LD_LIBRARY_PATH="$NVHPC_DIR/compilers/extras/qd/lib:$LD_LIBRARY_PATH"

    source /Ubuntu22/intel/mkl/2024.1/env/vars.sh
    export LD_LIBRARY_PATH=/Ubuntu22/hdf5/hdf5-1.12.3-nvhpc-parallel/lib:$LD_LIBRARY_PATH
    export LD_LIBRARY_PATH=/Ubuntu22/wannier90/3.1.0.nv/lib:$LD_LIBRARY_PATH

    VASPPATH="/Ubuntu22/vasp/normal.i.h.w/bin"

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

    # 6. 执行 VASP 计算
    START_TS=$(date +%s)
    echo "🚀 开始时间: $(date '+%Y-%m-%d %H:%M:%S')"

    CUDA_VISIBLE_DEVICES="$GPU" mpirun -np "$GPU_NUM" --bind-to core --cpu-set "$CPU" "$vaspgpu" > stdout
    re=$?

    END_TS=$(date +%s)
    echo "🛑 结束时间: $(date '+%Y-%m-%d %H:%M:%S')"

    DURATION=$((END_TS - START_TS))
    H=$((DURATION / 3600))
    M=$(( (DURATION % 3600) / 60 ))
    S=$((DURATION % 60))
    printf "\n⏱️ VASP任务耗时: %02d:%02d:%02d (%d 秒)\n\n" "$H" "$M" "$S" "$DURATION" | tee -a stdout

    # 7. 错误反馈退出（基于 vasp2.sh 策略）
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


    echo "💎 开始构建 ZPE 零点能校正"  #<<<====================<<<=================<<<==============|
    readonly VASPKIT_BIN="/Ubuntu22/vaspkit/vaspkit.1.5.1/bin/vaspkit"
    
    # ⚠️ 【警告注意】这里的 1-46 是硬编码的原子序号范围。如果是通用脚本，建议日后改为参数传入！
    vaspkit_402(){
        "$VASPKIT_BIN" <<EOF > vaspkit_402.log 2>&1
402
1
1
1-46
all
EOF
    }
    vaspkit_501(){
        "$VASPKIT_BIN" <<EOF > vaspkit_501.log 2>&1
501
298.15
EOF
    }

    # 1. 修正 $outcar_path 未定义的问题，默认分析当前目录的 OUTCAR
    energy="$(vasp_outcar_relax_status "OUTCAR")"
    rc=$?
    if [ $rc -ne 0 ]; then
        echo "❌ 错误: vasp_outcar_relax_status 返回值不为0，结构没有收敛，停止 ZPE 计算并退出。"
        exit 1 
    fi

    mkdir -p zpe || { echo "error : mkdir -p zpe"; exit 1; }
    cp INCAR KPOINTS POTCAR ./zpe || { echo "error : cp INCAR KPOINTS POTCAR ./zpe "; exit 1; }
    cp CONTCAR ./zpe/POSCAR  || { echo "error : cp CONTCAR ./zpe/POSCAR"; exit 1; }
    cd zpe || { echo "无法进入zpe文件夹"; exit 1; }
    echo "进入zpe"

    modify_incar mod_add NSW 1					# 只做一次计算，震动不松结构
    modify_incar mod_add IBRION 5				# 有限差分法计算力常数
    modify_incar mod_add POTIM "0.015"			# 位移幅度（Å）
    modify_incar mod_add NFREE 2                # 差分点数，2 或 4

    vaspkit_402

    if [ ! -f "POSCAR_FIX.vasp" ]; then
        echo "❌ 错误: vaspkit402 失败，未能生成 POSCAR_FIX.vasp，退出"
        cd .. 
        exit 1
    fi

    # 替换原本的 POSCAR
    mv POSCAR POSCAR.O
    mv POSCAR_FIX.vasp POSCAR
    
    echo "🚀 开始执行 ZPE 计算..."
    CUDA_VISIBLE_DEVICES=$GPU mpirun -np $GPU_NUM --bind-to core --cpu-set $CPU $vaspgpu > stdout
    zpe_re=$?

    # 2. 修正错误的返回值引用（原代码写的是 $re，这会获取到上一次成功的 0 导致失败错漏）
    if [ $zpe_re -ne 0 ]; then
        echo "❌ 错误: VASP ZPE 计算异常中断 (返回值: $zpe_re)"
        cd ..
        exit $zpe_re
    else
        echo "✅ zpe_success" > zpe.log
        echo "🎉 ZPE 计算顺利完成！接下来执行 vaspkit_501 分析..."
    fi
    
    vaspkit_501
    cd ..

    # 3. 极其重要：容器运算逻辑全流程完毕，必须在此强制推出，否则会无限套娃进入下面的【阶段 B】宿主逻辑！
    echo "✅ MyQueue 容器内部全作业生命周期（驰豫 + ZPE）圆满结束！"
    exit 0
fi

# -------------------------------------------------------------------------
# 【阶段 B】 位于宿主机时的数据准备、安全校验与启动 Docker 的宿主执行区
# -------------------------------------------------------------------------
UID_HOST=$(id -u)
GID_HOST=$(id -g)
USER_HOST=$(id -un)

# 从底层的环境变量保险推算目录
export MYQUEUE_WORKDIR="${MYQUEUE_WORKDIR:-$(pwd)}"
HOST_WORKDIR="${MYQUEUE_WORKDIR}"
HOST_HOME="${HOME}"
MYQUEUE_BIN_DIR="${HOME}/.myqueue"

MISSING_VARS=""
[ -z "${MYQUEUE_GPUS}" ]    && MISSING_VARS="${MISSING_VARS} MYQUEUE_GPUS"
[ -z "${MYQUEUE_CPUS}" ]    && MISSING_VARS="${MISSING_VARS} MYQUEUE_CPUS"

if [ -n "${MISSING_VARS}" ]; then
    echo "❌ 宿主机错误：缺少系统环境变量:${MISSING_VARS}"
    echo "该脚本仅限通过 myqueue sb 提交执行！"
    exit 1
fi

IMAGE="10.1.153.11:5000/jhinno/ubuntu-desktop:v6.4-22.04"
SOFT_HOST="/public/softwares"
UBUNTU22_HOST="/public/user_softwares/.rcz/Ubuntu22"
JHAI_DATA_HOST="/public/jhdata/jhai_data"
SPOOL_HOST="/public/jhdata/spooler"

CONTAINER_NAME="myqueue_vasp_job_$$"

cleanup() {
    echo "⚠️ 接收到 MyQueue 终止或挂起指令，强制毁灭容器释放卡资源: $CONTAINER_NAME"
    docker rm -f "$CONTAINER_NAME" >/dev/null 2>&1
}
trap cleanup EXIT SIGINT SIGTERM

echo "🐳 正在宿主机准备挂载并拉启算法容器..."

docker run --rm --name "$CONTAINER_NAME" \
    --gpus all \
    --security-opt apparmor:unconfined \
    -u "${UID_HOST}:${GID_HOST}" \
    -v /etc/passwd:/etc/passwd:ro \
    -v /etc/group:/etc/group:ro \
    -v "${HOST_HOME}:${HOST_HOME}" \
    -v "${JHAI_DATA_HOST}:${JHAI_DATA_HOST}" \
    -v "${SPOOL_HOST}:${SPOOL_HOST}" \
    -v "${SOFT_HOST}:${SOFT_HOST}" \
    -v "${UBUNTU22_HOST}:/Ubuntu22" \
    -v "${HOST_WORKDIR}:${HOST_WORKDIR}" \
    -w "${HOST_WORKDIR}" \
    -v /usr/share/zoneinfo/Asia/Shanghai:/etc/localtime:ro \
    -v /var/run/dbus/system_bus_socket:/var/run/dbus/system_bus_socket \
    -e HOME="${HOST_HOME}" \
    -e USER="${USER_HOST}" \
    -e TZ=CST-8 \
    -e NVIDIA_DRIVER_CAPABILITIES=all \
    -e JH_HOSTS="${JH_HOSTS}" \
    -e JH_GPU_RANK="${JH_GPU_RANK}" \
    -e MYQUEUE_GPUS="${MYQUEUE_GPUS}" \
    -e MYQUEUE_CPUS="${MYQUEUE_CPUS}" \
    -e MYQUEUE_TASK_ID="${MYQUEUE_TASK_ID}" \
    -e OMP_NUM_THREADS="${OMP_NUM_THREADS}" \
    -e MYQUEUE_WORKDIR="${MYQUEUE_WORKDIR}" \
    -e MYQUEUE_BIN_DIR="${MYQUEUE_BIN_DIR}" \
    -e NSIM="8" \
    "${IMAGE}" \
    /bin/bash "${SCRIPT_ABS_PATH}" --inside-docker &

DOCKER_PID=$!
wait $DOCKER_PID
EXIT_CODE=$?

exit $EXIT_CODE
