#!/usr/bin/env python3
"""GNOME 虚拟显示器帧率实测。

通过 org.gnome.Mutter.ScreenCast 的 RecordVirtual 创建虚拟屏，
用 GStreamer pipewiresrc 消费 PipeWire 帧并计数；同时启动一个
全屏 GTK 动画窗口持续制造画面变化（damage），避免静态桌面无新帧。

用法（在目标机 GNOME Wayland 会话内）：
    XDG_RUNTIME_DIR=/run/user/1000 \
    DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1000/bus \
    WAYLAND_DISPLAY=wayland-0 \
    python3 vdisplay-fps-test.py --seconds 10

注意：锁屏状态下 Mutter 会拒绝 CreateSession，运行前需先解锁会话，
测完由调用方重新锁屏。本脚本只创建/销毁临时虚拟屏，不改系统设置。
"""
import argparse
import json
import os
import subprocess
import sys
import threading
import time

import gi

gi.require_version("Gio", "2.0")
gi.require_version("GLib", "2.0")
gi.require_version("Gst", "1.0")
from gi.repository import Gio, GLib, Gst  # noqa: E402

SCREENCAST_DEST = "org.gnome.Mutter.ScreenCast"
SCREENCAST_PATH = "/org/gnome/Mutter/ScreenCast"


def run_animation_window():
    """全屏动画窗口：每帧重绘移动色条，持续产生 damage。"""
    gi.require_version("Gtk", "4.0")
    from gi.repository import Gtk

    start = time.monotonic()

    def on_draw(area, cr, width, height):
        t = time.monotonic() - start
        cr.set_source_rgb(0.05, 0.05, 0.10)
        cr.paint()
        # 多条横向移动的色条，覆盖大面积画面
        colors = [(0.9, 0.3, 0.2), (0.2, 0.8, 0.3), (0.2, 0.4, 0.95),
                  (0.95, 0.8, 0.2), (0.8, 0.3, 0.9)]
        bar_h = max(20, height // 8)
        for i, (r, g, b) in enumerate(colors):
            x = ((t * (300 + i * 170)) % (width + 400)) - 200
            cr.set_source_rgb(r, g, b)
            cr.rectangle(x, i * bar_h + 10, 360, bar_h - 20)
            cr.fill()
        # 左上角毫秒计数，保证每帧内容不同
        cr.set_source_rgb(1, 1, 1)
        cr.select_font_face("monospace")
        cr.set_font_size(48)
        cr.move_to(30, 70)
        cr.show_text(f"{int(t * 1000)} ms")

    def on_activate(app):
        win = Gtk.ApplicationWindow(application=app)
        area = Gtk.DrawingArea()
        area.set_draw_func(on_draw)
        win.set_child(area)
        win.fullscreen()
        win.present()

        def tick():
            area.queue_draw()
            return GLib.SOURCE_CONTINUE

        GLib.timeout_add(8, tick)

    app = Gtk.Application(application_id="org.mhome.vdisplay.fpstest")
    app.connect("activate", on_activate)
    return app.run([])


class FrameCounter:
    def __init__(self):
        self.lock = threading.Lock()
        self.count = 0
        self.first_ts = None
        self.last_ts = None
        self.caps = None
        self.sizes = set()

    def on_sample(self, sink):
        sample = sink.emit("pull-sample")
        if sample is None:
            return Gst.FlowReturn.OK
        now = time.monotonic()
        caps = sample.get_caps()
        buf = sample.get_buffer()
        with self.lock:
            self.count += 1
            if self.first_ts is None:
                self.first_ts = now
            self.last_ts = now
            if caps is not None:
                self.caps = caps.to_string()
            if buf is not None:
                self.sizes.add(buf.get_size())
        return Gst.FlowReturn.OK

    def snapshot(self):
        with self.lock:
            return (self.count, self.first_ts, self.last_ts,
                    self.caps, sorted(self.sizes))


def pump(seconds):
    """跑 GLib 主上下文 seconds 秒（处理 D-Bus 信号等）。"""
    ctx = GLib.MainContext.default()
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        ctx.iteration(False)
        time.sleep(0.005)


PIPELINE_VARIANTS = [
    # 已实测可出帧（i5-debian, GNOME 48.7, GStreamer 1.26.2）
    ("videoconvert",
     "pipewiresrc path={node} do-timestamp=true ! queue leaky=downstream "
     "max-size-buffers=4 ! videoconvert ! appsink name=sink "
     "emit-signals=true sync=false max-buffers=2 drop=true"),
    # 以下为备选，实测在该机上分别报 unhandled format / target not found /
    # no more input formats，仅保留作其他环境兜底
    ("glconvert",
     "pipewiresrc path={node} do-timestamp=true ! queue leaky=downstream "
     "max-size-buffers=4 ! glupload ! glcolorconvert ! gldownload ! "
     "videoconvert ! appsink name=sink emit-signals=true sync=false "
     "max-buffers=2 drop=true"),
    ("raw-appsink",
     "pipewiresrc path={node} do-timestamp=true ! queue leaky=downstream "
     "max-size-buffers=4 ! appsink name=sink emit-signals=true "
     "sync=false max-buffers=2 drop=true"),
    ("caps60-videoconvert",
     "pipewiresrc path={node} do-timestamp=true ! "
     "video/x-raw,format=BGRx,width=1280,height=720,framerate=60/1 ! "
     "queue leaky=downstream max-size-buffers=4 ! videoconvert ! "
     "appsink name=sink emit-signals=true sync=false "
     "max-buffers=2 drop=true"),
]


def try_pipeline(name, template, node_id, probe_seconds=4.0):
    """启动一条管线并探测是否出帧；返回 (pipeline, counter, error)。"""
    counter = FrameCounter()
    pipeline = Gst.parse_launch(template.format(node=node_id))
    sink = pipeline.get_by_name("sink")
    sink.connect("new-sample", counter.on_sample)
    bus = pipeline.get_bus()
    pipeline.set_state(Gst.State.PLAYING)
    error = None
    end = time.monotonic() + probe_seconds
    while time.monotonic() < end:
        msg = bus.timed_pop_filtered(
            100 * Gst.MSECOND, Gst.MessageType.ERROR | Gst.MessageType.EOS)
        if msg is not None:
            if msg.type == Gst.MessageType.ERROR:
                err, debug = msg.parse_error()
                error = f"{err.message} | {debug}"
            else:
                error = "EOS"
            break
        if counter.snapshot()[0] >= 5:
            break
    return pipeline, counter, error


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--seconds", type=float, default=10.0,
                        help="正式计数时长（秒），默认 10")
    parser.add_argument("--animate-window", action="store_true",
                        help=argparse.SUPPRESS)
    args = parser.parse_args()

    if args.animate_window:
        return run_animation_window()

    Gst.init(None)
    result = {"ok": False}
    bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
    session_path = None
    pipeline = None
    anim = None
    try:
        # 1. 创建 ScreenCast 会话 + 虚拟屏
        reply = bus.call_sync(
            SCREENCAST_DEST, SCREENCAST_PATH, SCREENCAST_DEST,
            "CreateSession", GLib.Variant("(a{sv})", ({},)),
            GLib.VariantType("(o)"), Gio.DBusCallFlags.NONE, 10000, None)
        (session_path,) = reply.unpack()
        result["session_path"] = session_path

        props = {
            "cursor-mode": GLib.Variant("u", 1),
            "is-platform": GLib.Variant("b", True),
        }
        reply = bus.call_sync(
            SCREENCAST_DEST, session_path,
            "org.gnome.Mutter.ScreenCast.Session", "RecordVirtual",
            GLib.Variant("(a{sv})", (props,)),
            GLib.VariantType("(o)"), Gio.DBusCallFlags.NONE, 10000, None)
        (stream_path,) = reply.unpack()
        result["stream_path"] = stream_path

        node_holder = {}

        def on_signal(conn, sender, path, iface, signal, params):
            (node_id,) = params.unpack()
            node_holder["node_id"] = node_id

        sub_id = bus.signal_subscribe(
            SCREENCAST_DEST, "org.gnome.Mutter.ScreenCast.Stream",
            "PipeWireStreamAdded", stream_path, None,
            Gio.DBusSignalFlags.NONE, on_signal)

        bus.call_sync(
            SCREENCAST_DEST, session_path,
            "org.gnome.Mutter.ScreenCast.Session", "Start",
            None, None, Gio.DBusCallFlags.NONE, 10000, None)

        deadline = time.monotonic() + 10
        while "node_id" not in node_holder and time.monotonic() < deadline:
            pump(0.1)
        bus.signal_unsubscribe(sub_id)
        if "node_id" not in node_holder:
            raise RuntimeError("10 秒内未收到 PipeWireStreamAdded 信号")
        node_id = node_holder["node_id"]
        result["pipewire_node_id"] = node_id
        print(f"虚拟屏 PipeWire node id = {node_id}", flush=True)

        # 2. 依次尝试管线变体，直到出帧（消费者连上后虚拟屏才物化）
        attempts = []
        counter = None
        for name, template in PIPELINE_VARIANTS:
            pipeline, counter, error = try_pipeline(name, template, node_id)
            frames = counter.snapshot()[0]
            attempts.append({"variant": name, "probe_frames": frames,
                             "error": error})
            print(f"管线 {name}: 探测帧数={frames} error={error}",
                  flush=True)
            if frames >= 5 and error is None:
                result["pipeline_variant"] = name
                break
            pipeline.set_state(Gst.State.NULL)
            pipeline = None
            counter = None
        result["attempts"] = attempts
        if pipeline is None:
            raise RuntimeError("所有管线变体都未出帧，见 attempts")

        # 3. 虚拟屏已物化，再启动动画窗口制造 damage
        env = dict(os.environ)
        anim_log = open("/tmp/vdisplay-anim.log", "wb")
        anim = subprocess.Popen(
            [sys.executable, os.path.abspath(__file__), "--animate-window"],
            env=env, stdout=anim_log, stderr=anim_log)
        # 等动画窗口上屏并开始持续出帧（最多 8 秒）
        base = counter.snapshot()[0]
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            pump(0.25)
            if counter.snapshot()[0] - base >= 30:
                break
        result["frames_after_anim_launch"] = counter.snapshot()[0] - base
        try:
            reply = bus.call_sync(
                "org.gnome.Mutter.DisplayConfig",
                "/org/gnome/Mutter/DisplayConfig",
                "org.gnome.Mutter.DisplayConfig", "GetCurrentState",
                None, None, Gio.DBusCallFlags.NONE, 5000, None)
            result["displayconfig_state"] = str(reply.unpack())[:2000]
        except Exception as exc:  # noqa: BLE001
            result["displayconfig_error"] = str(exc)
        print(f"动画窗口启动后新增帧: "
              f"{result['frames_after_anim_launch']}", flush=True)

        # 4. 预热 1 秒后正式计数
        pump(1.0)
        c0, _, _, _, _ = counter.snapshot()
        t0 = time.monotonic()
        pump(args.seconds)
        t1 = time.monotonic()
        c1, first_ts, last_ts, caps, sizes = counter.snapshot()

        frames = c1 - c0
        elapsed = t1 - t0
        result.update({
            "ok": frames > 0,
            "measure_seconds": round(elapsed, 3),
            "frames": frames,
            "fps": round(frames / elapsed, 2) if elapsed else None,
            "caps": caps,
            "buffer_sizes": sizes,
            "total_frames_including_probe": c1,
        })
        print(f"正式计数: {frames} 帧 / {elapsed:.2f} 秒 "
              f"= {frames / elapsed:.2f} FPS", flush=True)
        print(f"caps: {caps}", flush=True)
    except Exception as exc:  # noqa: BLE001 - 结果文件要记录原始错误
        result["error"] = f"{type(exc).__name__}: {exc}"
        print(f"失败: {result['error']}", flush=True)
    finally:
        if pipeline is not None:
            pipeline.set_state(Gst.State.NULL)
        if anim is not None:
            anim.terminate()
            try:
                anim.wait(timeout=5)
            except subprocess.TimeoutExpired:
                anim.kill()
        if session_path is not None:
            try:
                bus.call_sync(
                    SCREENCAST_DEST, session_path,
                    "org.gnome.Mutter.ScreenCast.Session", "Stop",
                    None, None, Gio.DBusCallFlags.NONE, 5000, None)
                result["session_stopped"] = True
            except Exception as exc:  # noqa: BLE001
                result["session_stop_error"] = str(exc)
        pump(0.5)

    print("RESULT_JSON " + json.dumps(result, ensure_ascii=False))
    return 0 if result.get("ok") else 1


if __name__ == "__main__":
    sys.exit(main())
