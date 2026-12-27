# 构建指南（Debian 13）

目标环境：Debian 13（trixie）+ GNOME Wayland + NVIDIA RTX 2060（驱动 550 系列）。
本文档的命令已在 Debian 13 机器上实测，关键结论先行：

- **CUDA 锁定 12.4**：Debian 13 的 non-free 组件自带 `nvidia-cuda-toolkit` 12.4.131，正好适配 550 驱动；上游默认的 CUDA 13.5 需要 580+ 驱动，不能用。
- **nvcc 宿主编译器用 gcc-13**：CUDA 12.4 的 nvcc 拒绝 gcc 14（`unsupported GNU version! gcc versions later than 13 are not supported`）。主代码用 gcc-14，单独装 gcc-13/g++-13 只喂给 nvcc，不用 `-allow-unsupported-compiler` 硬闯。
- **CMake 用系统版 3.31.6 即可**：上游 `CMakeLists.txt` 要求 ≥3.24；构建脚本里写的 4.x 是脚本自身的目标版本，手动 configure 不受影响。
- **子模块要手动补**：本仓库以快照方式导入上游，gitlink 未保留，`git submodule update` 无效，需手动克隆 `third-party/lizardbyte-common`（含 googletest）和 `third-party/dockle`，见下文。

## 1. 构建依赖

先启用 non-free 组件（CUDA 工具包在那里）：

```bash
sudo sed -i 's/^Components: main$/Components: main contrib non-free non-free-firmware/' /etc/apt/sources.list.d/*.sources
sudo apt-get update
```

安装依赖（第一版裁剪：关托盘、关 X11、关文档）：

```bash
sudo DEBIAN_FRONTEND=noninteractive apt-get install -y \
  build-essential gcc-14 g++-14 gcc-13 g++-13 \
  cmake ninja-build git file wget pkg-config xz-utils \
  libdrm-dev libgbm-dev libwayland-dev libpipewire-0.3-dev libcap-dev \
  libva-dev libvulkan-dev glslang-tools \
  libevdev-dev libudev-dev \
  libpulse-dev libopus-dev libcurl4-openssl-dev libssl-dev \
  libminiupnpc-dev libnuma-dev \
  libsystemd-dev systemd-dev udev desktop-file-utils \
  appstream appstream-util npm python3-jinja2 libglib2.0-dev \
  nvidia-cuda-toolkit
```

| 类别 | 包 | 说明 |
|---|---|---|
| 工具链 | build-essential、gcc-14、g++-14 | Debian 13 默认 gcc 14.2，C++23 |
| CUDA 宿主编译器 | gcc-13、g++-13 | 只作 nvcc 的 host compiler，见上 |
| 构建系统 | cmake（3.31.6）、ninja-build、pkg-config | |
| CUDA | nvidia-cuda-toolkit（12.4.131，non-free） | nvcc 在 `/usr/bin/nvcc` |
| 捕获/显示 | libdrm-dev、libgbm-dev、libwayland-dev、libpipewire-0.3-dev、libcap-dev | KMS/Portal/PipeWire 通路 |
| 编码 | libva-dev、libvulkan-dev、glslang-tools | VAAPI 回退、Vulkan Video |
| 输入 | libevdev-dev、libudev-dev | |
| 音频/网络 | libpulse-dev、libopus-dev、libcurl4-openssl-dev、libssl-dev、libminiupnpc-dev、libnuma-dev | |
| 系统集成 | libsystemd-dev、systemd-dev、udev、desktop-file-utils、appstream、appstream-util | 打包校验与 user service |
| Web UI / 生成器 | npm、python3-jinja2、libglib2.0-dev | Web UI 构建、glad 生成、GDBus |

不需要的（与上游全量清单的差异）：`qt6-base-dev`（托盘已关）、X11 系列 `-dev` 包（纯 Wayland）、`doxygen`/`graphviz`（文档已关）、`xvfb`/`xauth`/`imagemagick`（无头测试用，跑单测时再装）。

configure 时 CPM 会联网拉取锁定版本的源码依赖（Boost、预编译 FFmpeg、libdisplaydevice 等）到构建目录 `_deps/`，首次需要网络；FFmpeg 预编译包来自上游 build-deps 发布，含 nvcodec 头，其最低驱动要求需在目标机上实测 NVENC 初始化确认（见 §5）。

## 2. 源码与子模块

```bash
git clone https://github.com/gg27051232/sunshine-mhome.git
cd sunshine-mhome
# 快照导入未保留 gitlink，手动补子模块：
cd third-party
git clone --recursive https://github.com/LizardByte/lizardbyte-common.git
git clone https://github.com/LizardByte/dockle.git
cd ..
```

缺 `lizardbyte-common` 时 configure 会在 `tests/CMakeLists.txt` 处报 googletest 目录不存在，这是已知的导入方式代价，不是代码问题。

## 3. Configure

```bash
cmake -S . -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=gcc-14 -DCMAKE_CXX_COMPILER=g++-14 \
  -DSUNSHINE_ENABLE_CUDA=ON \
  -DCMAKE_CUDA_COMPILER=/usr/bin/nvcc \
  -DCMAKE_CUDA_HOST_COMPILER=g++-13 \
  -DSUNSHINE_ENABLE_PORTAL=ON \
  -DSUNSHINE_ENABLE_KWIN=ON \
  -DSUNSHINE_ENABLE_DRM=ON \
  -DSUNSHINE_ENABLE_WAYLAND=ON \
  -DSUNSHINE_ENABLE_VAAPI=ON \
  -DSUNSHINE_ENABLE_X11=OFF \
  -DSUNSHINE_ENABLE_TRAY=OFF \
  -DBUILD_DOCS=OFF
```

关键选项说明：

- `SUNSHINE_ENABLE_PORTAL=ON` 必须开：PipeWire 帧消费层（`pipewire.cpp`）只随 Portal/KWin 后端编入，虚拟屏捕获依赖它。
- `SUNSHINE_ENABLE_CUDA=ON` 是 NVENC 零拷贝通路的前提；configure 输出应含 `CUDA Compiler Version: 12.4.131` 与架构列表含 `75`（RTX 2060 = sm_75）。CUDA 12.4 的架构列表为 50–90，不含 12.8+ 的新架构，属正常。
- `CMAKE_CUDA_HOST_COMPILER=g++-13` 不能省，原因见文首。

## 4. 编译与打包

```bash
cmake --build build -j "$(nproc)"
cpack -G DEB --config ./build/CPackConfig.cmake
```

DEB 走上游 CPack 通路（`cmake/packaging/linux.cmake`）：运行时依赖含 libcap2、libcurl4、libdrm2、libgbm1、libevdev2、libnuma1、libopus0、libpulse0、libva2、libva-drm2、libwayland-client0、libx11-6、miniupnpc、openssl|libssl3 等；postinst 做 setcap（KMS 的 `cap_sys_admin,cap_sys_nice`）；udev 规则放行 uinput/uhid；systemd user service 随包安装。

注意：运行时依赖表未显式声明 `libpipewire-0.3-0` 与 `libglib2.0-0`，在已装 GNOME 的目标机上两者必然存在，但打包定版时应补声明，不靠传递依赖兜底。

在目标机安装：

```bash
sudo apt install ./sunshine-*.deb
systemctl --user enable --now app-dev.lizardbyte.app.Sunshine.service  # 服务名以包内实际 unit 为准
```

## 5. 550 驱动兼容说明

- CUDA 12.4 工具链编译的程序按 minor version compatibility 可在 550 驱动上运行；CUDA 13.x 编译的程序要求 580+，官方预编译包因此不能直接用，必须自构建——本文档即为此而写。
- 构建机不需要 GPU：nvcc 只编译不运行，DEB 产出后装到目标机即可。无 GPU 机器上无法验证 NVENC 初始化与编码，首次装机必须实测：看日志中编码器探测是否选中 `*_nvenc`、虚拟屏帧是否走 DMA-BUF→CUDA 零拷贝。
- 预编译 FFmpeg 的 nvcodec 头若要求高于 550 的驱动，症状是 NVENC 初始化失败而 VAAPI/软件编码可用；对策是降级 nv-codec-headers 重编 FFmpeg 或改用系统 FFmpeg。此项待目标机实测后回填结论。
- 兜底形态：`-DSUNSHINE_ENABLE_CUDA=OFF` 可构建无 CUDA 版（失去 NvFBC 与 CUDA 零拷贝编码），仅作故障隔离用。

## 6. 在目标机上构建 vs 容器构建

两条路线产出的 DEB 相同（都是 Debian 13 环境编译），区别在污染与省事程度：

| | 目标机直接构建 | debian:13 容器构建 |
|---|---|---|
| 准备 | 装全部构建依赖（含 CUDA 工具包约数 GB）到目标机 | 容器镜像内装依赖，目标机零污染 |
| sudo | 装依赖需一次 sudo | 容器内 root，目标机装 DEB 时才 sudo |
| 构建速度 | 目标机 CPU/内存规格决定 | 构建机规格决定，可用更强的机器 |
| 产物可用性 | 直接装 | DEB 拷到目标机装，依赖同为 Debian 13 仓库版本，可直接装 |
| 风险 | 构建依赖与日常系统混装，卸载要清理 | 容器需能访问网络拉 CPM 依赖；镜像层缓存可复用 |

推荐：**容器或专用构建机产出 DEB，目标机只装包**。构建依赖（尤其 CUDA 工具包）体积大、与运行无关，不值得进目标机的系统；DEB 的运行时依赖在目标机上由 apt 自动解决。目标机直接构建只在调试迭代、需要本机快速改代码重编时用。

容器构建示例（Docker 或 Podman 均可）：

```bash
docker run --rm -v "$PWD":/src -w /src debian:13 bash -c '
  sed -i "s/^Components: main$/Components: main contrib non-free non-free-firmware/" /etc/apt/sources.list.d/*.sources &&
  apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y <§1 依赖清单> &&
  cmake -S . -B build -G Ninja <§3 选项> &&
  cmake --build build -j "$(nproc)" &&
  cpack -G DEB --config ./build/CPackConfig.cmake'
```

## 7. 实测记录

- 2026-12-27，Debian 13 构建机（4 vCPU / 8 GiB，无 GPU）：依赖按 §1 安装成功，`nvcc` 为 CUDA 12.4.131，cmake 3.31.6，gcc 14.2。
- 首次 configure 因 nvcc 拒绝 gcc-14 宿主编译器失败，改 `CMAKE_CUDA_HOST_COMPILER=g++-13` 后通过；中途因缺 `lizardbyte-common` 子模块在 tests 处失败，手动克隆补齐后 configure 完整通过，CUDA 架构列表含 sm_75。
- 完整编译成功：423 个构建目标全部通过（含 Web UI 与单元测试二进制），`sunshine` 可执行文件约 75 MB；`cpack -G DEB` 成功产出 `sunshine_0.0.0-<commit>_amd64.deb`（约 15 MB）。构建机无 GPU，NVENC 运行时验证待目标机装机实测。
- 增量编译曾暴露虚拟屏模块一处变量遮蔽 bug（局部变量 `error` 遮蔽 `BOOST_LOG(error)` 的日志级别名），已修复；教训：模块内日志宏的级别名不得用作局部变量名。
