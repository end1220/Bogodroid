# H700 视频硬解探测（2026-09-17）

## 结论

当前 Bogodroid/FiveHearts **不接 H700 VPU**。P1 已采用 FFmpeg 软解 +
I420 三平面上传 + GLES YUV→RGB：854×480 实测约 23–28fps，已足以继续验证游戏。

硬件具备 Cedar 视频引擎，但当前 64 位运行环境没有一条可直接复用的用户态解码链：

- 有 `/dev/cedar_dev` 和 `/dev/ion`；
- 内核启用 `CONFIG_VIDEO_ENCODER_DECODER_SUNXI=y`，但
  `CONFIG_V4L_MEM2MEM_DRIVERS` 未启用；
- `/sys/class/video4linux` 只有 CSI/ISP/scaler 子设备，没有 decoder M2M 节点；
- 系统 `/usr/bin/ffmpeg` 只列出 `drm` hwaccel，H.264 只有普通软件 decoder；
- `/usr/bin/mpv --hwdec=help` 没列出可用的具体硬解后端；
- 供应商目录有 32 位 ARM `xplayerdemo2`，其 ELF 依赖 CedarX
  `libvdecoder.so`、`libVE.so`、`libMemAdapter.so` 等，但当前系统路径未找到这些库；
- Ports 实际视频入口 `FFplay.sh` 调用 32 位 bundled `ffplay`，显式
  `-vf scale=640:-2`；二进制没有 Cedar/vdecoder 依赖。它的流畅不能作为 VPU 已打通的证据。

因此当前判定为 **No-Go（直接接入）**：不能从 64 位 unityloader 使用缺失的 32 位
CedarX ABI，也没有 V4L2 request/M2M 可接 FFmpeg。

## 若以后重开

满足以下任一前置条件再继续：

1. 获得与 H700 固件匹配的 **aarch64 CedarX** 头文件和运行库；
2. 内核/FFmpeg 补齐 stateless V4L2 request 或 V4L2 M2M H.264 decoder；
3. 独立 32 位解码进程可稳定输出 DMA-BUF，并定义跨进程 fd/同步协议。

Go 阶段还必须验证：

- 解码输出为 NV12/I420 DMA-BUF，时间戳和 seek 正确；
- `EGL_EXT_image_dma_buf_import` 可把它导入 Mali；
- fence/缓存一致性正确，连续播放无撕裂、泄漏和句柄增长；
- 相比当前 P1 的 CPU、功耗和帧率收益足以覆盖维护一套专有 ABI 的成本。

在这些条件出现前，推荐路线是 P1 GPU 色转 + APK 构建前离线转成
854×480@30、低参考帧 H.264。

## 2026-11-04 复核（Anbernic H700 实机，内核 4.9.170）

起因：FiveHearts 上 720p30 剧情视频软解吃满 CPU（单帧 `decode=20.7 ms`），
audio 出现 underrun，想改用 VPU。复核结论：**仍然 No-Go，且本次把 ABI 摸清了一层。**

新证据：

- `cedar_ve` 是**内建**驱动（`/sys/module/cedar_ve/version = 0.01alpha`），不是模块；
  `/dev/cedar_dev` = char 150:0，树里还有 `/dev/ion`、`/dev/sunxi-reg`、`/dev/mem`；
- 内核配置：`CONFIG_VIDEO_ENCODER_DECODER_SUNXI=y` 但
  `# CONFIG_V4L_MEM2MEM_DRIVERS is not set` —— 依旧没有任何 V4L2 decoder 节点，
  `/sys/class/video4linux` 只有 13 个 CSI/ISP `v4l-subdev*`；
- 全盘（`/`、`/mnt/vendor`、`/mnt/mmc`、`/mnt/data`）搜 `libvdecoder*/libVE*/libcedar*`
  **一个都没有**；`/mnt/vendor/bin/video/xplayerdemo2` 是 32 位 ARM（ELF class 1），
  `strings` 里明确依赖 `libvdecoder.so`/`libVE.so`，路径还留着厂商构建目录
  `/home/cc/cc_share/h700/release/rg35xxsp/test/ubuntu/media/libcedarx/...`
  —— 说明厂商那边存在 **aarch64 ubuntu 版的 libcedarc**，只是没随这台机器出厂；
- ioctl 指纹（`hwtools/cedar_probe2.cpp`，子进程隔离 + 超时）：扫 0x000–0x040，
  **只有 `cmd=0x002` 返回 0**，其余全部 `EPERM`（不是 ENOTTY），
  另有一条命令会直接阻塞在内核 `compat_cedardev_ioctl` 里进入 D 状态；
  说明这不是 linux-sunxi 老的 `IOCTL_ENGINE_REQ` 编号体系，结构体 ABI 也对不上；
- `/dev/kmem` 不认内核虚拟地址，`/dev/mem` 走
  `paddr = vaddr - 0xffffff8000000000 + 0x40000000` 读到的是 0xFF 填充，
  所以暂时没法把 `cedardev_ioctl` 的机器码 dump 出来反汇编（工具留在
  `hwtools/kdump.py`，换对映射基址即可复用）。

要真正走通，缺的就是一样东西：**与这台固件匹配的 aarch64 libcedarc**
（`libvdecoder.so` / `libVE.so` / `libMemAdapter.so` / `libcdc_base.so`）。
CedarC 的 H.264 语法解析、参考帧管理和 VE 寄存器编程都在**用户态**这些库里，
内核只负责引擎调度，所以「自己写个 C++ 直接 ioctl 解码」这条路不成立。
下一步建议去捞 H700 的 Ubuntu/Android 固件包（厂商那条路径说明构建产物存在）。


## 2026-11-04 硬解 spike 成功（推翻上面的 No-Go）

拿到源码后在掌机上原生编译 libcedarc，**H.264 硬解已经跑通**，解码结果逐帧正确。

链路细节（都很关键，少一步就不工作）：

1. 源码：[CalvinXu17/libcedarc](https://github.com/CalvinXu17/libcedarc)（A133 的 GNU/Linux glibc 移植）
   + [aodzip/libcedarc](https://github.com/aodzip/libcedarc)（上游源码、预编译库）。
   在 H700 上用板载 gcc 11 原生构建，宏用 README 给的
   `CONF_KERNEL_VERSION_4_9 / CONF_KERN_BITWIDE=64 / CONF_USE_IOMMU / CONF_PIE_AND_NEWER`，
   但**要去掉 `CONFIG_VE_IPC_ENABLE`**（那是 Android 独立 VE 进程用的，Linux 上没有）。
2. 只需编 `base` / `memory` / `vdecoder` 三个子目录；`openmax` 源码缺失，
   把 `configure.ac` 的 `AC_CONFIG_SRCDIR` 改指 `config.mk`，并 `autoreconf -fi` 补 `install-sh`。
3. **`AddVDPlugin()` 必须在 `InitializeVideoDecoder()` 之前调用**：它读 `/proc/self/maps`
   找到 `libvdecoder.so` 的路径，然后 `scandir` 该目录、`dlopen` 里面的 `libaw*.so`
   注册格式节点。插件不和 `libvdecoder.so` 放同一目录，就会出现
   `format '115' support!` + `unsupported format H264`。
4. 解码循环：`RequestVideoStreamBuffer → memcpy → SubmitVideoStreamData →
   DecodeVideoStream`，返回 1/3 时用 **`RequestPicture`**（不是 `NextPictureInfo`）
   取帧，再 `ReturnPicture`；用 `NextPictureInfo` + `ReturnPicture` 会报
   "not one of this FBM"。
5. 输出 `ePixelFormat = 4` 即 **YV12**（`pData0=Y, pData1=V, pData2=U`，stride 1280）。

实测（`Intro.mp4` 抽出的 6.49 MB Annex-B 裸流，1280×720@30）：

| 指标 | 软解（FFmpeg） | 硬解（CedarC） |
|---|---|---|
| 单帧耗时 | 20.7 ms | **5.2 ms** |
| 帧率 | ~48 fps | **~190 fps** |
| 引擎初始化 | — | 2–3 ms |
| 1192 帧总耗时 | — | 6.17 s |

已知小问题：`DestroyVideoDecoder` 之后的库析构会 segfault（解码本身和 destroy 都正常），
集成时用 `_exit()` 或干脆不 destroy 即可。

工具都在 `D:\Locke\gitee\LinuxArmPorts\fivehearts_port_stage\hwtools\`：
`build_cedarc.sh`（设备端构建）、`cedartest_v2.c`（解码验证程序）。
