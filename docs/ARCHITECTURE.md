# Sunshine 万家版架构设计

本文档基于对官方 Sunshine 上游代码的只读分析，记录虚拟显示器模块的挂载点、捕获路径、构建依赖与配置设计。目标环境：Debian 13 + GNOME Wayland + NVIDIA。


## 项目原则：先借现成实现，自己发明是最后选项

遇到问题先找现成实现：上游 Sunshine、基地版、Zenith、GNOME/Mutter 官方机制、gnome-remote-desktop、Selkies 等同类项目怎么做，能借鉴就借鉴（同为 GPL-3.0，注明出处），自己发明创造是最后选项。输入注入就是教训：uinput 虚拟设备在虚拟输出物化前创建会被 Mutter 绑到无输出，指针不动，校准/翻译等补丁修了多轮无效；GNOME 官方远程桌面栈对 RecordVirtual 的设计路线是 Mutter RemoteDesktop Notify 注入，换过去一次通。

## 1. 上游现状（与虚拟屏相关的部分）

### 1.1 display_device 接口层

上游已有完整的显示设备配置框架，入口在 `src/display_device.h`：

| 接口 | 作用 |
|---|---|
| `init(persistence_filepath, video_config)` | 启动时初始化并做初始状态恢复，返回 RAII 清理守卫 |
| `configure_display(video_config, session)` | 会话开始前按配置和客户端信息调整显示 |
| `revert_configuration()` | 恢复之前的显示状态，失败时每 5 秒重试直至成功 |
| `reset_persistence()` | 清除持久化状态，脱离“无法恢复”的死局 |
| `enumerate_devices()` / `output_options()` | 枚举显示设备，供 Web UI 选择 |
| `map_output_name()` / `wake_display()` / `keep_display_awake()` | 输出名映射与唤醒 |

实现位于 `src/display_device.cpp`，核心是外部库 libdisplaydevice（CPM 拉取，`LizardByte/libdisplaydevice`）的 `SettingsManagerInterface`，带持久化快照、重试调度器（RetryScheduler）和恢复循环。**关键事实：`make_settings_manager()` 只为 Windows 和 macOS 返回实现，Linux 分支返回 `nullptr`**，因此 Linux 上 `configure_display` 是空操作——这正是本项目要填的空缺，且上游已经把会话生命周期钩子全部接好。

### 1.2 会话生命周期钩子（现成，无需新增）

| 时机 | 位置 | 调用 |
|---|---|---|
| 进程启动 | `src/main.cpp` | `display_device::init(appdata/display_device.state, config::video)` |
| `/launch`（无活跃会话时） | `src/nvhttp.cpp` `launch()` | `configure_display(...)`，且在编码器探测之前；失败守卫在响应结束时 `revert_configuration()` |
| `/resume`（无活跃会话时） | `src/nvhttp.cpp` `resume()` | 同上 |
| `/cancel` | `src/nvhttp.cpp` `cancel()` | `revert_configuration()` |
| 最后一个会话结束 | `src/stream.cpp` | 按 `config_revert_on_disconnect` 决定是否 `revert_configuration()` |
| 应用进程结束 | `src/process.cpp` | `revert_configuration()` |
| 进程退出 | `display_device.cpp` deinit 守卫 | 尝试一次恢复 |

客户端分辨率/刷新率在钩子处可得：`rtsp_stream::launch_session_t` 含 `width`、`height`、`fps`、`unique_id`（客户端标识）、`client_name`，足够支撑按客户端的显示档案。

注意一个时序细节：上游 `configure_display` 是**异步调度**的（RetryScheduler 后台重试），因为改物理屏分辨率不要求在捕获探测前完成。虚拟屏不同：捕获后端探测时虚拟屏必须已经存在（见 §3），因此 Linux 路径的 apply 必须是**同步带超时**的，或让捕获层能接受虚拟屏模块直接给出的 PipeWire 节点（见 §2.2 的推荐方案，后者更稳）。

### 1.3 Linux 捕获后端与选择顺序

`src/platform/linux/misc.cpp` 按固定顺序探测，只选一个：NvFBC（CUDA）→ wlroots screencopy（`wlgrab.cpp`）→ KMS（`kmsgrab.cpp`）→ X11 → KWin ScreenCast → XDG Portal（`portalgrab.cpp`）。`config::video.capture` 可强制指定（`kms` / `wlr` / `portal` / `x11` / `nvfbc` / `kwin`）；显式选 Portal 时先探 Portal，失败再回退其它后端。KMS 有特殊待遇：启动时无屏亮着也不算失败，每次串流前重新探测。

各后端与 GNOME 虚拟屏的关系：

- **Portal（portalgrab.cpp）**：走 `org.freedesktop.portal.ScreenCast`，`SelectSources` 只请求 `SOURCE_TYPE_MONITOR`，由用户在系统弹窗里选屏，靠 restore token 复用授权。Portal 协议没有“创建虚拟屏”的入口，虚拟源（virtual source）是否出现在选择列表里取决于合成器实现，不能依赖。**不适合作为虚拟屏的创建与捕获通道**，但其下层的 PipeWire 消费代码可复用。
- **PipeWire（pipewire.cpp）**：Portal 与 KWin 两个后端共用的帧消费层。已实现 DMA-BUF 格式/modifier 协商、显式同步（syncobj timeline）、以及 DMA-BUF 到 CUDA 的导入——条件是编码器为 CUDA 且显示 GPU 是 NVIDIA（纯 NVIDIA 系统），混合显卡时回退内存缓冲。**这是虚拟屏帧进入编码器的现成通路。**
- **KMS（kmsgrab.cpp）**：直接抓 DRM plane，需要 `cap_sys_admin`（postinst 用 setcap 处理）。代码里已认识 GNOME 虚拟显示器的 connector 类型（`"Meta"` → `VIRTUAL`），说明上游考虑过抓虚拟 connector；但虚拟屏没有真实 scanout plane，plane 抓取是否成立未经验证，且权限要求高。列为备选研究项，不作第一版主路径。
- **wlroots screencopy（wayland.cpp / wlgrab.cpp）**：GNOME 不提供 `zwlr_screencopy_manager_v1`，在目标环境不可用。

### 1.4 编码路径

Linux 上 NVENC 走 FFmpeg avcodec 路径（`src/video.cpp`，`AV_HWDEVICE_TYPE_CUDA` + `AV_PIX_FMT_CUDA`），不是 Windows 的原生 NVENC SDK 路径。CUDA 在编译期决定（`SUNSHINE_ENABLE_CUDA`），用于 NvFBC 捕获和 GPU 显存直通编码；`cuda.cpp`/`cuda.cu` 负责颜色转换等 GPU 侧处理。因此帧通路为：

```
Mutter 虚拟屏 → PipeWire 节点（DMA-BUF, BGRx + modifier）
  → pipewire.cpp 协商并导入 CUDA（显式同步 syncobj）
  → CUDA 颜色转换（RGB→NV12/P010）
  → FFmpeg h264/hevc/av1_nvenc（CUDA hwdevice）
```

全程零拷贝到显存，不经系统内存；这条链上游已为 Portal/KWin 后端打通，虚拟屏只需把自己的 PipeWire 节点喂给同一消费层。

## 2. 虚拟屏模块设计

### 2.1 模块划分

不实现 libdisplaydevice 的 `SettingsManagerInterface`（其语义是“调整一块已有物理屏”，且是外部库，改动成本高），而是在本仓库内新增 Linux 专属模块，挂在 `display_device` 的现有钩子下：

```
src/platform/linux/virtual_display.h/.cpp   虚拟屏模块（本项目新增）
  ├─ MutterScreenCast   org.gnome.Mutter.ScreenCast：CreateSession / RecordVirtual / Start
  ├─ MutterDisplayConfig org.gnome.Mutter.DisplayConfig：GetCurrentState 快照、
  │                      ApplyMonitorsConfig 启停物理屏与排布虚拟屏
  ├─ LayoutSnapshot     布局快照的序列化与持久化（JSON，见 §2.3）
  └─ SessionState       当前虚拟屏会话状态机（idle/applying/active/reverting）
src/platform/linux/virtual_display_watchdog.cpp  独立看门狗进程（见 §2.4）
```

接入方式：在 `src/display_device.cpp` 的 Linux 分支中，`configure_display` / `revert_configuration` / `init` 转调虚拟屏模块（模式为 off 时保持上游空操作行为）。这样上游的钩子、重试语义、Web UI 枚举接口全部复用，fork 的 diff 面最小，便于跟随上游更新。

### 2.2 捕获接入：节点直喂，不走 Portal 选屏

Mutter ScreenCast 的 `RecordVirtual` 直接返回 PipeWire 节点 ID（`PipeWireStreamAdded` 信号）。设计上新增一个捕获后端 `vdisplay`（或扩展 portal 后端的数据源），把该节点 ID 交给 `pipewire.cpp` 现有的流消费逻辑，跳过 Portal 的 `SelectSources` 用户选屏环节。理由：

- 虚拟屏由本进程创建，节点 ID 已知，无需用户交互选屏；
- Portal 授权弹窗在无人值守/息屏场景下不可接受；
- 捕获后端选择顺序里，虚拟屏模式开启时应强制走 `vdisplay`，不受 misc.cpp 自动探测顺序影响（等价于 `capture = "vdisplay"` 的内部强制）。

分辨率与刷新率：`RecordVirtual` 的 properties 可指定尺寸；虚拟屏的实际模式由 DisplayConfig 的逻辑监视器配置决定。apply 顺序为先建虚拟屏、再用 ApplyMonitorsConfig 把虚拟屏设为目标模式（客户端 `width×height@fps`，经 §4 的策略修正），最后才允许捕获探测。

### 2.3 布局快照与恢复

- apply 前调用 `GetCurrentState`，把监视器、逻辑监视器、模式、缩放、主屏标记序列化为 JSON，写入状态文件（与上游 `display_device.state` 同目录，独立文件 `virtual_display.state`），并 fsync 后再改布局；
- revert 时按快照 ApplyMonitorsConfig 还原；物理屏在会话期间被拔插导致快照失效时，退化为“启用所有已连接物理屏 + 移除虚拟屏”的安全布局；
- 状态文件存在即表示“有未恢复的改动”，进程启动时（`init` 钩子）先尝试恢复再接受会话，与上游初始恢复语义一致。

### 2.4 独立看门狗

主进程崩溃时虚拟屏会话随 D-Bus 连接断开而自动撤销（Mutter 侧回收），但物理屏的启停状态不会自动还原——息屏模式下这意味着物理屏保持黑屏。因此看门狗是独立进程：

- 主进程 apply 成功后，把快照路径与自身 PID 写入状态文件；看门狗由 systemd user service 或主进程拉起，监视主进程存活（pidfd / 轮询）；
- 主进程异常退出且状态文件仍在 → 看门狗独立执行恢复（ApplyMonitorsConfig 还原快照）；
- 看门狗自身不依赖主进程的任何状态，只读状态文件；恢复成功后删除状态文件并退出；
- 提供手动恢复命令（`sunshine-mhome --restore-display` 或独立小工具），用户在物理机前也能一键还原。

### 2.5 两种模式的 apply 语义

- **headless（息屏）**：建虚拟屏（客户端分辨率/刷新率）→ 设为主屏 → 禁用全部物理屏。桌面整体迁移到虚拟屏，物理屏熄灭。
- **dual（双屏）**：建虚拟屏 → 按配置排布在物理屏右侧（或指定位置）→ 物理屏保持原样；捕获只抓虚拟屏节点，窗口可在两屏间移动。

两种模式 revert 都是同一动作：撤销虚拟屏会话 + 按快照还原布局。

### 2.6 时序（headless 为例）

```
客户端 /launch
  → nvhttp::launch（无活跃会话）
    → display_device::configure_display        [同步，带超时]
      → 快照当前布局 → 写状态文件
      → Mutter ScreenCast CreateSession + RecordVirtual → PipeWire 节点 ID
      → ApplyMonitorsConfig：虚拟屏为主屏（客户端模式），物理屏禁用
      → 通知看门狗接管监视
    → probe_encoders_for_stream（捕获后端 vdisplay 用已知节点建流）
    → RTSP 会话建立，串流开始
客户端断开 / /cancel / 应用结束
  → display_device::revert_configuration
    → 撤销虚拟屏会话 → 按快照 ApplyMonitorsConfig 还原 → 删状态文件 → 看门狗退出
主进程崩溃
  → 看门狗发现 PID 消失且状态文件存在 → 独立还原布局 → 删状态文件
```

失败处理：apply 任一步失败都回滚到快照并让串流降级为捕获物理屏（若物理屏可用），而不是拒绝连接——与上游“宁可让用户连上再处理”的原则一致。无物理屏且虚拟屏创建失败时才返回 503。

## 3. 构建与打包（Debian 13）

### 3.1 工具链与依赖

上游要求 CMake > 3.25、C++23、GCC 14+（Debian 13 默认 gcc-14，`scripts/linux_build.sh` 对 Debian 13 即选 gcc-14）。CPM 在首次 configure 时拉取锁定版本的源码依赖（Boost 1.89+、FFmpeg 预编译库、libdisplaydevice、wayland/wlr 协议等），需要网络或预置 CPM 缓存；子模块需先 `git submodule update --init --recursive`。

Debian 13 系统包（源自上游 `add_debian_based_deps`，按本项目裁剪标注）：

| 类别 | 包 |
|---|---|
| 基础 | build-essential、gcc-14、g++-14、cmake、ninja-build、git、file、wget |
| 捕获/显示 | libdrm-dev、libgbm-dev、libwayland-dev、libpipewire-0.3-dev、libcap-dev |
| 编码 | libva-dev（系统 libva 与预编译 FFmpeg 必须同源，见上游说明）、libvulkan-dev、glslang-tools |
| 输入 | libevdev-dev、libudev-dev |
| 音频/网络 | libpulse-dev、libopus-dev、libcurl4-openssl-dev、libssl-dev、libminiupnpc-dev、libnuma-dev |
| 系统集成 | libsystemd-dev、systemd-dev、udev、desktop-file-utils、appstream、appstream-util |
| Web UI / 托盘 | npm（构建 Web UI；或用上游预编译 `@lizardbyte/sunshine` 包免 Node）、qt6-base-dev（托盘，可用 `SUNSHINE_ENABLE_TRAY=OFF` 裁剪） |
| 文档/测试 | doxygen、graphviz、python3-jinja2（glad 生成器）；xvfb、xauth、imagemagick（无头测试） |
| X11（可选） | libx11-dev、libxcb1-dev、libxcb-shm0-dev、libxcb-xfixes0-dev、libxfixes-dev、libxrandr-dev、libxtst-dev |

本项目新增依赖：GIO/GLib（`gio-2.0`、`gio-unix-2.0`，上游已因 Portal 引入，`pkg_check_modules(GIO ...)` 为 REQUIRED）——Mutter D-Bus 调用直接用 GDBus，不引入新库。

### 3.2 CMake 选项（第一版建议）

```
-DSUNSHINE_ENABLE_CUDA=ON        # NVENC 零拷贝通路的前提
-DSUNSHINE_ENABLE_PORTAL=ON      # PipeWire 消费层随 Portal/KWin 编入
-DSUNSHINE_ENABLE_DRM=ON         # KMS 备选捕获
-DSUNSHINE_ENABLE_WAYLAND=ON     # wlroots 备选
-DSUNSHINE_ENABLE_VAAPI=ON       # 回退编码
-DSUNSHINE_ENABLE_X11=OFF        # 目标环境纯 Wayland，可裁剪（保留亦可）
-DSUNSHINE_ENABLE_TRAY=OFF       # 无人值守场景不需要托盘，省 Qt 依赖
-DBUILD_DOCS=OFF                 # doxygen 文档非必需
```

注意：`pipewire.cpp` 仅在 `SUNSHINE_ENABLE_KWIN` 或 `SUNSHINE_ENABLE_PORTAL` 时编入；虚拟屏后端依赖它，因此 Portal 必须保持 ON（或为 vdisplay 单独放宽该条件，二选一，后者 diff 更小但改动上游 CMake 逻辑）。

### 3.3 NVIDIA 550 驱动与 CUDA 版本风险

这是构建侧最大的兼容风险，事实如下：

- 上游 CMake 要求 CUDA 编译器 ≥ 12.0（低于直接 FATAL_ERROR）；
- 上游构建脚本默认 CUDA 版本为 **13.5.0**，文档推荐 ~13.1；CUDA 13.x 要求驱动 ≥ 580；
- 目标机器驱动为 **550 系列**，对应 CUDA 12.4；按 CUDA minor version compatibility，12.x 工具链编译的程序可在 550 驱动上运行，13.x 编译的程序不能；
- 官方预编译包按新 CUDA 构建，因此不能直接拿官方包在 550 驱动上跑 CUDA 路径——必须自构建并锁定工具链。

对策：构建环境锁定 **CUDA 12.4 工具链**（满足上游 ≥12.0 下限，架构列表含 sm_75，覆盖 RTX 2060）；FFmpeg 预编译库的 nvcodec 头版本需核对，其要求的最低驱动若高于 550，需在构建时降级 nv-codec-headers 或改用系统 FFmpeg。此项在首次构建时实测验证，列入风险表。

回退方案：`SUNSHINE_ENABLE_CUDA=OFF` 可构建无 CUDA 版，但失去 NvFBC 与 CUDA 零拷贝编码，NVENC 通路随之不可用，只剩 VAAPI/软件编码——仅作兜底，不作目标形态。

### 3.4 Debian 打包

上游已有 CPack DEB 通路（`cmake/packaging/linux.cmake`）：`CPACK_DEBIAN_PACKAGE_DEPENDS` 列明运行时依赖（libcap2、libcurl4、libdrm2、libgbm1、libevdev2、libnuma1、libopus0、libpulse0、libva2、libva-drm2、libwayland-client0、libx11-6、miniupnpc、openssl 等），postinst 脚本做 setcap（KMS 所需 `cap_sys_admin,cap_sys_nice`）；udev 规则 `60-sunshine.rules` 放行 uinput/uhid；systemd user service 模板 `app-<FQDN>.service` 在 graphical-session 后启动。本项目沿用这条通路，改动点：包名与 FQDN 换为本项目标识、增加看门狗的 user service（或由主进程拉起，二选一，倾向主进程拉起以减少安装面）、运行时依赖补 `libpipewire-0.3-0` 与 `libglib2.0-0` 的显式声明（上游依赖表未列，靠传递依赖兜底不稳妥）。

## 4. 配置项设计

沿用上游 `config::video_t` 的结构，在其中新增 `vd_t` 子结构（与现有 `dd_t` 并列），配置文件键名用下划线风格，与上游一致：

| 配置键 | 类型 | 默认 | 说明 |
|---|---|---|---|
| `virtual_display_mode` | `off` / `follow_host` / `none` / `activate` / `primary` / `secondary` / `exclusive`（别名 `dual`/`headless`） | `off` | 总开关与屏幕组合模式，见 docs/DISPLAY_MODES.md；off 时行为与上游一致 |
| `virtual_display_resolution` | `client` / `manual` | `client` | 分辨率策略：跟随客户端请求，或用手动值 |
| `virtual_display_manual_resolution` | `宽x高` | 空 | manual 时生效 |
| `virtual_display_refresh_rate` | `client` / `manual` / `cap` | `client` | 刷新率策略：跟随客户端、手动、或封顶 |
| `virtual_display_max_refresh_rate` | 整数 | 0（不限） | cap 时的上限，防止客户端请求超出编码能力 |
| `virtual_display_scale` | `auto` / 小数 | `auto` | 虚拟屏逻辑缩放。虚拟屏每次会话重建，GNOME 设置里手动选的缩放不保留，由本项在布局应用时写入：auto 按模式宽度选档（≤1920→1.0，>1920→1.25，≥2560→1.5，≥3840→2.0），固定值如 `1.5` 直接用；最终吸附到该模式公布的 supported scales 最近值（Mutter 48 实测 2560x1600 的 150% 为 1.5023…） |
| `virtual_display_position` | `right` / `left` / `above` / `below` | `right` | secondary 模式下目标屏相对物理屏的位置 |
| `virtual_display_restore_on_disconnect` | 布尔 | true | 断开即恢复；false 时保留虚拟屏供重连（与上游 `config_revert_on_disconnect` 语义对齐） |
| `virtual_display_restore_delay` | 毫秒 | 0 | 恢复延迟，吸收短暂断线重连 |
| `virtual_display_watchdog` | 布尔 | true | 是否启用独立看门狗（强烈建议保持开启） |
| `virtual_display_target` | 字符串 | 空（虚拟屏） | 目标显示器 connector 名；空或 `virtual` 为创建虚拟屏 |
| `virtual_display_client_profiles` | 映射 | 空 | 按客户端 `unique_id` 覆盖模式/分辨率/刷新率/目标屏 |
| `adaptive_bitrate` | 布尔 | true | 服务端自适应码率：按客户端丢包反馈（标准协议 IDX_LOSS_STATS）细档调整编码码率，拥塞快降（重度 ×0.70 / 中度 ×0.85 / 轻微 ×0.92）、稳定慢升（5 次无丢包 +6%），上限客户端请求码率、下限 2 Mbps；反馈形态借鉴基地版 ABR 的丢帧比例信号与总预算思路，档位为本项目自定 |

设计原则：

- **默认关闭**：未显式开启时与上游行为完全一致，降低 fork 的行为漂移；
- **模式与策略分离**：模式决定物理屏去留，策略决定虚拟屏参数，互不耦合；
- **恢复策略保守**：默认断开即恢复、看门狗默认开，宁可多恢复一次，不可把用户锁在黑屏外；
- 客户端档案只覆盖、不新增语义，解析失败时回退全局配置并打日志，不拒绝连接。

## 5. 风险表

| # | 风险 | 影响 | 对策 |
|---|---|---|---|
| 1 | CUDA 工具链版本与 550 驱动不匹配（上游默认 13.5） | CUDA/NVENC 通路无法运行 | 构建锁定 CUDA 12.4；首次构建实测；无 CUDA 构建作兜底 |
| 2 | 预编译 FFmpeg 的 nvcodec 头要求更高驱动 | NVENC 初始化失败 | 核对版本，必要时降级 nv-codec-headers 或换系统 FFmpeg |
| 3 | GNOME 会话锁定时 Mutter ScreenCast 拒绝建会话 | 息屏/锁屏状态下无法建虚拟屏 | 明确产品策略：自动登录 + 禁用锁屏，或会话解锁钩子；不静默改用户设置，安装时明示 |
| 4 | apply 异步与捕获探测的时序竞争 | 捕获探测不到虚拟屏，串流失败 | Linux 路径同步 apply 带超时；捕获节点直喂，绕过枚举探测 |
| 5 | 主进程崩溃后物理屏保持禁用 | 用户面对黑屏 | 独立看门狗 + 状态文件 + 手动恢复命令，三重兜底 |
| 6 | 会话期间物理屏热插拔使快照失效 | 恢复布局失败或错乱 | 退化为安全布局（启用全部已连接物理屏）；恢复重试沿用上游语义 |
| 7 | 虚拟屏帧率/延迟未经实测（DMA-BUF modifier 协商失败会回退内存拷贝） | 性能不达预期 | 第一阶段在目标机实测帧率与拷贝路径；modifier 列表与 pipewire.cpp 协商逻辑对齐 |
| 8 | 上游快速演进，fork diff 冲突 | 跟随更新成本上升 | 改动收敛在新增模块 + display_device Linux 分支转调，不碰上游核心逻辑 |
| 9 | CPM 构建期拉取依赖需网络 | 离线构建失败 | 预置 CPM 缓存目录随构建环境分发；锁定 package-lock |
| 10 | Mutter D-Bus 接口随 GNOME 版本变化 | 升级 GNOME 后虚拟屏失效 | 目标锁定 GNOME 48 先行；接口调用做版本探测与明确报错，不静默失败 |

## 6. 关键结论

1. **挂载点现成**：上游 `display_device` 框架的会话钩子（launch/resume/cancel/断开/进程退出）全部接好，Linux 实现为空（返回 `nullptr`）。虚拟屏模块作为 Linux 专属实现挂在这组钩子下，fork diff 最小。
2. **捕获通路现成**：Mutter `RecordVirtual` 给出 PipeWire 节点，喂给上游 `pipewire.cpp` 消费层即可走通 DMA-BUF → CUDA → NVENC 零拷贝链；不走 Portal 选屏，不依赖 KMS plane 抓取。
3. **构建风险集中在 CUDA**：上游默认 CUDA 13.5 与目标机 550 驱动不兼容，必须自构建并锁定 CUDA 12.4 工具链；这是第一阶段首先要实测打通的事项。
