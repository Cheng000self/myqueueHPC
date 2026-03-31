# MyQueue 构建、安装与部署指南

本文档基于当前仓库源码的真实行为编写，重点说明：

- 如何正确构建当前版本
- 二进制和配置文件在多节点部署时应如何放置
- 哪些配置项必须在首次生成后手工修改
- central / worker 的推荐部署流程

## 1. 先明确几个关键事实

- 当前 CLI 是 cluster-first 设计。`server` 启动的是 management node 上的 central 服务，用户常用命令默认都连接 central。
- `myqueue worker --node <name>` 和 `myqueue worker-stop --node <name>` 会通过 SSH 到远端执行“与当前机器相同绝对路径”的 `myqueue`。也就是说，二进制必须安装到所有节点上的同一路径。
- `myqueue config reset` 生成的配置模板带有作者现场的样例字段。它是可编辑模板，不是可直接投入生产的通用默认值。
- 当前 `BUILD_STATIC=ON` 不是“完全静态构建”。按照现有 `CMakeLists.txt`，它更接近分发导向的 Release 预设；如果你需要真正的全静态二进制，请使用 `BUILD_FULLY_STATIC=ON` 并自行验证。

## 2. 环境要求

### 基础要求

- Linux
- CMake 3.14 或更新版本
- 支持 C++17 的编译器
- `bash`
- `ssh`

### 可选但常见的运行时依赖

- `nvidia-smi`
  - GPU 监控和 GPU 进程探测依赖它
  - 如果你的节点只跑 CPU 任务，可以把 `--ngpu 0`，但 GPU 相关能力不会生效
- `gzip`
  - 系统日志压缩和读取 `.gz` 归档依赖它

### 测试环境建议

- 普通 Linux 主机
- 允许创建 Unix socket
- 允许监听本地 TCP 端口

说明：部分集成测试会启动 IPC server、创建 socket 或监听端口；在受限容器或强沙箱环境中，测试可能因为权限限制失败。

## 3. 构建方式

### 3.1 推荐的 Release 构建

这是最通用的构建方式，适合本地验证、开发和大多数部署前检查：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTS=OFF
cmake --build build -j"$(nproc)"
```

生成产物：

- `build/myqueue`

### 3.2 开发与测试构建

```bash
cmake -S . -B build_dbg -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTS=ON
cmake --build build_dbg -j"$(nproc)"
ctest --test-dir build_dbg --output-on-failure
```

生成产物：

- `build_dbg/myqueue`
- `build_dbg/myqueue_tests`

说明：

- 当前测试集可以正常编译
- 在普通 Linux 主机上运行 `ctest` 时，请预期会覆盖大量单元测试和集成测试
- 如果你在受限环境中运行，涉及 socket/端口绑定的测试可能失败

### 3.3 分发导向构建：`BUILD_STATIC=ON`

```bash
cmake -S . -B build_dist \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_STATIC=ON \
  -DBUILD_TESTS=OFF

cmake --build build_dist -j"$(nproc)"
```

生成产物：

- `build_dist/myqueue`

重要说明：

- 当前源码里，`BUILD_STATIC=ON` 会打开分发导向链接选项，但它不是完全静态链接
- 不要把它理解为“生成一个不依赖系统运行库的单文件二进制”
- 是否能在你的目标节点上直接运行，必须到目标节点执行 `myqueue --version` 验证
- 如需确认链接结果，可以执行 `file build_dist/myqueue` 和 `ldd build_dist/myqueue`

### 3.4 尝试完全静态构建：`BUILD_FULLY_STATIC=ON`

```bash
cmake -S . -B build_full_static \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_FULLY_STATIC=ON \
  -DBUILD_TESTS=OFF

cmake --build build_full_static -j"$(nproc)"
```

说明：

- 这是“尽可能完全静态”的构建方式
- 它对工具链、静态库和系统环境要求更高
- 成功构建不代表在所有目标机器上都没有兼容性问题，仍需要实机验证

## 4. 安装方式

### 4.1 使用 `cmake --install`

推荐显式指定安装前缀，不要依赖默认值：

```bash
cmake --install build --prefix ~/.local
```

安装后可执行文件通常位于：

```text
~/.local/bin/myqueue
```

### 4.2 手工复制二进制

```bash
mkdir -p ~/.local/bin
cp build/myqueue ~/.local/bin/myqueue
chmod +x ~/.local/bin/myqueue
```

然后确认：

```bash
which myqueue
myqueue --version
```

### 4.3 多节点部署时的路径要求

这是最容易踩坑的地方。

远程启动 worker 时，管理节点会 SSH 到目标节点并执行“当前这份 `myqueue` 的绝对路径”。因此：

- 管理节点和所有 worker 节点必须把 `myqueue` 安装到相同绝对路径
- 推荐路径：
  - `~/.local/bin/myqueue`
  - `~/bin/myqueue`
  - `/opt/myqueue/bin/myqueue`
- 选定后就保持所有节点一致

如果路径不一致，典型现象是：

- `myqueue worker --node node01` 失败
- 远端提示找不到可执行文件

## 5. 配置文件

### 5.1 生成配置模板

```bash
myqueue config reset --force
```

默认配置文件路径：

```text
~/.myqueue/config.json
```

你也可以显式指定路径：

```bash
myqueue config reset --config /path/to/config.json --force
```

### 5.2 配置模板的现实含义

当前仓库生成的模板具备两个特点：

- JSON 本身是合法标准 JSON，但用 `_comment` 字段承载注释说明
- 模板带有作者现场的样例字段，例如管理节点地址、节点名、GPU 型号、亲和性分组等

因此，首次生成后必须手工检查并修改。

### 5.3 必改项

至少请逐项确认：

- `cluster_name`
- `central.socket_path`
  - 如果所有 CLI 都只在管理节点运行，可以使用 Unix socket 路径，例如 `~/.myqueue/run/central.sock`
  - 如果 CLI 需要从其他机器连到 central，可以使用 `tcp://<host>:<port>`
- `central.data_dir`
- `central.log_dir`
- `worker.socket_path`
- `worker.data_dir_base`
- `worker.log_dir_base`
- `nodes[]`
  - `name`
  - `hostname`
  - `ssh_host`
  - `control_host`
  - `control_port`
  - `enabled`
  - `maintenance`
  - `total_cpus`
  - `schedulable_cpus`
  - `total_gpus`
- `control_plane.auth_token`
  - 默认可能为空，生产环境建议改成随机长字符串

例如：

```bash
openssl rand -hex 32
```

### 5.4 推荐的最小化通用样例

下面这个片段更接近“通用起点”，而不是作者现场模板：

```json
{
  "cluster_name": "my-cluster",
  "central": {
    "socket_path": "tcp://10.0.0.10:46321",
    "data_dir": "~/.myqueue/central",
    "log_dir": "~/.myqueue/logs/central"
  },
  "worker": {
    "socket_path": "~/.myqueue/run/{host}/worker.sock",
    "data_dir_base": "~/.myqueue/workers/state",
    "log_dir_base": "~/.myqueue/logs/workers"
  },
  "control_plane": {
    "mode": "auto",
    "topology": "central_to_worker",
    "fallback_to_ssh": true,
    "auth_token": "replace-with-random-token",
    "port": 46320
  },
  "status_sync": {
    "mode": "control_plane_push"
  },
  "nodes": [
    {
      "name": "node01",
      "hostname": "node01",
      "ssh_host": "node01",
      "control_host": "node01",
      "control_port": 46320,
      "enabled": true,
      "maintenance": false,
      "schedulable_cpus": 64,
      "total_cpus": 64,
      "total_gpus": 8
    }
  ]
}
```

### 5.5 配置文件路径也要保持一致

这点和二进制路径一样重要。

当你从管理节点远程执行 `myqueue worker --node node01` 时，程序会把当前使用的 `--config` 路径原样传给远端。因此：

- 如果你使用默认路径 `~/.myqueue/config.json`，通常问题最少
- 如果你使用自定义绝对路径，那么所有 worker 节点上也必须存在同一路径的同一份配置文件

## 6. control plane 与 status sync

这两个配置容易混淆，但它们不是一回事。

### 6.1 `control_plane.mode`

- `ssh`
  - 完全走 SSH + 远端 `workerctl`
- `persistent_tcp`
  - 优先通过持久 TCP 连接发送控制请求
- `auto`
  - 优先持久 TCP，失败时回退 SSH

### 6.2 `status_sync.mode`

- `ssh_polling`
  - central 周期性 SSH 拉取 worker 资源状态
- `shared_file`
  - worker 周期写状态文件，central 直接读取
- `control_plane_push`
  - worker 通过长连接持续推送状态，central 从缓存读取

### 6.3 推荐组合

- 最省事的兼容模式：
  - `control_plane.mode = ssh`
  - `status_sync.mode = ssh_polling`
- 推荐的生产组合：
  - `control_plane.mode = auto`
  - `status_sync.mode = control_plane_push`

## 7. 监控与调度相关配置

### 7.1 CPU 监控

关键字段：

- `monitoring.cpu.busy_method`
  - `utilization_window`
  - `instant_utilization`
  - `allocation_only`
- `monitoring.cpu.utilization_threshold`
- `monitoring.cpu.check_duration_ms`
- `monitoring.cpu.check_interval_ms`

### 7.2 GPU 监控

关键字段：

- `monitoring.gpu.busy_method`
  - `memory_threshold`
  - `process_count`
  - `memory_or_process`
- `monitoring.gpu.memory_threshold_mb`
- `monitoring.gpu.process_threshold`
- `monitoring.gpu.auto_pause_on_foreign_process`
- `monitoring.gpu.auto_resume_policy`
  - `manual`
  - `automatic`
- `monitoring.gpu.ignored_gpu_users`

### 7.3 节点亲和性

如果你希望 GPU 和 CPU 集有明确对应关系，需要维护：

- `nodes[].schedulable_cpus`
- `nodes[].affinity_groups`

一个 `affinity_groups` 元素通常描述：

- 哪几个 GPU 属于同一组
- 这组 GPU 优先绑定哪段 CPU
- 可选的 NUMA/NIC 提示信息

## 8. 部署流程

### 8.1 管理节点准备

在管理节点上：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTS=OFF
cmake --build build -j"$(nproc)"
mkdir -p ~/.local/bin
cp build/myqueue ~/.local/bin/myqueue
chmod +x ~/.local/bin/myqueue
```

### 8.2 分发到 worker 节点

示例：

```bash
ssh node01 'mkdir -p ~/.local/bin'
ssh node02 'mkdir -p ~/.local/bin'
scp ~/.local/bin/myqueue node01:~/.local/bin/myqueue
scp ~/.local/bin/myqueue node02:~/.local/bin/myqueue
```

### 8.3 分发配置文件

如果所有节点使用默认配置路径：

```bash
myqueue config reset --force
$EDITOR ~/.myqueue/config.json

scp ~/.myqueue/config.json node01:~/.myqueue/config.json
scp ~/.myqueue/config.json node02:~/.myqueue/config.json
```

### 8.4 检查 SSH 与可执行文件

```bash
ssh node01 'which myqueue && myqueue --version'
ssh node02 'which myqueue && myqueue --version'
```

### 8.5 启动 central

调试时建议前台启动：

```bash
myqueue server --foreground
```

确认无误后改成后台：

```bash
myqueue server
```

### 8.6 启动 worker

从管理节点远程启动：

```bash
myqueue worker --node node01
myqueue worker --node node02
```

或者：

```bash
myqueue worker --node all
```

### 8.7 验证

```bash
myqueue status
myqueue res
myqueue res -d
myqueue sq
```

如果你已经提交过任务，还可以验证：

```bash
myqueue sb run.sh --ncpu 4 --ngpu 1 -w /path/to/workdir
myqueue sq all
myqueue info 1
myqueue log 1 --tail 50
```

## 9. 日志与运维

### 9.1 系统日志

- central：`<central.log_dir>/central.log`
- worker：`<worker.log_dir_base>/<host>/server.log`

如果启用了 `log_management.enabled=true`，这些日志会根据策略自动轮转和归档。

### 9.2 任务日志

当前实现中：

- 集群 worker 默认会把任务输出写到工作目录下的 `job.log`
- 可以通过 `--logfile <name>` 指定其他文件名
- 当工作目录日志未启用时，会回退到系统日志目录中的 `task_<id>.out` / `task_<id>.err`

### 9.3 常用运维命令

```bash
myqueue status
myqueue status --node node01

myqueue res
myqueue res -d

myqueue sq
myqueue sq all
myqueue sq -s
myqueue sq -d

myqueue info 12
myqueue log 12 --tail 100
myqueue log --system central --tail 200
myqueue log --system worker --node node01 --tail 200

myqueue pause 12
myqueue resume 12
myqueue del 12
myqueue del all

myqueue restart server
myqueue restart worker --node node01
myqueue restart all

myqueue stop
myqueue worker-stop --node node01
```

## 10. 故障排查

### 10.1 `myqueue worker --node <name>` 远程启动失败

优先检查：

- 远端机器上是否存在相同绝对路径的 `myqueue`
- 远端机器上是否存在同一路径的配置文件
- `ssh nodeXX '<absolute-path-to-myqueue> --version'` 是否成功

### 10.2 `Current host is not a configured worker node`

说明当前机器的 hostname 没有在 `nodes[]` 中匹配到。请检查：

- `hostname`
- `nodes[].hostname`
- `nodes[].name`

### 10.3 central 能启动，但 `status` / `res` 没有 worker 状态

检查顺序：

- worker 是否已启动
- `nodes[].enabled` 是否为 `true`
- `nodes[].maintenance` 是否误开
- `control_plane.mode` 是否与你的部署方式匹配
- `status_sync.mode` 是否与你的预期一致
- `control_plane.auth_token` 是否在 central 和 worker 上一致

### 10.4 长连接模式不稳定

优先检查：

- `control_host` / `control_port`
- 防火墙或安全组
- `control_plane.auth_token`
- `control_plane.advertise_host`
  - 尤其是在 `worker_to_central` 模式下

### 10.5 配置模板里已经有很多节点，但与你的集群无关

这是当前仓库的已知现实：模板带有现场样例字段。最简单的处理方式是：

- 保留整体 JSON 结构
- 直接删除不需要的节点
- 改成你自己的 central 地址、worker 地址、CPU/GPU 数量和亲和性

## 11. 提交到 GitHub 前建议自检

- `README.md` 和 `INSTALL.md` 的命令是否与你实际安装路径一致
- `myqueue --version` 是否能运行
- `myqueue config reset --force` 生成的模板是否已经检查过
- `myqueue server --foreground` 是否能正常启动
- 至少做一次最小闭环：
  - 启动 central
  - 启动一个 worker
  - 提交一个测试脚本
  - 查看 `sq`、`info`、`log`、`status`
