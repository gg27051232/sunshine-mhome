# GNOME 虚拟显示器帧率实测结果

日期：2026-12-27
机器：i5-debian（Debian 13，GNOME 48.7 Wayland，RTX 2060，驱动 550.163.01，无物理显示器）
脚本：`tools/vdisplay-fps-test.py`

## 结论

虚拟屏帧链路跑通：Mutter 虚拟屏 → PipeWire → GStreamer 消费者，
在全屏动画持续制造画面变化时，10 秒计数窗口实测约 **31–33 FPS**
（四次运行：30.70 / 31.50 / 31.58 / 33.29 / 31.39 FPS，均为 1280×720）。
虚拟屏模式标称 1280x720@60.000、caps 协商 `max-framerate=60/1`，
但本次消费者实测未达到 60 FPS，瓶颈未定位（见限制）。

## 方法

1. SSH 登录后 `loginctl unlock-session 2` 解锁会话
   （锁屏时 Mutter 拒绝 ScreenCast CreateSession）。
   注：解锁后 `LockedHint` 仍显示 yes，但 CreateSession 实际可用，
   该提示在无物理显示器时存在滞后/不更新。
2. 脚本经 D-Bus `org.gnome.Mutter.ScreenCast`：
   `CreateSession` → `RecordVirtual(cursor-mode=1, is-platform=true)`
   → 订阅 `PipeWireStreamAdded` → `Start`，拿到 PipeWire node id（64）。
3. GStreamer 管线消费并计数：
   `pipewiresrc path=64 do-timestamp=true ! queue leaky=downstream
   max-size-buffers=4 ! videoconvert ! appsink emit-signals=true
   sync=false max-buffers=2 drop=true`
   （GStreamer 1.26.2，Python gi 绑定；`gst-launch-1.0` 未安装。）
4. 消费者连上、虚拟屏物化后，启动全屏 GTK4 动画窗口
   （移动色条 + 毫秒计数，8ms 定时重绘）持续制造 damage；
   等动画上屏出帧后预热 1 秒，正式计数 10 秒。
5. 清理：停管线、终止动画窗口、ScreenCast Session `Stop`、
   `loginctl lock-session 2`，验证 `LockedHint=yes`，
   且 DisplayConfig 显示 0 台显示器 / 0 个逻辑显示器，虚拟屏已撤销。

## 数据

| 项目 | 值 |
|---|---|
| 虚拟屏 | Meta-0，MetaVendor "Virtual remote monitor" |
| 模式 | 1280x720@60.000（is-current / is-preferred，缩放 1.0） |
| 协商 caps | video/x-raw, format=BGRA, 1280×720, framerate=0/1, max-framerate=60/1 |
| 单帧缓冲 | 3,686,400 字节（1280×720×4） |
| 10 秒帧数 | 307 / 315 / 316 / 333 / 314 |
| FPS | 30.70 / 31.50 / 31.58 / 33.29 / 31.39 |
| PipeWire node id | 64（每次相同） |

管线变体探测结果（同机）：

- `videoconvert`：可出帧，本次计数所用。
- `glupload ! glcolorconvert ! gldownload`：`stream error: unhandled format`。
- raw 直连 appsink：`stream error: target not found`。
- 强制 caps `format=BGRx,width=1280,height=720,framerate=60/1`：
  `stream error: no more input formats`。

## 限制与未验证项

- **未达到 60 FPS 且瓶颈未定位**：候选包括动画窗口 Cairo 软件绘制、
  videoconvert 的 CPU 拷贝、queue/appsink 丢帧策略、Mutter 虚拟屏
  帧 pacing。正式实现走 DMA-BUF → NVENC 零拷贝路径后需复测，
  本次数字只能证明帧链路通、量级约 30 FPS 级，不能当作上限。
- 分辨率是 Mutter 默认的 1280×720，未测按客户端分辨率
  （如 1920×1080）协商建屏；RecordVirtual 本身不带尺寸参数，
  尺寸协商路径（DisplayConfig ApplyMonitorsConfig 改模式等）待验证。
- 未测延迟、光标行为、物理屏息屏/双屏切换与布局恢复
  （无物理显示器，待接回后验证）。
- 锁屏拦截仍是产品级问题：无物理屏时解锁后 LockedHint 不更新，
  但 CreateSession 可用；正式产品需明确解锁/自动登录策略，
  不能静默改登录设置。
- 全程未安装软件包、未改系统设置、未用 sudo；
  仅临时解锁/重新锁屏和临时虚拟屏创建/撤销，测后已恢复锁屏。
