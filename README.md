# MyQueue

MyQueue 是一个面向 Linux 计算节点的用户态任务队列系统，目标是在不引入完整批处理平台的前提下，提供一套可直接落地的 CPU/GPU 作业排队、资源分配、日志查询与集群控制能力。

当前仓库的实现重点是 central/worker 集群模式：管理节点运行 central，计算节点运行 worker，用户通过统一的 `myqueue` CLI 提交任务、查看状态、读取日志、控制服务。

> 说明：本项目当前仓库版本使用 OpenAI Codex 协助构建、整理文档并完成仓库初始化。

## 项目定位

- 面向 Linux GPU/CPU 节点的轻量任务队列，而不是通用 HPC 调度器替代品
- 优先服务“单用户或小团队自维护集群”的使用场景
- 保留 SSH 控制路径，同时支持持久 TCP 长连接控制面
- 用尽量少的依赖完成任务调度、资源监控、作业执行和日志管理

## 核心能力

- 统一 CLI：`server`、`worker`、`status`、`res`、`sb`、`sq`、`info`、`log`、`pause`、`resume`、`del`、`restart`
- CPU/GPU 资源请求与显式绑定：支持 `--ncpu`、`--ngpu`、`--cpus`、`--gpus`
- 集群派发：central 按节点状态分发任务，支持 `--node <name>` 强制指定目标节点
- CPU/GPU 亲和性：节点可定义 `affinity_groups`，将 GPU 分组与 CPU 集绑定
- 外部 GPU 干扰保护：worker 可检测“非 MyQueue 管理”的 GPU 进程并自动暂停任务
- 可切换的控制面与状态面：
  - `control_plane.mode = ssh | persistent_tcp | auto`
  - `status_sync.mode = ssh_polling | shared_file | control_plane_push`
- 运行状态可观测：支持服务状态、资源快照、任务详情、系统日志、任务日志查询
- 系统日志生命周期管理：`central.log` / `server.log` 支持轮转、压缩、保留策略

## 适用场景

- 自维护 GPU 服务器或小型集群上的批处理脚本排队
- 需要按 CPU/GPU 资源和节点约束执行作业
- 想保留 SSH 管理习惯，但希望逐步引入长连接控制面
- 需要对任务 stdout/stderr、系统日志和服务状态做统一查询

## 架构概览

```text
                     用户命令
                         |
                         v
                +------------------+
                |   myqueue CLI    |
                +------------------+
                         |
                         v
                +------------------+
                |  Central Server  |
                |  任务队列/派发    |
                +------------------+
                  |            |
                  |            +-------------------------------+
                  |                                            |
        control_plane / status_sync                            |
                  |                                            |
        +---------+---------+                        +----------+---------+
        |                   |                        |                    |
        v                   v                        v                    v
+---------------+   +---------------+       +---------------+    +---------------+
| Worker node01 |   | Worker node02 |  ...  | Worker nodeN  |    |  更多节点      |
| 资源监控/执行  |   | 资源监控/执行  |       | 资源监控/执行  |    |               |
+---------------+   +---------------+       +---------------+    +---------------+
```

### 关键职责

- `central`
  - 维护全局任务队列
  - 选择可派发节点
  - 通过 SSH 或持久 TCP 调用 worker
  - 汇总状态、日志和任务信息
- `worker`
  - 监控本机 CPU/GPU 资源
  - 执行作业并维护本地任务状态
  - 产生日志与状态快照
  - 在启用长连接时持续向 central 推送状态

## 仓库结构

- `src/cli/`
  - 命令行入口与各子命令实现
- `src/core/`
  - 核心调度、执行、配置、日志管理、集群控制逻辑
- `src/ipc/`
  - CLI 与 central/worker 之间的本地 IPC/TCP 通信
- `include/myqueue/`
  - 对应头文件
- `tests/`
  - 基于 GTest 的单元测试与集成测试
- `script/`
  - 与实际作业场景相关的辅助脚本，目前以 VASP 脚本为主

## 快速开始

### 1. 构建

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTS=OFF
cmake --build build -j"$(nproc)"
```

### 2. 生成配置模板

```bash
./build/myqueue config reset --force
```

默认配置文件路径是 `~/.myqueue/config.json`。

注意：当前仓库内置的模板带有作者现场的主机名、端口、节点列表和亲和性样例，生成后必须按你自己的环境修改，不能直接用于生产。

### 3. 编辑关键配置

至少需要检查这些字段：

- `central.socket_path`
  - 可以是 Unix socket 路径，例如 `~/.myqueue/run/central.sock`
  - 也可以是 TCP 端点，例如 `tcp://10.0.0.10:46321`
- `worker.socket_path` / `worker.data_dir_base` / `worker.log_dir_base`
- `nodes[]`
  - `name`
  - `hostname`
  - `ssh_host`
  - `control_host`
  - `control_port`
  - `total_cpus`
  - `schedulable_cpus`
  - `total_gpus`
- `control_plane.auth_token`
  - 生产环境建议设置为非空随机字符串

### 4. 启动 central

```bash
./build/myqueue server --foreground
```

确认无误后，再改为后台运行：

```bash
./build/myqueue server
```

### 5. 启动 worker

如果当前机器本身就是某个 worker 节点：

```bash
./build/myqueue worker
```

如果你在管理节点上远程启动 worker：

```bash
./build/myqueue worker --node node01
./build/myqueue worker --node node02
```

或一次启动全部节点：

```bash
./build/myqueue worker --node all
```

### 6. 提交与查看任务

```bash
./build/myqueue sb run.sh --ncpu 4 --ngpu 1 -w /path/to/workdir
./build/myqueue sq
./build/myqueue info 1
./build/myqueue log 1 --tail 50
./build/myqueue res -d
./build/myqueue status
```

## 常用命令

| 命令 | 说明 |
| --- | --- |
| `myqueue server` | 启动 management node 上的 central 服务 |
| `myqueue worker` | 在本机启动 worker；配合 `--node` 可从管理节点远程启动 |
| `myqueue worker-stop` | 停止 worker；配合 `--node` 可远程停止 |
| `myqueue status` | 查看 central 与 worker 服务状态 |
| `myqueue res` | 查看资源摘要 |
| `myqueue res -d` | 查看详细资源视图 |
| `myqueue sb <script>` | 提交任务 |
| `myqueue sq` | 查看任务队列 |
| `myqueue sq all` | 包含已完成任务 |
| `myqueue pause <id>` | 暂停任务 |
| `myqueue resume <id>` | 恢复任务 |
| `myqueue del <id>` | 删除任务 |
| `myqueue log <id>` | 查看任务日志 |
| `myqueue log --system central` | 查看 central 系统日志 |
| `myqueue restart server` | 重启 central |
| `myqueue restart worker --node node01` | 重启指定 worker |

## 配置说明

### 1. central 与 worker 的路径角色不同

- `central.socket_path`
  - 是 CLI 与 central 通信的入口
  - 既支持 Unix socket，也支持 `tcp://host:port`
- `worker.socket_path`
  - 是每个 worker 本地服务的 socket 模板
  - `{host}` 会在 worker 节点展开为本机 hostname

### 2. control plane 与 status sync 是两层概念

- `control_plane.mode`
  - 决定控制命令如何发往 worker
  - 可选值：`ssh`、`persistent_tcp`、`auto`
- `status_sync.mode`
  - 决定资源状态与心跳如何回传到 central
  - 可选值：`ssh_polling`、`shared_file`、`control_plane_push`

这两个配置互相独立，但通常会搭配使用：

- 兼容优先：`control_plane=ssh` + `status_sync=ssh_polling`
- 推荐折中：`control_plane=auto` + `status_sync=control_plane_push`

### 3. 自动暂停/恢复

worker 侧支持在检测到“外部 GPU 进程”占用当前任务 GPU 时自动暂停任务：

- `monitoring.gpu.auto_pause_on_foreign_process`
- `monitoring.gpu.auto_resume_policy = manual | automatic`
- `monitoring.gpu.ignored_gpu_users`

这里的“外部”包含：

- 非 MyQueue 管理的其他用户进程
- 同一用户手工启动、但不属于当前 MyQueue 作业的进程

### 4. 暂停语义

`pause` / `resume` 不是进程级冻结恢复。

- 暂停运行中任务时，worker 会终止该任务进程并把任务保留在队列中
- 恢复时任务会重新进入调度流程
- 如果之前已开始执行，恢复后本质上是重新运行，而不是从断点继续

## 日志与运行目录

### 系统日志

- central 日志：`<central.log_dir>/central.log`
- worker 日志：`<worker.log_dir_base>/<host>/server.log`
- 归档目录：默认是各自日志目录下的 `archive/`

### 任务日志

- 集群模式下，worker 默认会把任务 stdout/stderr 写到工作目录下的 `job.log`
- 可以用 `--logfile <name>` 指定任务日志文件名
- 当未启用工作目录日志时，会回退到 `task_<id>.out` / `task_<id>.err`

### 运行态文件

服务运行目录位于对应 socket 路径的父目录，常见文件包括：

- `service.pid`
- `service_status.json`
- `supervisor.pid`
- `supervisor_status.json`

## 构建与测试

更完整的构建、安装、部署说明见 [INSTALL.md](INSTALL.md)。

开发模式构建：

```bash
cmake -S . -B build_dbg -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTS=ON
cmake --build build_dbg -j"$(nproc)"
ctest --test-dir build_dbg --output-on-failure
```

说明：

- 测试集覆盖配置、协议、监控器、任务队列、执行器、调度器、日志管理、CLI 等模块
- 一部分集成测试会创建 Unix socket 或监听 TCP 端口，适合在普通 Linux 主机上运行

## 当前仓库需要特别注意的点

- `config reset` 生成的是“带现场样例字段的模板”，不是通用默认配置
- 远程 `worker` / `worker-stop` 会通过 SSH 在目标节点执行“与管理节点相同绝对路径”的 `myqueue`
- 如果你把配置文件放在自定义路径，远程节点上也必须有同一路径的同一份配置文件
- `BUILD_STATIC=ON` 是分发导向构建开关，但不是完全静态链接；是否满足你的目标环境，仍需在目标节点验证

## 下一步

- 构建、安装与部署：看 [INSTALL.md](INSTALL.md)
- 如果你要把它用于自己的集群，优先先改 `~/.myqueue/config.json`，再启动 central 和 worker
