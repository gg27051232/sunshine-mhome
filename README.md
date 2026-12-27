# Sunshine 万家版（Sunshine MHome Edition）

面向 Linux 的 Sunshine 增强分支，以虚拟显示器为核心功能：远程连接时创建一块虚拟屏，物理显示器可以关闭，或与物理屏组成双屏使用。

A Linux-focused fork of [Sunshine](https://github.com/SunshineStream/Sunshine), built around virtual displays: create a virtual monitor for remote sessions, turn the physical display off, or run it side by side as a second screen.

> 状态：早期开发中，尚无可用发行版。
> Status: early development. No usable release yet.

## 为什么做这个项目

Sunshine 官方版对 Linux 支持良好，但没有虚拟显示器功能；带虚拟屏的增强分支（Apollo、Foundation Sunshine）只支持 Windows。Linux 上需要一块能在远程会话中按需创建、按客户端分辨率适配、断开后自动撤销的虚拟屏，并保证物理显示布局在任何情况下都能恢复。

## 核心功能（第一版）

- **六种屏幕组合模式**：跟随主机、无操作、激活、主屏串流、副屏串流、仅启用指定显示器，与 Moonlight V+ 类客户端的设置页对应；目标显示器可为按客户端分辨率创建的虚拟屏，也可指定物理屏。仅启用指定显示器即息屏接管（旧称 Headless），副屏串流即双屏（旧称 Dual）。详见 docs/DISPLAY_MODES.md。
- **布局保险**：连接前保存显示布局快照；进程崩溃时由看门狗恢复物理屏；提供手动恢复命令。
- **编码**：NVENC 优先，兼容 550 系 NVIDIA 驱动；VAAPI 与软件编码兜底。
- **输入与音频**：键盘、鼠标（绝对/相对）、手柄、桌面声音。
- **每客户端档案**：按客户端记忆分辨率、刷新率、缩放与显示模式。
- **打包**：Debian `.deb` 与 systemd 用户服务。

首个目标环境：Debian 13 + GNOME Wayland + NVIDIA。其他桌面环境在核心功能稳定后扩展。

## 路线图

### 第二版

- 双向剪贴板同步
- 文件传输
- 远程麦克风
- USB 设备转发（基于 usbip，仅限已配对客户端，设备类型白名单）
- 自适应码率增强
- 多客户端同桌面
- DualSense 完整反馈
- 触控笔与触摸输入
- 桌面控制面板

### 待评估

- 掌机模拟（Linux 上的等价实现方式待调研）

### 明确不做

- HDR Vivid / 杜比视界全链路
- RTX HDR
- PyroWave 编码
- Windows 主机端（Windows 上请使用 Foundation Sunshine 等现有方案）
- Flatpak 包（虚拟屏需要访问 KMS、uinput 等宿主机接口，沙盒模型不适用）

## 实现思路

- 以官方 Sunshine 为代码地基，继承串流、编码、配对与 Web UI。
- 全部使用 C++ 实现。虚拟显示器与串流会话生命周期深度耦合（建屏、PipeWire 节点交接、捕获源切换、输入坐标偏移、断开恢复），同进程实现可避免跨进程通信的竞态与版本对齐成本。
- 虚拟屏逻辑做成边界独立的显示管理模块，接口按可拆分设计；崩溃恢复由独立的看门狗进程负责，依据布局快照文件恢复物理显示，不与主进程同生共死。
- GNOME 下通过 Mutter 的 ScreenCast 接口（`RecordVirtual`）创建虚拟显示器，画面经 PipeWire 捕获；物理输出的开关与布局恢复通过 Mutter DisplayConfig 接口完成。
- 借鉴 Zenith 的虚拟屏模式设计（Headless / Dual、空闲显卡接口挂载 EDID、EVDI 兜底）。
- 借鉴 Foundation Sunshine 的增强功能清单与客户端协议（剪贴板、文件、麦克风等）。

可行性已在无物理显示器的 Debian 13 + GNOME 48.7 + RTX 2060 环境中初步验证：虚拟显示器可通过 Mutter 接口创建并出现在显示布局中，PipeWire 视频节点正常建立。帧率、延迟与 NVENC 零拷贝路径仍在验证中。

## 致谢与许可

本项目基于以下开源项目，遵循 GPL-3.0 许可：

- [Sunshine](https://github.com/SunshineStream/Sunshine)（SunshineStream）
- [Foundation Sunshine](https://github.com/AlkaidLab/foundation-sunshine)（AlkaidLab）
- [Zenith](https://github.com/jacksonpate/zenith)（jacksonpate）

本项目使用独立的名称与图标，与上述项目无隶属关系。
