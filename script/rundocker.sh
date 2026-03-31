#!/usr/bin/env bash

# ===== 宿主机用户信息 =====
UID_HOST=$(id -u)
GID_HOST=$(id -g)
USER_HOST=$(id -un)
GROUP_HOST=$(id -gn)

# ===== 镜像和路径配置 =====
IMAGE="10.1.153.11:5000/jhinno/ubuntu-desktop:v6.4-22.04"
HOST_HOME="${HOME}"
HOST_WORKDIR="$(pwd)"
SOFT_HOST="/public/softwares"
UBUNTU22_HOST="/public/user_softwares/.rcz/Ubuntu22"
JHAI_DATA_HOST="/public/jhdata/jhai_data"
SPOOL_HOST="/public/jhdata/spooler"
MYQUEUE_BIN_DIR="${HOME}/.myqueue"

# ===== 检查必要环境变量 =====
# 注意：MYQUEUE_GPUS/CPUS 由 MyQueue 底层注入。
# MYQUEUE_WORKDIR 和 MYQUEUE_BIN_DIR 如果没有传入，我们可以安全地通过宿主推断。
export MYQUEUE_WORKDIR="${MYQUEUE_WORKDIR:-$HOST_WORKDIR}"

MISSING_VARS=""
[ -z "${MYQUEUE_GPUS}" ]    && MISSING_VARS="${MISSING_VARS} MYQUEUE_GPUS"
[ -z "${MYQUEUE_CPUS}" ]    && MISSING_VARS="${MISSING_VARS} MYQUEUE_CPUS"

if [ -n "${MISSING_VARS}" ]; then
    echo "❌ 宿主机错误：缺少以下必要的环境变量:${MISSING_VARS}"
    echo "请先使用 export 设置它们，例如: export MYQUEUE_GPUS='0,1'"
    exit 1
fi

# ===== 健壮的后台挂载与进程拦截安全机制 (防御 myqueue del) =====
# 命名该任务容器，为了在 myqueue del 即触发 SIGTERM/SIGKILL 时能保证被清理
CONTAINER_NAME="myqueue_vasp_job_$$"

cleanup() {
    echo "⚠️ 接收到中断或结束信号，正在销毁容器: $CONTAINER_NAME"
    docker rm -f "$CONTAINER_NAME" >/dev/null 2>&1
}
# 设置陷阱：如果脚本本身受到控制平面发送的 SIGINT, SIGTERM 或异常退出，都强制干掉容器
trap cleanup EXIT SIGINT SIGTERM

# ===== 启动容器并执行计算 =====
# 优化点：去除了 -it 参数；采用后台启动符号(&)，并使用 wait 阻塞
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
    /bin/bash "${MYQUEUE_BIN_DIR}/script/vasp.sh" &

# 记住 docker client 的 PID，并完全阻塞等待完成
DOCKER_PID=$!
wait $DOCKER_PID
EXIT_CODE=$?

# 退出前陷阱清理将自动发生，向上汇报退出流码
exit $EXIT_CODE
