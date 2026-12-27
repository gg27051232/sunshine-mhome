# 看门狗（watchdog）

Sunshine 万家版的独立崩溃恢复看门狗。虚拟显示器接管桌面后，物理显示器可能处于关闭或布局被改动的状态；如果主进程崩溃或挂死，用户面对的是一块黑屏且无从恢复。看门狗是一个与主进程完全独立的小进程，专门解决这一个问题：主进程失联时，把物理显示布局恢复回来。

## 设计

- **不共命运**：看门狗是独立二进制，不与主进程共享内存、不依赖主进程的任何库。主进程崩溃、被 kill、死锁，都不影响看门狗继续运行。
- **只靠文件通信**：主进程在创建虚拟屏之前把原始布局写入快照文件，运行期间每秒 touch 一次心跳文件。看门狗只读这两个文件，不需要 IPC 协议，也没有版本协商问题。
- **恢复动作外置**：看门狗本身不操作显示器。心跳超时后它执行调用方给定的恢复命令（例如调用显示管理模块的恢复入口），执行完即退出。恢复逻辑的演进不需要改看门狗。
- **启动即校验**：看门狗启动时先解析并校验快照文件，快照损坏立刻报错退出，而不是等到恢复时刻才发现无据可依。
- **正常退出不恢复**：收到 SIGTERM/SIGINT 视为计划内停机，直接退出不执行恢复命令。会话正常结束时由主进程自己恢复布局。

## 快照格式

JSON 文件，version 当前为 1：

```json
{
  "version": 1,
  "created_at": "2026-12-27T12:00:00+08:00",
  "monitors": [
    {
      "connector": "DP-1",
      "enabled": true,
      "mode": { "width": 2560, "height": 1440, "refresh_mhz": 143856 },
      "x": 0,
      "y": 0,
      "scale": 1.25,
      "primary": true
    }
  ],
  "virtual_connector": "Meta-0",
  "mode": "headless"
}
```

字段说明：

| 字段 | 含义 |
|---|---|
| `version` | 快照格式版本，当前只接受 1 |
| `created_at` | 快照创建时间（ISO 8601），仅供排查 |
| `monitors` | 接管前的物理显示器布局，至少一块 |
| `monitors[].connector` | 连接器名，如 `DP-1`、`HDMI-A-1`，不得重复 |
| `monitors[].enabled` | 接管前是否启用 |
| `monitors[].mode` | 分辨率与刷新率，刷新率单位为毫赫兹（59940 表示 59.94 Hz） |
| `monitors[].x` / `y` | 逻辑坐标，可为负 |
| `monitors[].scale` | 缩放比例，如 1.25 |
| `monitors[].primary` | 是否主屏，最多一块 |
| `virtual_connector` | 本次会话创建的虚拟连接器名，可为空字符串 |
| `mode` | `headless`（息屏）或 `dual`（双屏） |

解析是严格的：JSON 语法错误、字段缺失、类型不符、未知 mode、启用的显示器模式尺寸非正、连接器重名等情况一律拒绝并给出原因。快照写入采用临时文件加 rename 的原子方式，写一半崩溃不会留下残缺文件。

## 用法

```sh
sunshine-mhome-watchdog \
  --snapshot /run/user/1000/sunshine-mhome/layout.json \
  --heartbeat /run/user/1000/sunshine-mhome/heartbeat \
  --restore-cmd '/usr/lib/sunshine-mhome/restore-layout --snapshot /run/user/1000/sunshine-mhome/layout.json' \
  --timeout 10
```

参数：

| 参数 | 含义 |
|---|---|
| `--snapshot` | 布局快照 JSON 路径（必填） |
| `--heartbeat` | 主进程每秒 touch 的心跳文件路径（必填） |
| `--restore-cmd` | 心跳超时后经 `/bin/sh -c` 执行的恢复命令（必填） |
| `--timeout` | 心跳静默预算，单位秒，默认 10 |

行为细节：

- 每秒检查一次心跳文件修改时间；静默时长严格超过预算才判定超时。
- 心跳文件尚未出现时，预算从看门狗启动时刻起算，给主进程留出启动时间。
- 心跳时间戳在未来（时钟跳变）视为新鲜，不误触发。
- 日志输出到 stderr，每行带本地时间戳。
- 退出码：0 为收到 SIGTERM/SIGINT 正常退出；2 为参数错误或快照无效；3 为恢复命令已执行且成功；4 为恢复命令已执行但失败。

## 构建与测试

无第三方依赖，C++17 加 CMake：

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

单元测试覆盖快照序列化往返、损坏快照拒绝、JSON 解析边界与心跳超时判定。JSON 解析/序列化为本目录内自带实现（`src/json.cpp`），不引入外部库。
