# FiveHearts — 运行、复现与视频桥

> 本文档记录 FiveHearts（`com.fivehearts.offline`，Unity 2022.3.62f2，arm64）在这套
> loader 上的**两种运行方式**（掌机 / Docker 容器）、**VideoPlayer 视频桥的架构**，
> 以及 2026-09-16 定位到的「视频黑屏但解码正常」根因与修法。
>
> 掌机运行方式最早是会话里手敲出来的，这里固化，不要再凭记忆拼命令。
>
> 视频黑屏、面板偏移已修复；`textureMaxDim` 误缩 RenderTexture 导致的裁切目前用
> `textureMaxDim = 0` **绕过**（正经修法仍待做；关键判据见本文 §4.6 B）。

## 当前结论（先看）

TrimUI 1.0.6 的固件硬解、单游戏启动设置及复测见[第 11 节](#trimui-cedar)。
大厅首次加载停顿和剧情多轨配音卡顿修复见[第 12 节](#trimui-audio)。
内嵌启动视频的版本及真机验收见[第 13 节](#trimui-startup)。
MiniLoong 的 FFmpeg 6.1 / h264_rkmpp 视频硬解见[第 14 节](#miniloong)。
FiveHearts2 试玩版的 MiniLoong 安装包见[第 15 节](#fivehearts2-miniloong)。

**已可用**：游戏可启动；视频可见且颜色正常；`yuv_gpu` 已把 I420→RGBA 从 CPU
移到 GLES；异步 decode worker 已上机，720p 高复杂度 intro 从同步基线 12–15fps
升到 20.6–21.0fps，后续 clip 可到 29–31fps。上机默认改为**中间态日志**
（`BD_ENABLE_LOG=ON`，TRACE/VERBOSE 关）：LOG 层保留 `[BD-MEM]`、`publish`、
`swap`、codec 周期摘要、worker 启停、`[STUB-MISS]`；逐帧 blit / upload /
guest step / luma / handoff 等已降到 `BD_DEBUG`（需 TRACE）。精简到此为止，
不再为再压行数继续砍。

**主动 seek 已验收**（2026-09-18）：`SimpleVideoPlayer` SeekProbe 掌机实测 —
D-Pad 跳转、`decode worker` flush/restart、稳态 `publish≈19–20 fps`、
`drop=0`、`exited (0)`；事件写入 `conf/seekprobe.log`（IL2CPP Release 的
`Debug.Log` 进不了 loader stderr）。

**片源分辨率**：最终保留 **1280×720**（见 §4.5）。目标掌机不止 640×480，
还有 **960×720** 等面板；不要为单机把片源压到「刚好等于当前 drawable」。
软解成本由异步 worker + `yuv_gpu` 承担；更小分辨率只作可选性能档，不是默认。

**仍待解决（§4.6 B）**：

1. **`textureMaxDim` 正确识别 RenderTarget**：当前只能设为 `0` 绕过裁切，尚未兼得
   纹理省内存与 RT 尺寸正确。修法见该节。

**暂缓**：H700 硬解接口不通（CedarX 缺失，见 spike）。  
**已关闭**：「稍微偏白」——后续游玩与抓帧均未再出现，不再跟进（原 §4.4）。

---

## 0. 两种运行方式各自适合什么

| 方式 | 命令入口 | 适合 |
|---|---|---|
| 掌机 | `scripts/fivehearts_launch.sh`（Dropbeak 推上去执行） | 最终验收：真实 Mali GL、真实音频、真实输入 |
| Docker 容器 | `scripts/fivehearts/run.sh` / `frames.sh` | 迭代排障：aarch64 + qemu，**可逐秒抓帧**，不占用掌机、不会把掌机跑死 |

两者跑的是**同一个二进制**（`build-anbernic-rel/unityloader`，aarch64 + glibc 2.31）。
容器只是用 Mesa llvmpipe + Xvfb 顶替 Mali/EGL，所以 GL 行为会有差异（见 §5）。

---

## 1. 掌机布局与启动

端口目录 `/mnt/mmc/Roms/PORTS/FiveHearts/`（主机侧 staging 同名副本：
`D:\Locke\gitee\LinuxArmPorts\fivehearts_port_stage\FiveHearts\`）：

```
FiveHearts/
├── unityloader          ← build-anbernic-rel/unityloader
├── unity.toml           掌机配置（game_files="./gamedata/"）
├── gamedata/            lib/arm64-v8a/{libil2cpp,libmain,libunity}.so + assets/
├── conf/                存档 / SharedPreferences（游戏写）
├── cache/               UnityShaderCache（Unity 写，见 §5）
└── log.txt              运行时 stderr
```

**必须走前端交接**：`dmenu.bin` 持有 framebuffer，直接 `dropbeak exec` 启动会跟它
抢显示并输掉。交接契约是「把命令行写进 `/tmp/.next`，然后给 `dmenu.bin` 发
`SIGUSR1`」，前端自己拆 UI 再 exec 那一行。`scripts/fivehearts_launch.sh` 就是干这个的。

标准循环（**验证前后都要 kill**，否则 unityloader 占满 CPU，dropbeak 会连不上）：

```bash
DROP=dist/dropbeak-cli.exe     # 在 D:/Locke/gitee/dropbeak

# 0) 先清干净
$DROP exec "pkill -9 unityloader; sleep 1; pgrep -l unityloader"

# 1) 推二进制（--verify 依赖 --chunk；覆盖现有文件还要 --force）
$DROP push unityloader-video-debug /mnt/mmc/Roms/PORTS/FiveHearts/unityloader \
  --force --chunk --chunk-size 16m --verify --progress

# 2) 启动
$DROP exec "sh /mnt/mmc/Roms/PORTS/FiveHearts/relaunch.sh"

# 3) 等游戏跑到 intro，再收日志
$DROP exec "grep -a 'BD-VIDEO' /mnt/mmc/Roms/PORTS/FiveHearts/log.txt | tail -30"

# 4) 收工必须 kill，不然掌机会卡死
$DROP exec "pkill -9 unityloader"
```

推之前先在主机侧确认二进制没被截断：

```bash
docker exec GlES_Dev md5sum /workspace/Bogodroid/build-anbernic-rel/unityloader
docker cp GlES_Dev:/workspace/Bogodroid/build-anbernic-rel/unityloader ./unityloader-video-debug
ls -la unityloader-video-debug       # 期望 ~几十 MB（debug 版，未 strip）
```

---

## 2. Docker 容器运行（不占掌机）

镜像 `bogo-arm64-test:20.04`（`Dockerfile.test`）：ubuntu 20.04 的 aarch64 rootfs，
qemu binfmt 跑起来，外加 Xvfb + Mesa llvmpipe 顶替 Mali，以及 loader 依赖的全部
运行库 —— **包括 FFmpeg 4.2 的 `libavformat58/libavcodec58/libavutil56/
libswresample3/libswscale5`**（`thunks/ndk/media.cpp` 的 MediaCodec 后端要用；
unity6 分支那版镜像没装，FiveHearts 跑不起来是因为 id.so 解析不到 `libavcodec.so.58`）。

```bash
# 建一次（改 Dockerfile.test 后重建）
docker build --platform linux/arm64 -t bogo-arm64-test:20.04 -f Dockerfile.test .
```

游戏根目录直接挂主机上的端口目录副本，二进制和容器版 toml 另挂到 `/boot`：

```bash
GAME="D:/Locke/gitee/LinuxArmPorts/fivehearts_port_stage/FiveHearts"
REPO="D:/Locke/gitee/Bogodroid-anbernic"
cp unityloader-video-debug "$REPO/tmp/docker-boot/unityloader"

# 单张截图
docker run --rm --platform linux/arm64 \
  -v "$GAME:/game" -v "$REPO/tmp/docker-boot:/boot" \
  -v "$REPO/scripts/fivehearts:/work/scripts/fivehearts" \
  -e SECS=40 bogo-arm64-test:20.04 bash /work/scripts/fivehearts/run.sh

# 逐秒抓帧时间线（黑 → splash → intro → lobby）
docker run --rm --platform linux/arm64 \
  -v "$GAME:/game" -v "$REPO/tmp/docker-boot:/boot" \
  -v "$REPO/scripts/fivehearts:/work/scripts/fivehearts" \
  -e SECS=40 bogo-arm64-test:20.04 bash /work/scripts/fivehearts/frames.sh
```

抓到的帧在 `$GAME/frames/fNN.png`，日志在 `$GAME/log.txt`。

### 2.1 看帧：三个工具

| 工具 | 干什么 |
|---|---|
| `scripts/fivehearts/analyze.sh` | 每帧一行：mean / sd / min / max / 中心 50% 区域均值。`sd≈0` 是纯色（splash/黑屏），`sd` 几十 = 真实画面 |
| `scripts/fivehearts/look.sh` | 把帧降采样成 ASCII 亮度图（`0`=黑 `f`=白）。分辨「全黑」「黑但有 UI 条」「中间有画面」比肉眼看 PNG 快 |
| `scripts/ppm2png.py` | 老的 PPM 帧转 PNG（`BD_VIDEO_DUMP` 路径用的） |

```bash
docker run --rm --platform linux/arm64 \
  -v "$GAME/frames:/f" -v "$REPO/scripts/fivehearts:/work/scripts/fivehearts" \
  bogo-arm64-test:20.04 bash /work/scripts/fivehearts/analyze.sh /f
```

**只截一张图不够**：引擎前几帧本来是全黑，splash 也是纯色，必须看时间线。

---

## 3. 视频桥架构（为什么需要它）

Unity 的 `VideoPlayer` 在 Android 上走 `AndroidVideoMedia`：`AMediaExtractor` 解封装
→ `AMediaCodec` 解码 → 帧进 `SurfaceTexture` 的 `BufferQueue` → GL 通过
`GL_TEXTURE_EXTERNAL_OES` 采样。

掌机上没有 gralloc/BufferQueue/gralloc HWC，于是这条链的后半段全部由 loader 接管：

```
FFmpeg (thunks/ndk/media.cpp)
   └─ AMediaCodec 解出 I420 帧
        └─ javastubs/bd_video.cpp   submit_i420(): 保存 I420，发布
             └─ bd_video::pump()    渲染线程（eglSwapBuffers）调用
                  └─ 通知 guest 的 OnFrameAvailableListener
                       └─ guest 调 SurfaceTexture.updateTexImage()
                            └─ upload hook = thunks/khronos/gles2.cpp bd_video_present()
                                 └─ 上传 Y/U/V，GPU 色转到 GL_TEXTURE_2D（backing）
                                      └─ 视频四边形绘制时采样该纹理
```

关键约定（三处都在代码注释里重复过，别只改一处）：

* **`bd_video::pump()` 必须在渲染线程、GL context current 时调用**。guest 的
  `updateTexImage()` 是同步的，上传跟着它走；在 media 线程调就是没有 context 的上传。
* **只接 texture id 是不行的**：Unity 传给 `SurfaceTexture` 的 handle（22/176）
  和它绑定 `GL_TEXTURE_EXTERNAL_OES` 的 GL name（179）不是同一个数，所以
  `bd_glBindTexture` 里凡是 external bind 一律重定向到 backing 纹理。
* **采样器必须改写**：`glShaderSource` 把 `samplerExternalOES` 改写成 `sampler2D`，
  否则 shader 读的是永远没有数据的 external 纹理。
* **分辨率 / 码率不在 loader 里压**：`submit_i420()` 按源帧尺寸做 I420→RGBA 上传
  （不再 `1280x720→640x360`）。画质与 CPU 预算由 **Unity 构建 APK 前的离线转码**
  决定。本标题最终保留观感较好的 **1280×720@30、H.264 High、B 帧=2、
  约 900 kbps、BT.709 TV range**；异步 worker + 无日志 Release 已使它达到可接受
  流畅度。854×480 / 960×540 仅作为以后需要进一步降 CPU 或体积时的备选。源帧比
  drawable 大约 25% 时会打一条 `source … larger than drawable` 警告。

---

## 4. 已完成工作、性能与待办

### 4.1 已解决问题摘要

以下问题已解决，只保留维护所需结论：

- **视频黑屏**：Unity GL state cache 在 draw 前覆盖 external→2D 重定向。现于实际
  draw 前重绑 backing texture，并用 shader-cache 版本戳淘汰旧程序。
- **面板偏移**：启动前对齐 fb0 与 640×480 drawable。
- **GPU 色转首版近乎全白**：FBO backing 覆盖 Y 采样单元形成反馈；draw 前重绑
  Y/U/V 后修复。
- **立即退出 134**：曾由 UTF-16 `unity.toml` 引起；配置必须是 UTF-8。
- **主动 seek**（2026-09-18）：SeekProbe 掌机验收通过，见 §4.6 A。

`textureMaxDim` 裁切的**症状已绕过但机制未修复**，归入 §4.6 B，不列为已解决。

### 4.2 I420 三平面 GPU 色转（2026-09-17）

`[video] path = "yuv_gpu"`（默认）不再在 `submit_i420()` 热路径逐像素转 RGBA：

1. media 线程只复制紧凑 I420，保留 FFmpeg 的色彩矩阵/范围；
2. render 线程上传 Y/U/V 三张 R8 纹理；
3. 私有 GLES3 shader 转成 RGBA，画入原有 backing texture；
4. Unity 的 external→2D 改写、VideoPlayer blit 和 RawImage 契约保持不变。

掌机 854×480 实测：I420 handoff 约 **0.56–0.61ms/帧**，三平面上传+GPU blit
稳定后约 **1.9ms/帧**，`publish` **23–28fps**；旧 `rgba_cpu` 路径约
**11ms/帧**（早期 1280×720 约 21ms）。GPU shader/FBO 初始化失败会自动退回
`rgba_cpu`。

色彩默认 `auto`：优先使用 FFmpeg 解码帧元数据，元数据缺失时 HD 用 BT.709
limited、SD 用 BT.601 limited；可用 `[video] color_matrix`（`auto/bt601/bt709`）
和 `color_range`（`auto/limited/full`）诊断覆盖。

H700 VPU 接入探测与 No-Go 依据见
[`H700_VIDEO_DECODE_SPIKE.md`](H700_VIDEO_DECODE_SPIKE.md)。

### 4.3 当前状态与后续优化边界（2026-09-18）

当前掌机验证基线：

- 中间态日志 Release（LOG=ON，TRACE 关）为日常上机默认；全关 LOG 仅作对照；
- `[video] path = "yuv_gpu"`、色彩矩阵/范围均为 `auto`；
- `[gpu] textureMaxDim = 0`；失败的 sRGB 实验代码未保留；「偏白」已关闭（§4.4）；
- 当前视频为 1280×720@30、High、B 帧=2、约 900 kbps、BT.709 TV range
  （兼顾 640×480 与 960×720 等面板，见 §4.5）；
- 不同离线编码的帧率对照见 §4.5；待办清单见 §4.6（仅剩 B）。

这里的“GPU 优化”不是 H.264 硬解。H.264 仍由 FFmpeg 在 CPU 上解成 I420；
GPU 只接手原先由 CPU 完成的 I420→RGBA 色转。现阶段最大的剩余成本是软解本身，
不是 I420 搬运或 GLES 色转。

软解条件下的后续边界（不替代 §4.6）：

1. 中间态日志已验收；全关 LOG 仅在压体积/对照时用。
2. `BD_MEDIA_THREADS` 保持 FFmpeg 默认值；当前观感已达标，不再为几帧收益增加
   与 Unity/音频争核的风险。
3. 默认片源保持 720p；若某一机型仍要降 CPU，可**另打** 960×540 / 854×480
   性能档 APK，不要改默认去对齐单机 drawable。
4. 双 PBO/减少 GL 状态保存只能优化约 1.9–3 ms 的上传色转，优先级低。

H700 硬解当前仍是 No-Go：芯片有 Cedar 引擎，但系统没有 aarch64 CedarX，
也没有可供 FFmpeg 接入的 V4L2 request/M2M H.264 decoder。除非补齐这些接口，
否则不能把 32 位厂商 CedarX 库直接装进 64 位 unityloader。详见
[`H700_VIDEO_DECODE_SPIKE.md`](H700_VIDEO_DECODE_SPIKE.md)。

### 4.4 “稍微偏白”（已关闭，2026-09-18）

曾怀疑 Mali sRGB capability / fb 路径导致全局偏白；试验性开 sRGB 反而更白，
相关代码未保留。之后多次掌机游玩与抓帧均**未再出现**，按已消失处理，不再跟进。
若偶然重现：用 `/dev/fb0` 与 Android 同帧数值对比；Mali 下 `glReadPixels` 曾
返回全黑，不能单独作为颜色证据。

### 4.5 离线编码与异步 worker 对照（掌机，`yuv_gpu`，2026-09-17）

前三行是异步 worker 前、同一 loader（SHA `93d72132…`）只换 APK 内视频编码的
对照；最后一行是当前异步 worker 诊断版。指标来自运行日志：

- `publish:` — 客人真正看到的发布帧率（每 30 帧一条，稳态区间）
- `decode=` — FFmpeg `send+drain` 墙钟时间
- handoff / GPU — I420 交接与三平面上传+色转

| 构建 / 意图 | 分辨率（日志） | intro.bundle | lobby.bundle | `publish` 稳态 | `decode` | handoff | 上传+GPU |
|---|---|---:|---:|---|---|---|---|
| 面板友好（约 854 宽） | **854×480** | — | — | **23–28 fps** | **~10.8 ms** | **~0.56 ms** | **~1.9 ms** |
| 720p 低解码开销 | **1280×720** | 7,223,280 | 13,020,048 | **17–20 fps**（常见 18–20） | **~14–16 ms** | **~1.4–1.5 ms** | **~2.9 ms** |
| 720p 更高画质 | **1280×720** | 8,000,480 | 14,684,112 | **12–15 fps**（常见 13–14） | **~20–22 ms** | **~1.45 ms** | **~2.95 ms** |
| 720p 高画质 + 异步 worker | **1280×720** | 8,000,480 | 14,684,112 | intro **20.6–21.0 fps**；后续 clip **29–31 fps** | **~19.8–24.4 ms**（worker） | **~1.6–1.8 ms** | **~2.9 ms** |

补充：

- 三次 `submits/publish` 均为 **1.0**：发布侧几乎不白烧解码帧；帧率差主要来自软解变慢，而不是丢帧门控。
- 同为 720p 时，handoff / GPU 几乎不变；高画质相对低开销大约多付 **5–7 ms/帧** 在 H.264 软解上，`publish` 掉约 **30%**。
- 854×480 相对 720p：像素量约少一半，handoff / GPU / 软解一起变轻，是目前最接近流畅的一档。
- 旧对照（同机、改路径前）：`rgba_cpu` 在 854 量级色转约 **11 ms/帧**，早期全尺寸 720p CPU 色转约 **21 ms/帧**；现已由 GPU 色转取代热路径。
- APK 指纹（便于复测）：低开销包 `C1AA5E37…E01479`（16:17）；高画质包 `1952B63D…31A73D2`（16:49）。视频在 AssetBundle 内，经 `AMediaDataSource` 读入；`conf/FiveHearts/video/INTRO.mp4` 若存在只是旧遗留，不参与本次 intro 播放。

最终选型：保留 **1280×720@30、High、B 帧=2、约 900 kbps、BT.709 TV range**。
该分辨率同时覆盖 640×480 与 **960×720** 等目标面板（cover-fit / letterbox 由
游戏 UI 负责）；**不要**为迁就某一台 drawable 把默认片源压到面板像素。
854×480 / 960×540 仅作「还要再抠软解」时的可选档。中间态日志下实际游玩确认
画质与流畅度均满意。

### 4.6 实现状态与剩余问题（唯一权威清单，2026-09-18）

本节同时保留已完成实现和剩余待办：A（含主动 seek）已完成掌机验收；B 尚未实现。

#### A. 异步 decode worker（软解路径，已完成）

**原问题**：FFmpeg `avcodec_send_packet` / `avcodec_receive_frame` 原先跟 Unity 的
`AMediaCodec` 调用同步执行（常落在视频更新 / `UpdateTexture` 路径）。720p 高画质档
`decode≈20–22 ms/帧`，会直接拉长该路径墙钟时间；`BD_MEDIA_THREADS` 只能让 FFmpeg
内部并行，**调用线程仍要等这一帧解完**。

**目标**：独立 worker 线程持续解码；MediaCodec 桩侧只做 packet 入队与取已解帧。
Unity / 渲染相关路径不再同步支付软解时间。

**当前实现**（`thunks/ndk/media.cpp`，2026-09-17）：

1. 每个视频 codec 一个 decode worker；音频保留同步路径，避免 Unity 大量短命音频
   codec 反复建线程。
2. `queueInputBuffer` 把 packet 复制到带 FFmpeg padding 的私有输入队列后返回；
   worker 取走副本后立即归还 guest input slot。
3. worker 独占 `AVCodecContext`，执行 `avcodec_send_packet` /
   `avcodec_receive_frame`；输出写入现有 `pending`，达到
   `MAX_QUEUED_OUTPUTS` 时阻塞 worker，不丢 guest 尚未消费的帧。
4. `dequeueOutputBuffer` / `releaseOutputBuffer` 只消费已就绪帧，继续走现有
   `submit_i420` → `yuv_gpu` 路径。
5. `stop/delete` 会唤醒并 join worker；`flush`（seek）会 join、清输入/输出和
   `avcodec_flush_buffers`，然后按 started 状态重启 worker；EOS 保持队列顺序。

**Docker 功能回归**（aarch64 qemu + llvmpipe，40 s）：

- worker 有独立 tid，窗口探测 codec 与 Surface codec 均能 start/stop/join；
- `yuv_gpu` 收到 854×480 I420，handoff 约 0.05–0.11 ms，时间线进入真实画面；
- 无 `send failed` / crash / pure virtual，超时退出码 124 符合测试脚本预期；
- llvmpipe 首帧 GPU 上传约 1.1 s，容器结果不用于判断掌机帧率。

**掌机验证 — 播放性能**（loader SHA-256 `be537105…d87097`，两轮共约 190 s）：

- 1280×720 高复杂度 intro 的 `decode` 约 19.8–24.4 ms/frame，`publish`
  稳定 20.6–21.0fps；同步基线为 12–15fps；
- intro 约 60 s 处 `frame sink cleared`，旧 worker 正常 stop，新 worker 启动；
  后续 clip 稳态 29.3–30.9fps；
- `pending` 稳定 4–6、峰值 6，输入队列 3–4，`submits/publish=1.0`，
  未出现无界堆积或白解帧；
- `guest video step` 约 0.1–0.5 ms，I420 handoff 约 1.6–1.8 ms，
  GPU 上传约 2.9 ms；
- 无 `send failed`、crash、pure virtual；RSS 约 386–428 MB；
- 无日志 Release（SHA `5a733b35…7fbcf37`）实际游玩确认流畅度满意、明确高于
  21fps；该版本不含性能日志，因此不虚构精确帧率。

**掌机验证 — 主动 seek**（2026-09-18，`SimpleVideoPlayer` SeekProbe）：

- 工程：`E:\BaiduNetdiskDownload\Games\SimpleVideoPlayer`（`com.bogodroid.seekprobe`），
  端口 `/mnt/mmc/Roms/PORTS/SimpleVideoPlayer/`；循环播 `Resources/INTRO`，
  D-Pad L/R ±5s、U/D ±30s、A 暂停、B 回开头（按键与 Jump2022 Legacy 对齐）。
- 中间态 loader（`BD_ENABLE_LOG=ON`，TRACE/VERBOSE 关）：
  - 首轮节流 blit 后（SHA `32c06f14…`）：~37 s / ≈560 行 / ≈44 KB；
  - 再收热路径后（SHA `3d62e8d9…`，2026-09-18 自跑 ~47 s）：≈309 行 /
    ≈25 KB（约 **6.6 行/s**）；`publish≈19.4–19.6`、`drop=0`。
  - LOG 保留：`publish`（每 ~120 帧）、`swap` / codec dump（~5 s）、
    `[BD-MEM]`、worker 启停、启动缺桩；`get/releaseOutputBuffer` 仅前 3 次。
  - 已降到 TRACE：`guest video step`、upload/luma/handoff、`video draw`、
    逐帧 blit 探测等。**日志精简止于此。**
- `conf/seekprobe.log` 记录 prepare / pause / 5 次 seek：`seekCompleted`
  latency ≈107–977 ms；后续 seek 的 `was` 时间推进，说明跳转生效
  （`seekCompleted` 回调里读到的 `VideoPlayer.time` 有时仍是旧值，属 Unity 时序，
  以后续播放进度为准）。
- 稳态 `publish≈19.3–19.6 fps`，seek 窗口短暂掉到 ~6–14 fps（worker
  stop/restart，预期行为，不单独优化）；`drop=0`；`rss≈217–219 MB`。

**验收（掌机）**：

| 指标 | 结果 |
|---|---|
| 同 APK（尤其 720p 高画质）`publish` | 通过：12–15fps → 20.6–21.0fps |
| Unity 视频更新路径上的同步 decode | 通过：FFmpeg send/drain 已移到独立 worker |
| `submits/publish`、clip 切换、稳定性 | 通过：1.0；worker 正常 stop/restart；无崩溃 |
| 无日志 / 中间态主观流畅度 | 通过：满意，明确高于 21fps |
| 主动 seek | 通过：SeekProbe 掌机 5 次跳转 + worker flush/restart |

#### B. `textureMaxDim` 识别 RenderTarget（正经修法，未做）

**现状**：`textureMaxDim = 0` 绕过误缩视频 RT 的裁切；开 `>0` 仍会打到
`glTexStorage2D` 创建的 RenderTexture（见 §4.1）。
SeekProbe / FiveHearts 上机配置均保持 `textureMaxDim = 0`。

**根因摘要**：cap 挂在 `bd_glTexStorage2D()`；当前只豁免 LUT/条带，以及
**尺寸恰好等于面板**。视频 RT 常见 1280×720 ≠ 640×480 / 960×720 → 被缩 →
viewport 与 attachment 脱钩 → 画面裁切。且 `glTexStorage2D` 不可变：一旦按
缩小尺寸分配，后面 `glFramebufferTexture2D` 发现是 RT 也**无法再放大**。

**推荐修法（按优先级）**：

1. **RGBA8 在 `TexStorage2D` 上不缩（首选）**  
   - `levels == 1` 的大尺寸 RGBA8/SRGB8 多数是 RT / 视频目标；对此**按请求尺寸分配**。  
   - 内容贴图省内存继续靠离线 ASTC retier（ETC2/ASTC 的 runtime cap 本就无效）。  
   - 老 Unity 的 `glTexImage2D` 内容上传路径可继续做 box cap（有像素=内容）。
2. **放宽 RT 启发式（小补丁）**  
   - 现有 `width==displayW && height==displayH` 不够。可额外豁免：常见
     1280×720 / 1920×1080 / 半分辨率，或长宽比接近面板且两边都 ≥ 面板短边。  
   - 启发式会漏/误伤，只宜作过渡。
3. **不要做的**：在 `FramebufferTexture2D` 时发现已缩再重建纹理——不可变
   storage + Unity 已持有 name，又脏又险。

**验收**：同一标题设合理 `textureMaxDimRGBA8>0`，视频 RT 日志
`attachment size == viewport`，画面不裁；内容贴图 rss 相对全关 cap 有可测下降
（或至少不明显回退）。多机型用 `[device] display*=0` 自动探测，勿写死 640×480。

#### C. 次级优化（待测，非阻塞）

- `BD_MEDIA_THREADS` 保持默认，不再主动扫描。
- 双 PBO / 减少 GL 状态保存；仅覆盖约 1.9–3ms，优先级低。

#### D. 明确不做 / 暂缓

- H700 Cedar / V4L2 硬解：No-Go，见 spike 文档。
- 仅凭 SDL `FRAMEBUFFER_SRGB_CAPABLE` 向 Unity 谎称 sRGB：已证会更白，实验代码不保留。
- 「稍微偏白」：已关闭（§4.4），问题已消失。
- 默认片源压到「等于当前面板」：否。多机型（640×480 / 960×720 等）共用 720p。
- seek 窗口内的短暂掉帧：worker flush/restart 固有成本，不做专项优化。
---

## 5. 容器 ≠ 掌机（判读差异用）

- 容器是 qemu + llvmpipe，掌机是 Mali；容器只适合功能回归和相对对照，绝对帧率、
  音频与实屏颜色必须上机验收。
- shader cache 已由版本戳管理；只有怀疑旧 loader 缓存时才手动删
  `cache/UnityShaderCache`。
- 上机发布使用 Release 且关闭 LOG/TRACE/VERBOSE；排障版日志会影响性能。

---

## 6. 调试开关速查

| 开关 | 位置 | 作用 |
|---|---|---|
| `BD_VIDEO_TRACE_UI=2` | `thunks/khronos/gles2.cpp` | 首个视频帧后 300 次 draw 普查（program/fbo/viewport/每个 sampler 的纹理号+尺寸），并 dump 采样视频纹理的 draw |
| `BD_VIDEO_TRACE_UI=3` | 同上 | 额外 dump 各 unit 上纹理的尺寸 |
| `BD_NO_FB_MODE=1` | `thunks/egl_sdl/egl_sdl.cpp` | 关掉 `fb0` 模式自愈（诊断「偏到一角」时用来做对照） |
| `BD_VIDEO_DEBUG_GRADIENT=1` | `javastubs/bd_video.cpp` | 上传内容换成渐变，验证「四边形有没有采样我们的纹理」 |
| `BD_VIDEO_DUMP_FRAME=<前缀>` / `BD_VIDEO_DUMP_AT=<帧号>` | `javastubs/bd_video.cpp` | 把 `submit_i420` 的 RGBA 落成 PPM |
| `BD_DUMP_FRAME` / `BD_DUMP_FRAME_AT` | `thunks/egl_sdl/egl_sdl.cpp` | 从 `glReadPixels` 和 `/dev/fb0` 抓帧（掌机用，容器没意义） |
| `BD_JNI_TRACE=1` | libjnivm | 全量 JNI trace（几万行） |
| `BD_VIDEO_DECODER=software`（或 `0`） | `thunks/ndk/ffmpeg_optional.cpp` | MiniLoong（FFmpeg 6.1 构建）强制 H.264 软件解码，做 h264_rkmpp 的 A/B |

`[BD-VIDEO]` 日志本身是有界的（前若干次 + 每 N 次），热路径不会刷屏。

---

## 7. 相关文件

| 文件 | 作用 |
|---|---|
| `Dockerfile.test` | 容器运行镜像（aarch64 + qemu + Xvfb + llvmpipe + FFmpeg 运行库） |
| `scripts/fivehearts/run.sh` | 容器跑一局 + 单张截图 |
| `scripts/fivehearts/frames.sh` | 容器逐秒抓帧时间线 |
| `scripts/fivehearts/analyze.sh` | 帧亮度统计表 |
| `scripts/fivehearts/look.sh` | 帧 ASCII 亮度图 |
| `scripts/fivehearts_launch.sh` | 掌机启动（Dropbeak + dmenu.bin 交接） |
| `configs/fivehearts.toml` | 容器版配置（与掌机 `unity.toml` 只差 `[device]`） |
| `javastubs/bd_video.{h,cpp}` | 视频桥：I420→RGBA、发布帧、SurfaceTexture 注册 |
| `thunks/ndk/media.cpp` | `AMediaExtractor`/`AMediaCodec` 的 FFmpeg 实现 |
| `thunks/khronos/gles2.cpp` | external bind 重定向、shader 改写、绘制点重绑 |

---

## 8. 多音轨视频只有 8 fps：1 ms 轮询下限（2026-11）

**现象**：剧情 `1_01_0_0`（720p30，4 轨 = 1 视频 + bgm/voice/sfx 3 条 AAC）稳定在
`publish 7.9~8.0 fps`、`swap 8.0 fps`，画面和声音一起卡；`LOBBY`（无音轨）30 fps
正常，开场 `INTRO`（1 音轨）27 fps。硬解本身正常（`codec started (cedar)`，
`guest video step 0.1 ms avg`，`1.0 submits per publish` 无丢帧）。

**定位链（全部实测，不改游戏代码）**：

| 证据 | 结论 |
|---|---|
| 把剧情包改名成 `intro.bundle` 在开场场景播，仍然 8 fps | 与场景/渲染复杂度无关 |
| `BD_MEDIA_TRACK_LIMIT=2`（只暴露视频+1 音频）→ `28.3 fps` | 成本随**音轨数**线性增长 |
| CPU `75~88% id`，主线程 futex 采样落在 3 个音频 codec 的 `&ready` | 不是在算，是在等 |
| 加 timeout 日志后：Unity 全部传 `timeout=0`，每个 codec 每出 1 帧空轮询约 20 次 | 轮询成本 × codec 个数 |
| 旧代码把 `timeout=0` 当作 1 ms 等待 | 4 codec × 20 次 × 1 ms ≈ 80 ms/帧 = 8 fps |

**修复**（`thunks/ndk/media.cpp`，`poll_wait()`）：

- 当时移除了固定的 1 ms 下限，`timeout>0` 仍按原样等待，上限 100 ms。
  后续版本引入了空轮询退避，TrimUI 多音轨的零超时修正见第 12 节。
- 修复后同一条 4 轨视频：`publish 30.0 fps`、`swap 53~55 fps`、音频仍实时推送
  （`fmod pushed` ≈ 99k 样本/秒）。
- 代价：播放期间主线程基本占满 1 个核（`unityloader` ≈ 94%），整机仍约 75% idle。
  要省电可在 `poll_wait()` 里加「连续空轮询 N 次后等 200 µs」的退避，注意别把
  每次轮询的成本加回帧预算。
- 顺手留了诊断开关 `BD_MEDIA_TRACK_LIMIT=<n>`（默认不生效）：只把前 n 轨报给
  guest，以后遇到「多音轨才卡」的问题可以直接 A/B。

**配套工具**（`../LinuxArmPorts/fivehearts_port_stage/hwtools/`）：
`probe_uaddr.py`（把主线程 futex uaddr 映射到哪个 codec）、`probe_wait.py`
（等待片段长度分布）、`gpuprobe.sh`（GPU 频率/温度，排除 GPU 瓶颈）、
`relaunch2.sh`（带 `BD_ENV` 重启，用于改环境变量做 A/B）。

---

## 9. 剧情视频「播完又从头播一遍」与手柄交互修正（2026-11）

### 9.1 根因：EOS 送到了，但 Unity 不触发 `loopPointReached`

| 证据（掌机 log + diag_trace） | 结论 |
|---|---|
| `codec video/avc queueInputBuffer EOS` + `handed output EOS to guest` 都在 | guest 送了 EOS，我们也还了 EOS |
| 片尾 `frame=870/873 time=29.00/29.10` 后 `frame/time` 不再前进 | Unity 收不到结束事件，只能等超时 |
| `[VideoTrace] 播放停滞 6.0s，重启播放一次 frame=222` | 我们自己的看门狗把片尾误判成卡死 → `frame=0; Play()` |

`AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM` 已经带在输出 buffer 上（已加日志确认），
但 Unity 2022 的 Android 视频后端在这个适配层上依然不发 `loopPointReached`，
所以旧看门狗是唯一收尾路径：先等 6 秒、再**从头重播一次**、第二次才真收尾。

**修复（游戏侧 `VideoPlaybackManager`）**：

- 新增片尾判定：非循环视频 `time >= length - 0.25` 立即 `FinishChannel()`，
  不再等 6 秒也不重播（日志 `[VideoTrace] 到片尾收尾 …`）。
- 卡死兜底保留，`atEnd` 从 `frame >= fc-2` 放宽到 `frame >= fc-3` 或
  `time >= length-1.5`，避免片尾被误判成停滞。
- 实测（容器 + 掌机）：`1_01_0_0` 于 28.87/29.10 收尾、`1_02_0_0` 于 7.27/7.50
  收尾，均无重播。

### 9.2 手柄交互

| 问题 | 改动 |
|---|---|
| D-pad 只能自由移动，无法对准按钮 | `GamepadInputModule.SnapToDirection()`：方向键**边沿**时把指针吸到该方向最近的 `Selectable` 中心（排除全屏透明点击区），按住仍可自由拖动 |
| 开场 INTRO 只有 B 能跳过 | `GameBootstrap.Update` 里 `GamepadInput.ConfirmDown` + INTRO 仍是前台界面 → 走同一条 escape 路径（A 也能跳） |
| 剧情里按 A：按下时 UI 消失、松开又出现 | `UIStoryScreen.ToggleInterface()` 250 ms 去抖（一次 A 在真机会触发两次翻转） |
| 右下角 `trial version` 水印 | 未定位完成，见 9.3 |

### 9.3 水印排查进度

- 不是字符串：整个 port 目录、`libil2cpp.so`、`global-metadata.dat` 里都没有
  `trial version` 字面量。
- 不是视频像素：把 `LobbyBgRT` 和 `LodingImage` 关掉后截图，水印仍在
  （容器实测，`ui_hide_video_at` 探针）。
- 不是 UGUI：`ui_dump_all_on` 把全部 `Text/TMP/Image/RawImage/SpriteRenderer/
  MeshRenderer` 都打了一遍，最靠下元素的中心 y=18（`deco_6`），没有水印对象。
  再把 5 个 Canvas（`TopCanvas/PopupCanvas/FrontCanvas/UICanvas/Canvas`）的整棵
  节点树连组件类型一起 dump（1792 行），没有名字或类型带 trial/version 的节点。
- 也不是底部那几条 deco：`ui_hide_nodes.txt` 关掉 `Fixed/Edge/Bottom`、
  `Deco/Deco_6`、`Deco/Deco_2` 后截图，水印照旧（容器实测）。
- 现状：字面量、视频像素、UGUI 节点、底部 deco 都已排除；剩下的可能只有
  「某个贴图里烧的字」或「引擎/原生层画的」。下一步用 `ui_hide_seq.txt`
  （每 4 秒关一个节点）+ `scripts/fivehearts/wmseq.sh`（逐秒抓帧）二分，
  找到水印消失的那一帧就能定位到具体节点/贴图。
- **结论（2026-11-04）**：是 Unity 引擎的**试用版水印**，不是本作 UI。
  `libunity.so` 里有 `isTrial` / `isNoWatermarkBuild` 两个属性名，水印由原生层
  在每帧最后画到 framebuffer 上，所以任何 UGUI 都盖不住、也查不到。
  本机 `C:\ProgramData\Unity\Unity_lic.ulf` 是过期型 serial（StopDate 次日），
  属试用/临时许可。**换成正版许可（Personal 免费版就没有角标水印，只有启动
  splash）重新打包即可**；改引擎或遮罩都属于绕过许可，不做。
- **已解决（2026-11-05）**：换成 `Tag="UnityPersonal" ValidTo="9999-12-31"`
  的 Personal 许可后重新打包，容器截图右下角角标消失（同一场景同一时间点对比）。

### 9.4 剧情视频取景与 UDP 远程输入（2026-11-04）

**取景**：`StoryVideoFit`（`Assets/FiveHearts/Scripts/UI/`）统一了三条路径
（节点开始 / 双缓冲交叉淡入 / 相册回放）。默认铺满 4:3 屏幕：

- 16:9 视频 → `h=1440, w=1440*16/9=2560`，左右各裁 137px（源宽 1280 的 10.7%）
- 回退：`conf/story_letterbox.on` → 回到原来的 1920x1080 盒子（上下黑边）
- 与逻辑无关：推进靠 SEQ/计时/按钮，`RawImage.raycastTarget=false`，
  点击走全屏 `ClickCatcher`，光标是屏幕空间
- 注意 `VideoPlaybackManager.FitAspect` 的 `cover` 参数语义与名字相反，
  新代码不要再传它

**UDP 远程输入**（容器里没有真手柄，用它驱动光标/按钮/触摸）：
`BD_INPUT_UDP=<port>` 打开，每行一条报文，走的都是真手柄/真触摸同一条管线。

```
axis leftx 1.0 | axis 0 -32768     # 摇杆轴（名字或 SDL 轴号）
btn a down | btn a up | tap a 120  # 按键
touch down 320 240 | touch move … | touch up
mark 任意备注                       # 在 log.txt 里打点
```

容器内发送：`echo "btn dpright down" > /dev/udp/127.0.0.1/9909`。
脚本 `scripts/fivehearts/udpdrive.sh`（D-pad → 吸附 → A → 触摸拖拽）。

实测（容器，`[PadSnap]`）：

```
[PadSnap] dir=(1.00,0.00) → (619,457) score=604   # 右 → 设置按钮
[PadSnap] dir=(-1.00,0.00) → (56,64)  score=1091  # 左 → 左下按钮
[PadSnap] dir=(1.00,0.00) → (468,51)  score=120
```

D-pad 走 KEYCODE_DPAD_*（Unity 映射成方向键）→ `GamepadInput.Move` 可读；
摇杆轴（AXIS_X/Y）在无 SDL 手柄的容器里 Unity 读不到（`SDL_NumJoysticks=0`，
`getMotionRange` 缺项），掌机上有真手柄才走这条，A/B 时注意区分。

### 9.5 自动走查（`scripts/fivehearts/uitest.sh`）

容器里没有真手柄，靠 UDP 注入 + 日志标记同步 + 截图断言，一条命令跑完整条主线：

```
SECS=200 bash /work/scripts/fivehearts/uitest.sh     # 退出码 = FAIL 数是否为 0
```

**同步**：不用固定 sleep 猜加载，`wait_more <日志模式> <基线次数>` 轮询
`conf/diag_trace.log` 的标记计数（`LOBBY 播放中` / `OnNodePrepared` /
`OnVideoPrepared name=`），出现新行才走下一步。

**断言**（ImageMagick 量截图，不靠人眼）：

| 断言 | 做法 | 门槛 |
|------|------|------|
| 界面真的有内容 | `-colorspace Gray -format %[fx:mean]` | > 0.02 |
| 视频/取景铺满无黑边 | 上下各裁 8px 求均值 | 两侧都 > 0.03（黑边≈0） |
| 拖动真的滚动了 | `compare -metric RMSE` 前后帧 | > 0.02 |
| 手柄输入到游戏 | 读 log 里 `[PadCursor] pos=` 是否变化 | 位置变了 |

**实测（2026-11-05，PASS=16 FAIL=0）**：

```
PASS INTRO→LOBBY（A 键跳过）        PASS 章节地图打开
PASS 大厅可见 (mean=0.44)           PASS 章节节点打开 idx=10100
PASS 方向键推动光标 (320,240→6,64)   PASS 剧情视频开始播放 1_01_0_0
PASS A 键点击后界面有响应            PASS 剧情视频铺满 4:3（top=0.24 bottom=0.20）
PASS album 打开 (0.72)              PASS ranking 打开 (0.83)
PASS achieve 打开 (0.63)            PASS special 打开 (0.61)
PASS setting 打开 (0.76)            PASS 系统界面都能退回大厅
PASS 拖动生效 (RMSE=0.066)
```

走查顺序：INTRO → 大厅 → 方向键/A → 相册/排行/成就/特别/设置（触摸打开、
手柄 B 关闭，每次回大厅）→ 故事 → 章节卡片 → 剧情视频（A 切 UI、B 退出）
→ 回到章节地图拖一次。取景那条断言就是"改成铺满"的验收：黑边模式上下边缘
均值会 ≈0，现在 top/bottom 都 > 0.2。

已知坑：

- **吸附（`[PadSnap]`）在大厅刚出现时不一定触发**——按钮还在做入场动画，
  `SnapToDirection` 找不到候选。测试里先等 8 秒再按方向键；吸附本身历史上
  跑通过 3 次（见 9.4）。
- **相册回放（AlbumPlay）没走通**：相册列表能打开（6 张人物卡），但注入触摸
  点卡片不进回放。相册回放走的是同一个 `StoryVideoFit`，已被剧情视频那条断言
  覆盖，先记为待查。
- 剧情节点图（章节地图）横向是 `ScrollRect`，只点击不够，必须 `drag`
  命令；`drag x1 y1 x2 y2 [steps] [ms]` 会按 steps 插值发 MOVE，最后 UP。



### 9.6 手柄拖拽（章节列表 / 剧情节点图）

`GamepadInputModule` 用 `PointerEventData(pointerId=-2)` 合成完整指针事件，
所以"拖"和触摸是同一套：**按住 A → 推左摇杆/方向键 → 松开 A**。

- 按下时 `Press()` 走 `pointerDown` 并记录 `pointerDrag`，移动时按帧发
  `drag`，松开走 `pointerUp`/`click`（没超过拖拽阈值才算点击）。
- 可拖对象：章节卡片列表、**剧情节点图画布**、滑块、判定圈、划线。
- 一次滑动最多扫过一屏——光标到屏幕边缘就停，长图分几次滑即可。
- `[PadDrag] 按住可拖 over=<命中的节点> drag=<拖拽目标>` 打在 diag 里，
  能看出这次按在谁身上、拖的是 ScrollRect 还是节点。

踩过的坑：吸附（9.4）原来在按住 A 时也会触发，拖动途中换个方向光标就被
瞬移到最近的卡片上，滚动位置跟着跳一截。修法：`GamepadInput.ConfirmHeld`
或 `pointerPress/pointerDrag` 非空时跳过 `SnapToDirection`。注意不能只看
`pointerPress`——按在 ScrollRect 的 Viewport 上时不一定有 click 处理器。

验证脚本：

```
bash /work/scripts/fivehearts/paddrag.sh    # 章节卡片列表：两次滑动都滚、无吸附
bash /work/scripts/fivehearts/nodemap.sh    # 剧情节点图：左右各拖一次
```

实测（2026-11-05，容器）：`[PadDrag] drag=Scroll View` / `drag=Node_20100`
都命中；节点图左右拖动 RMSE 0.019 / 0.067；拖动期间 `[PadSnap]` 计数不变。


### 9.7 运行时内存与 INTRO→LOBBY 卡顿（2026-11-05）

探针：`Assets/FiveHearts/Scripts/Debug/PerfProbe.cs`，每帧一次
`GameBootstrap.Update` → 每秒一行 `[Perf] fps/avg/max/unity/mono/gc`，
单帧 ≥150 ms 打一条 `[Hitch] <ms> @<秒> unity=.. gc=..`；标签已进
`DiagFileLogger` 白名单，掌机上也会落到 `conf/diag_trace.log`。
采样脚本 `scripts/fivehearts/memwatch.sh`（0.5s 采 `/proc/<pid>/status` +
`smaps_rollup`，关键时刻存 `smaps` top10）。

**Unity 堆（跨环境可比）**

| 阶段 | unity | mono/gc |
|------|-------|---------|
| 启动完（INTRO 播放中） | 114.5 MB | 12.3 MB |
| 跳过 INTRO 那一帧之后 | 149.4 MB | 12.4 MB |
| LOBBY 视频起来 | 170–173 MB | 12.5 MB |
| 进章节列表（大厅已关） | 157 MB | 15.7 MB |
| 章节节点图 | 173.6 MB | 14.1 MB |
| 剧情视频播放中 | 173.6 MB | 13.4 MB |
| 退出回大厅 | 154 MB | 16.2 MB |

managed 堆只有 13–16 MB，**其余全是 native（贴图/网格/bundle/解码器）**，
GC 基本没活干；掉下来的 13 MB 是 `UiMemory.RequestUnload` 关屏时
`UnloadUnusedAssets` 释放的。

**进程 RSS**（容器：789 MB 峰值）**不能当掌机数看**：`[anon]` 里 591–683 MB
是 qemu 翻译缓存 + swrast/LLVM 软件 GL（详见 `build_out/mem_timeline.png`），
真机要等掌机开机后用同一个探针量。

**INTRO→LOBBY 的卡顿（容器实测）**

```
[Hitch] 7687ms @16.6s unity=114.5→149.4MB   ← 跳过 INTRO 后一次性实例化 UILobby
[Hitch] 1351ms @19.5s unity=170.1MB          ← lobby 视频 bundle/首帧
[Hitch] 641/671/1729ms                       ← 进场动画 + 首播
[Hitch] 2126ms @29.6s unity=157.0MB          ← 离开大厅，UnloadUnusedAssets
```

容器是 qemu 模拟（稳态才 17 fps），真机按 3–4 倍折算仍是**一秒级的单帧**，
与"明显卡"一致。根因是同步 `Instantiate` 单个大 prefab + 同时加载 lobby 视频
bundle：`+35 MB` 和 `+21 MB` 都发生在这一两帧里，managed 侧纹丝不动。

可选优化（按风险从低到高）：

1. INTRO 播放期间就把 `UILobby` 预实例化到隐藏 canvas，切换时只 `SetActive`；
2. 切换完成后对 INTRO 的 sub 调 `UiMemory.RequestUnload`，把视频/图集还回去；
3. 大厅 prefab 拆成"静态框 + 动态卡"，卡片异步补；
4. 切换期间显示遮罩，等 `LOBBY 播放中` 再揭开（最省事，但不减少耗时）。


**诊断探针**（`Assets/FiveHearts/Scripts/Debug/UiDumpProbe.cs`，
`persistentDataPath` 下建文件即可，默认全部关闭）：
`ui_dump_on`（右下角元素 dump）、`ui_dump_all_on`（全部元素）、
`ui_hide_video_at`（内容为秒数，到点关视频层）、`ui_hide_all_at`（到点关全部 Canvas）。

### 9.8 手柄吸附两处修正 + 剧情 UI 贴边（2026-11-05）

**1) 吸附后光标会漂走**：原来吸附只在"方向边沿"改一次坐标，之后按住方向键
仍在走自由移动，所以落点取决于按多久。修法：吸到目标后
`VirtualPointer.LockUntilRelease()`，方向回到中立前不再移动；按下 A 开始
拖拽时 `ClearLock()` 解除（否则按住 A 拖不动）。另外把"方向松手就清
`_lastMoveDir`"提到 engaged 判断之前，否则上一步的方向会残留，下一次按同方向
判成"还在同一方向"而不吸附。

容器实测：`[PadSnap] dir=(1.00,0.00) → (549,98) target=Button_Chapter`，
按住 1.6s 与再等 1.2s 光标都停在 `(549,98)`。

**2) 剧情节点图吸不到节点**：章节图上的节点是 `ChapterMapNodeClick`（自定义
点击），不是 `Selectable`，所以 `Selectable.allSelectablesArray` 永远扫不到。
修法：吸附候选里追加一遍 `ChapterMapNodeClick`（0.25s 缓存），并且剔除
**屏幕外**的候选（滚出视野的节点吸过去只会把光标贴到边上）。

实测：`[PadSnap] dir=(-1.00,0.00) → (464,240) score=60 target=Node_10200`。

**3) 剧情 UI 没能贴到屏幕边界（未完成）**：视频已经铺满 4:3，但顶栏
（Back/Home）和播放控件那排仍然贴在原 16:9 盒子的边上。原因在 prefab 里：

```
[StoryUiRect] Root      a=(0,0)-(1,1) pv=(0.5,0.5) rect=(1920x1080)
[StoryUiRect] Interface a=(0,0)-(1,0) pv=(0.5,0)  ap=(0,-250) rect=(1920x250)
[StoryUiRect] Back      a=(0,1)-(0,1) pv=(0,1)    ap=(31,70)  rect=(68x61)
```

`Interface` 整条底栏挂在 1080 盒子的**下沿之外**（ap.y=-250），顶栏也挂在上沿
外，所以盒子是 1080 时它们恰好落在 1440 画布可见区内。试过四种改法都没成：

| 改法 | 结果 |
|------|------|
| 把 UIStoryOption 撑到 1920x1440 | Back/Home 与播放控件被推出屏幕（y=493 / -32） |
| 再撑 Root 的 sizeDelta | Root 是拉伸锚点，sizeDelta 叠加到父节点，更离谱（y=733 / -272） |
| 整层按 1440/1080 放大 | X 方向也放大，Back 跑到 x=-78 |
| 按屏幕像素逐帧对齐 24 帧 | 坐标纹丝不动——入场动画/布局组每帧把它们摆回去 |

字幕层已经改成 `StoryVideoFit.UiSize`（铺满时 1920x1440），字幕会落到屏幕
底部（实测 y≈455/480），这部分是有效的。

**正解**：要真贴边，得改 prefab `UIStoryOption`——把 Root/Interface/Back/Home
的锚点按 1920x1440 重排，或者关掉它的入场 Tween 再用 `CoFitStoryUi()`
（代码已经留好，取消注释即可）。代码侧硬顶不过动画。

### 9.9 大厅加载减负（2026-11-05）

探针：`[PrefabLoad]`（UIPrefabHost：load/instantiate/activate/节点数）、
`[LobbyLoad]`（UILobbyView.Show 各段 + 视频 bundle/clip/prepare）、
`[LobbyStat]`/`[LobbySub]`（节点/图片/粒子/补间统计，需 `conf/pad_debug.on`）。
容器（qemu，约比真机慢 3~4 倍）实测原始数据：

| 阶段 | 耗时（容器） |
|------|-------------|
| UILobby prefab load（Resources） | 213 ms |
| instantiate | 78 ms |
| activate（SetActive 触发整树 OnEnable） | 3 ms |
| Show：prepareBtn/restPoses/base/wire/videoMode | 3/0/13/5/4 ms |
| **Show：videoStart（`AudioService.PlayBgm`）** | **5792 ms** |
| 视频：RT/player/bundle/clip | 7/2/129/8 ms |
| 视频 Prepare | 523 ms |

**根因**：`AudioService.Clip()` 用 `Resources.Load<AudioClip>` 同步解压 BGM，
曲子第一次播就卡在 INTRO→LOBBY 那一帧。改成异步（`Resources.LoadAsync` +
协程，加载完再播；已加载过的走同步快路径）后：

```
[LobbyLoad] show prepareBtn=3ms ... videoStart=8ms total=33ms     ← 原 5821ms
[Audio] BGM LOBBY 异步就绪 891ms                                   ← 离开主线程关键路径
```

**大厅视频**：bundle 169ms + clip 8ms + prepare 523ms 本来就不算大，但起播第一帧
在容器里会吃一个 ~6s 的长帧（首个 decoded frame / 材质首绘，真机应远小于这个
数量级）。现在起播延后 `conf/lobby_video_delay.txt`（默认 0.35s）：大厅先以
海报顶住、按钮可交互，再把这一次长帧放到"已经看到大厅"之后。

**prefab 拆分值不值得**：`[LobbySub]` 统计 UILobby 只有 72 个节点
（Fixed 10 / Deco 6 / ParticleSystem 5 / SafeArea 49 / FadeImage 1），
instantiate 78ms。按 Deco+Particle 拆出去最多省十几毫秒，**不建议动 prefab**；
真正的开销在资源加载（音频）和首帧绘制。

下一步可做（按收益排序）：

1. 所有 `PlayBgm` 调用点已经自动走异步，注意 `PlaySfx` 首次也走同步
   `Resources.Load`，音效多时可同样改；
2. 章节选择 `UIChapterSelect activate=630ms`（容器）是下一个热点，
   可把 `OnEnable` 里的列表构建分帧；
3. 首个视频帧的长帧：若 Cedar 允许在 INTRO 期间并行 Prepare，可把大厅视频
   预热到 INTRO 里；否则保持"海报 + 延后 0.35~1s 起播"；
4. 真机复测：`[Hitch]`/`[Perf]` 已在包里，看 INTRO→LOBBY 现在是几百毫秒。

### 9.10 吸附两处修正 + 大厅切换卡顿归因（2026-11-06）

**a) 剧情节点吸不到（只能吸到心形）**：`Consider()` 里那条"全屏点击区不参与
吸附"用的是 `rect.size`（canvas 单位）乘出来的面积去比 `Screen.width*height`
（像素），单位不一致。剧情缩略图节点 rect 是 400x300（canvas 单位），被当成
"全屏点击区"过滤掉了，心形节点 130x130 反而能过。另外节点挂在嵌套 Canvas
上，那个 Canvas 组件可能是关的，`!canvas.isActiveAndEnabled` 也把它们挡了。

改成：节点候选跳过尺寸过滤 + 不再要求 canvas 组件激活。实测：

```
[PadSnap] dir=(1.00,0.00) → (320,240) target=Node_10100   ← 缩略图节点，之前必 miss
```

顺带修了诊断日志的两个 bug：`[PadSnapDiag]` 原来插在节点循环**之前**（所以
永远打印 miss）、并且和 `[PadSnap]` 共用限流字段（互相顶掉）。现在分开限流、
放在循环之后，并输出 `hit=True/False`。

**b) 大厅左下入口按钮吸附不准**：`Button_Album(56,64)/Ranking(122,61)/
Achievement(191,61)/Special(259,61)` 的根矩形都是 200x200 且互相重叠（间距
66px），吸到"根矩形中心"就落到邻居身上。`NormalizeEntryHitArea` 本来给它们
建了按图标+文字算的 `HitArea`，吸附改成优先用 HitArea 的中心：

```
[PadSnap] dir=(-1.00,0.00) → (32,41) score=537 target=Button_Album   ← 图标中心
```

**c) INTRO→LOBBY 的 4s 卡顿归因**：给 `[Hitch]` 加了 `phase=`（`PerfProbe.Phase`
由各模块设置），容器实测：

```
[Hitch] 960ms  @14.5s phase=lobby      unity=158.8MB   ← Show() 本身只有 26~41ms
[Hitch] 5806ms @20.3s phase=lobby-video-bind            ← _bgPlayer.clip = clip（解码器绑定）
[Hitch] 204ms  @21.0s phase=lobby-video-play
```

即容器里的大头是 **VideoPlayer 绑定 clip**（Cedar 会话建立），不是 prefab、
不是 BGM（BGM 已在 §9.9 改异步）、也不是 bundle（预载后 bundle=0ms）。

**改动**：

1. `LobbyPreload`：INTRO 播放 1.5s 后就开始把 LOBBY 视频 bundle+clip 读进来
   （`AssetBundle.LoadFromFileAsync`，掌机上是真实文件，比 UnityWebRequest
   的整包解压回调快一个数量级），切大厅时直接命中缓存：`video bundle=0ms clip=0ms`。
2. `LobbyWarmup`（`conf/lobby_warmup.on`）：INTRO 期间把大厅 SetActive 两帧、
   `CanvasGroup.alpha=0`，把 UGUI/TMP/粒子材质**首绘**的编译成本提前付掉。
   掌机现象是"背景先出来、按钮 4s 后才出现"，对应首绘那次长帧；预热后这次
   长帧会挪到 INTRO 播放期间。

真机复测方法：`conf/lobby_warmup.on` 存在=预热开，删掉=预热关，重启游戏对比
`[Hitch]` 里 `phase=lobby` 与 `phase=lobby-warmup` 的毫秒数。

**d) INTRO 去掉 splash（2026-11-06）**：原版流程是
`Splash_Logo → Splash_Warning → Video_Intro`（各 1.2s/1.5s 自动推进）。
掌机版直接在 `UIIntroView.Show()` 里 `SetPhase(Video_Intro)`，进界面就开播：

```
[UIIntro] 播放 INTRO → file:///.../INTRO.mp4     ← 紧跟 prefab 创建，无 splash
```

Logo/Warning 两个根节点仍然保留在 prefab 里（不再激活），点整层/A 键跳过逻辑不变。

---

## 10. 交接说明（2026-11-09）

大厅 4 秒定格、剧情 UI 贴边两个问题**本次未解决**，后续接手请看
[`FIVEHEARTS_遗留问题交接.md`](./FIVEHEARTS_遗留问题交接.md)：里面有现象、设备/容器实测数据、
每次实验的否定证据、容器测试陷阱，以及建议的下一步（含可直接回退的提交号）。

<a id="trimui-cedar"></a>

## 11. TrimUI 1.0.6 的 FiveHearts（2026-12-19）

该端口附带的 H700 CedarC 依赖 glibc 2.34，设备为 2.33。固件提供了另一套
CedarC，`VConfig` 长 208 字节，像素格式、帧缓冲数和 memops 偏移为
48、76、136。两套 ABI 不能混用。保持 `unity.toml` 的 `path = "yuv_gpu"`，
由 VPU 解码 H.264，CPU 按 stride 和裁剪范围打包 I420，GLES 色转。

仅在本游戏的 TrimUI 版 `Roms/PORTS/FiveHearts.sh` 中，将添加
`$GAMEDIR/libs` 的库搜索路径设置段替换为下面的内容，保留其余 PortMaster、
手柄映射和 ALSA 初始化。未知版本或库指纹不符时走 FFmpeg。

```sh
# FiveHearts on TrimUI 1.0.6. Keep the H700 libs/ out of the dynamic
# linker's search path, including for indirect CedarC dependencies.
export LD_LIBRARY_PATH="/usr/trimui/lib:/mnt/SDCARD/System/lib"
export BD_CEDAR_TRIMUI=0
if [ "$(cat /etc/version 2>/dev/null)" = 1.0.6 ] && [ -c /dev/cedar_dev ] &&
   [ -r /usr/lib/libawh264.so ] &&
   sha256sum /usr/lib/libvdecoder.so 2>/dev/null | grep -q '^351cc5a88f0caf64ebc2f665f651a3fd337b8326782ec4cc4c9b43df8492a3f2 '; then
  export BD_CEDAR_TRIMUI=1
fi
```

`BD_CEDAR_TRIMUI` 未设置时保留 H700 私有库和 AddVDPlugin 路径。
设为 1 时只显式打开固件的 libvdecoder 和 libawh264，通过 CedarPluginVDInit
注册 H.264。不要把 `BD_CEDAR_LIBS` 指向系统库目录。调试软解时将上述变量
`BD_CEDAR_TRIMUI` 固定为 0。恢复旧版时一并恢复旧启动脚本和 unityloader。

保留玩家原来的电源设置。本机通过 PORTS 的 `default.sh` 默认进入省电档
（最高 816 MHz），无需写入单游戏配置。该档位下，正式版片头 11.05 秒样本中
进程 CPU 从旧版软解约 217% 降至 127%（单核 100%），Cedar 中断增加 331 次，
ALSA 硬件指针推进 11.04 秒。希望缩短大厅加载时间时，可在菜单中手选
Balanced（平衡模式），验证后可切回原档位。

验证时检查进程 maps 中的 `/usr/lib/libvdecoder.so`、`/usr/lib/libawh264.so`、
`/dev/cedar_dev` 文件描述符和 `cedar_dev` 中断增量。单看 VE 时钟计数不可靠，
TERM 快速退出后该计数可能保持 1。帧率取带日志版的 `[BD-VIDEO] publish`，
不要把 GPU 中断当作帧率。片头包中 INTRO.mp4 为 1280×720、30 fps、BT.709
有限范围，完整解码 1843 帧，末帧 PTS 为 61400000 µs。游戏会自动转入大厅，
诊断版省电档片头实测 29.9–30.1 fps。第一次加载大厅仍有 Unity 长帧，
诊断版省电档约 8 秒，平衡档约 4 秒。大厅视频结束后 flush 使用
ResetVideoDecoder 复用引擎，平衡档诊断版回绕窗口 29.0 fps，随后约 30 fps。
正式版关闭 publish 日志。省电档下观察到大厅视频读指针从 14682916 回到
2101936 后继续推进，回绕前后画面正常，ALSA 指针和 Cedar 中断持续增长。
固件分配缓冲时也会打印 `CdcIonFree errno:22`，需同时检查 ION 占用和 fd
是否跨循环增长。该次回绕期间警告未增加，fd 保持 53 个，sys_user 堆
orphaned 总量保持 14585856 字节。前次退出游戏后该计数归零，Cedar 中断
停止，VE 时钟计数保持 1，下一次启动仍可正常硬解。

### FiveHearts 和 FiveHearts2 的 ION 探测日志过滤（2026-12-24）

TrimUI 1.0.6 的 `libcdc_base.so` 使用 `CdcIonFree(fd, 0)` 探测旧式 ION
接口。探测和实际释放失败可能打印完全相同的文本。两款游戏分别加载
下列过滤器，保持固件、解码接口和原始返回值不变。在 ARM64 开发
容器内从仓库根目录编译，产物分别放到各自的 `unityloader` 同目录。

```sh
gcc -O2 -Wall -Wextra -Werror -fPIC -shared -fno-omit-frame-pointer -fno-builtin \
  -Wl,-z,defs -s scripts/fivehearts/trimui_cedar_log.c -ldl -o /tmp/trimui_cedar_log.so
```

在上述固件选择完成后，只替换 `FiveHearts.sh` 和 `FiveHearts2.sh` 中执行程序的那一行，
保留下方的 `ec=$?` 和 PortMaster 退出处理。过滤器只随该命令加载。

```sh
# TrimUI 1.0.6: suppress only CdcIonIsLegacy's handle-zero EINVAL.
cedar_filter="$GAMEDIR/trimui_cedar_log.so"
if [ "$BD_CEDAR_TRIMUI" = 1 ] && [ "${BD_CEDAR_LOG_RAW:-0}" = 0 ] &&
   [ -z "${LD_PRELOAD:-}" ] && [ -r "$cedar_filter" ] &&
   [ /usr/lib64/libcdc_base.so -ef /usr/lib/libcdc_base.so ] &&
   sha256sum /usr/lib/libcdc_base.so 2>/dev/null | grep -q '^1e1dae1553638ee49c17bad00c25b6e5e4d749804a37067f3351524f35d1b2dc '; then
  LD_PRELOAD="$cedar_filter" "$program" "$config" >> "$log_file" 2>&1
else
  "$program" "$config" >> "$log_file" 2>&1
fi
```

上述库的 AArch64 调用位置和格式串偏移固定。仅当 `CdcIonIsLegacy`
调用 `CdcIonFree` 且输出完整匹配第 265 行的 `ret -1 errno:22` 时省略。
升级固件后不要直接替换哈希。重新核对函数、栈帧与格式，无法核实时
保留原日志。设置 `BD_CEDAR_LOG_RAW=1` 可停用过滤。恢复原启动脚本并
删除该游戏的 `trimui_cedar_log.so` 即可回退。

单独编译 `gcc -O2 -fno-builtin tools/tests/test_trimui_cedar_log.c -ldl -o /tmp/logtest`。
在已核对固件的掌机上分别测试直接加载和经 `/usr/lib/libvdecoder.so`
间接加载。在与过滤库同目录的临时测试目录运行下列命令。

```sh
set -e
for lib in /usr/lib/libcdc_base.so /usr/lib/libvdecoder.so; do
    ./logtest "$lib" > plain.log 2>&1
    LD_PRELOAD="$PWD/trimui_cedar_log.so" ./logtest "$lib" > filtered.log 2>&1
    test "$(grep -c 'errno:22' plain.log)" = 40
    test "$(grep -c 'errno:22' filtered.log)" = 1
    awk '/^BEGIN probes$/{p=1;print;next} /^END probes$/{p=0} !p{print}' plain.log > expected.log
    cmp expected.log filtered.log
done
```

两条路径实测均消除 39 条探测输出，保留同文的直接释放失败、探测
`errno:9` 和普通错误。独立 720p30 H.264 样片两组均输出 90 帧，逐帧
PTS 和 Y/U/V 采样校验值一致，除 39 条探测外其余日志逐字相同。

<a id="trimui-audio"></a>

## 12. TrimUI 1.0.6 待查问题（2026-12-19）

### 首次进入大厅时画面停住

正式版 `conf/diag_trace.log` 记录了两次 `phase=lobby` 长帧。省电档自然播完片头后为
7828 ms，另一次跳过片头后为 10600 ms。后一次大厅 Show 用时 32 ms，
BGM 异步就绪用时 338 ms，长帧结束后才开始背景视频的 Prepare（551 ms）。
排查时优先拆分 Show 结束到首次绘制完成之间的耗时。大厅背景视频关闭音轨，
音乐由游戏另播。大厅长帧和下述剧情音频问题分别跟踪。

### 画面流畅时偶尔听到人声卡顿

最近一次正式版在 17:47:45.655 记录 `VideoStarted name=1_03_0_0`（第一章节点
10300）。以此为起点，约 1.90、7.09、13.18、16.00 秒处分别记录了 264、432、
177、264 ms 的 Unity 长帧。此时阶段标签仍是 `lobby-video-play`，归属片段要按
`StoryTrace` 判断。上述时间是日志相对时间，听到卡顿的具体时刻尚未确认。

- 掌机与本地同名 bundle 的 SHA-256 一致。离线解码音乐、人声、音效三条
  48 kHz 双声道 AAC 均成功，每轨 2860 包，PTS 步进均为 1024 个采样，
  去除起始预填充后各 60.992 秒。原人声在四个对应时间窗都有信号。
- 此次 `log.txt` 没有 ALSA underrun。此前平衡档诊断版片头曾有两次，
  发生在另一轮测试。正式版缺少逐轨输出和混音队列记录，尚不能确定是
  Unity 供音间断、混音后缺样还是设备输出异常。
- 复测优先对齐同一片段的听感时间、`[Hitch]` 和音频事件。按音轨记录
  `AMediaCodec_dequeueOutputBuffer` 输出间隔、PTS 和样本数，在
  `FMODAudioDevice::runAudio` 记录混音调用间隔、耗时和补充前 SDL 队列最低值，
  同时核对 ALSA 欠载。现有 `[BD-AUDIO]` 是补充后的低频快照，不能排除短时断流。
  仅凭长帧超过 SDL 队列目标 75 ms 无法判定欠载，混音运行在独立线程。

### 2026-12-21 剧情配音隔离回放

TrimUI 1.0.6 上将同哈希的 `1_03_0_0.bundle` 复制到临时目录作为
`intro.bundle`，沿用正式配置、游戏库、Cedar 和 GLES。三次都从片头场景启动，
日志、素材副本和 FMOD 录音放在 tmpfs，独立 conf/cache，未经过剧情 UI、字幕、
存档和 SD 读片。每档一次，记录的是诊断版，未做扬声器录音。

以下窗口从第 2 轨首次输出到首次交付 PTS ≥ 50 秒。静音只统计首尾非零块
之间的连续全零 FMOD 块，每块 1024 帧，约 21.33 ms。原三轨离线合成按同样
块长检查，仅开头 28 块全零。表中 publish 是整轮 120 帧日志窗口的中位数。

| CPU 档 / SDL 目标 | publish fps | 交付耗时 | 静音段 | 合计 | 最长 | SDL 补充前最低余量 |
|---|---:|---:|---:|---:|---:|---:|
| 省电 816 MHz / 75 ms | 26.5 | 56.435 s | 71 | 3.285 s | 149.3 ms | 53.67 ms |
| 省电 816 MHz / 150 ms | 26.6 | 56.318 s | 73 | 2.880 s | 106.7 ms | 128.67 ms |
| 临时平衡 1200–1800 MHz / 75 ms | 28.8 | 51.656 s | 16 | 0.811 s | 128.0 ms | 53.67 ms |

- 在整个解码区间，省电两次每轨分别交付 2680、2700 包。除开头两包 PTS
  都是 0，之后各轨无断点。三轨解码单次最长 1.78、1.44 ms，人声交付
  间隔最长 352.87、311.17 ms。FMOD 调用最长 5.26、2.28 ms，SDL 未观察到
  空队列、推送失败或环形缓冲丢样。48 kHz 双声道经 ALSA 输出到 96 kHz
  设备，约每秒抓一次 status，播放中各轮只有一个 RUNNING trigger，日志无
  underrun。两轮省电退出时各见一次 XRUN，分别晚于最后一次混音 53.70、
  35.24 ms。低频快照本身不能排除全部瞬时欠载。
- 上表的每段静音结束前 50 ms 内都交付过人声包。将原人声和 FMOD 混音
  按 100 ms 窗口对齐，原音轨第 1.4 到 50.0 秒之间在混音中额外延长
  6.229、6.165、1.557 秒。这个量包含未完全静音的时序变化，不等于静音总长，
  也不能当作相对画面的音画偏移。
- 断续已存在于 FMOD 交给音频总线的 PCM 中，增加 SDL 目标深度仍频繁复现。
  视频 publish 低于 30 fps 时，三轨同步成批交付且媒体时间推进偏慢。平衡档
  缓解但未消除。视频输出队列多次达到 6 帧上限，单凭队列满或长帧无法
  确定阻塞点。下方对照实验分别验证了音频空等待和视频输入限制的影响。

**复测方式**　仅 RelWithDebInfo + `BD_ENABLE_LOG=ON`，显式指定
`JNIVM_ENABLE_RETURN_NON_ZERO=OFF`。设置 `BD_AUDIO_PROBE=1`、
`BD_AUDIO_QUEUE_MS=75`（对照 150），可选 `BD_AUDIO_PROBE_PCM` 指向独占
新文件 `fmod.pcm`，最多录 120 秒。每次仅一个播放实例，录音和 stderr 都写
入独立内存目录，记录启动时实际的 `SDL_AUDIODRIVER` 到 log.txt。将该 PCM
子设备的 `/proc/asound/card*/pcm*p/sub*/status` 顺序采集到 status.txt。
分析时三文件同目录，`--until` 仅限定 PCM 统计，其他计数覆盖整个解码区间
或日志。波形比对需 NumPy、SciPy 和原人声 48 kHz 双声道 S16LE 裸 PCM。

```sh
python tools/audio_probe.py --alsa --pcm --track 2 --until 50 run/log.txt
python tools/audio_match.py --track 2 voice.pcm run/fmod.pcm
python -B -m unittest discover -s tools/tests -p test_audio_probe.py -v
```

### 2026-12-21 多轨 AAC 空轮询修复

在同一个临时版本中分别测试原路径、仅跳过同步音频零超时等待、再放宽视频
输入限制、再跳过视频输入的零时长等待。各运行 32 秒，仍为省电档和 75 ms。
原路径约 20.7 秒的播放中有 23 段整块静音，视频提交约 26.2 fps。一次状态
快照中每条音轨已等待 14525 次，三轨等待耗时累计约 4.01 秒。Unity 在同一
循环中轮询所有轨道，同步 AAC 需要下一次输入才能产生更多输出。原路径会
调用 `wait_for(0)`，连续空轮询还会触发 200 µs 退避，等待时间逐轨累积。

仅跳过同步音频空等待就达到 30.0 fps，三组实验均无片中整块静音。视频
输出队列仍会满，因此保留四个输入槽、六帧输出上限和原视频退避。
`thunks/ndk/media.cpp` 从 extractor 传递多音轨标记，仅在
`BD_CEDAR_TRIMUI=1`、多音轨源、AAC、输出队列为空、`timeout_us == 0`
时跳过等待。保留格式变化、EOS 和有超时的等待。单音轨、H700 和普通软解
启动路径保持原策略。回归测试见 `tools/tests/test_media_audio_poll.cpp`。

实际补丁在上述隔离环境中完整复测。首轮三轨各 2860 包，首轮 1820 次
视频提交均速 30.00 fps，片尾由游戏重新准备播放器。第 2 轨交付到 50 秒
用时 49.576 秒，片中整块静音从 71 段降到 0，SDL 最低余量 53.67 ms，
未见 ALSA 欠载。原人声第 1.4 秒与 59.7 秒的匹配延迟相同。诊断探针
`[BD-AP] present` 记录送往视频桥的时刻及 PTS，同 PTS 的 FMOD 混音时刻
相对提交中位数约晚 173 ms，未见持续扩大。两者都在最终设备输出之前，
不能据此推算扬声器和屏幕的实际延迟。回绕处有 1.28 秒静音，含片头原有
静音和播放器重新准备，单次匹配前需按回绕拆分日志及录音。

### 正式版 SD 卡回放对照

2026-12-21 在同一台 TrimUI 上按旧版、新版顺序各跑 76 秒，省电档
816 MHz、SDL 默认 75 ms。用 SD 卡上同哈希的 `1_03_0_0.bundle` 副本
代替临时片头，两版均关闭日志探针。仅在隔离进程中通过 `LD_PRELOAD`
记录送入 `SDL_QueueAudio` 的 48 kHz 双声道 S16 PCM、入队前余量和返回值。
正式启动脚本无旁录。以第一个非零采样为起点，统计其后 50 秒内连续至少
1024 帧双声道全零的区间。这个窗口与上方诊断版按 PTS 划分的窗口不同。

| 指标 | 旧版 | 修复版 |
|---|---:|---:|
| 片中全零区间 | 97 段，合计 4.381 s | 0 段 |
| 原人声 1.4 到 50.0 秒在输出中额外延长 | 4.907 s | 0 s |
| 启动 3 秒后入队前最低余量 | 53.67 ms | 53.67 ms |
| SDL 推送失败 / 观测到的 ALSA XRUN | 0 / 0 | 0 / 0 |
| 进程 CPU（约第 15–62 秒，单核为 100%） | 111.4% | 129.2% |

修复版首轮从起声到回绕前约 59.88 秒，片中没有上述全零区间。用原人声
48 kHz 波形按 100 ms 窗匹配，298 个相关系数至少 0.8 的窗口（首尾在
1.4 和 59.7 秒）相对首窗的偏移均小于 5 ms。回绕仍有约 1.26 秒静音。
旧版和修复版分别观察到 2 和 4 次视频解码初始化，`CdcIonFree` 的
`errno:22` 警告分别为 78 和 156 条。新版本已进入下一轮，退出回菜单后
VE 的 `enable_cnt` 仍为 1。长期循环资源占用和实际剧情 UI 负载尚未量化。

本次音频修复仅替换 FiveHearts 的 `unityloader`。部署后用户在真机上
确认剧情配音卡顿已解决。若需回退，在游戏退出后还原原版同名文件即可。

### Anbernic H700 多轨音频适配

H700 的 FiveHearts 使用独立的 Release 构建目录，按 `BUILD-DOCKER.md`
的正式版命令增加 `-DBD_IMMEDIATE_MULTITRACK_AAC=ON`。此选项默认关闭。
沿用原启动脚本，保留 `FiveHearts/libs` 在 `LD_LIBRARY_PATH` 首位，
**不设置** `BD_CEDAR_TRIMUI`。这样可只启用同步多轨 AAC 的零超时轮询
修复，视频仍用 H700 私有库及 AddVDPlugin。显式设置
`BD_CEDAR_TRIMUI=0` 仍会禁用这两项。只需替换 `unityloader`。

H700（glibc 2.35）独立测试通过单轨和双轨 AAC 轮询、正超时、EOS 和
flush 检查。合成 720p30 H.264 短片送入 90 帧，基线 `05a9a72` 和新版
均返回 88 帧，末帧 PTS 为 2.900 秒，时间戳递增。独立程序仅加载私有库
再从 main 返回也会在退出时崩溃。按游戏的 `_exit` 路径结束则正常。
这项检查未覆盖完整游戏或实际剧情听感。

<a id="trimui-startup"></a>

## 13. TrimUI 内嵌启动视频（2026-12-30）

FiveHearts1、FiveHearts2 和 FiveHearts2+DLC 共用同一份 Release 版 `unityloader`。
三个目录均只替换可执行文件，部署前后各自的 `unity.toml` 校验值一致。启动脚本、存档和游戏内 INTRO 素材保持原样。

### 试动画 15 · 整屏半幅倍频

当前内嵌「小兽咆哮」的 `小兽咆哮-B版-整屏半幅倍频-待机2秒-总长5秒.mp4`（静音 H.264，640×480，32 fps，160 帧）。
启动层预热后先黑屏 1.2 秒，视频播放满 3 秒且首个游戏帧完成后即可交接。
加载较慢时，视频在 5 秒结束后保持末帧，播放计时满 6 秒开始渐隐，满 7 秒后保持黑屏等待游戏。
更换视频和回退条件见[容器构建文档](../BUILD-DOCKER.md#内嵌启动视频)。

ARM64 容器中用 `StartupVideo` 逐毫秒推进播放时钟，160 帧均按源时间戳输出，推进到 8 秒未循环。
此检查验证解码与选帧逻辑，掌机实际显示帧率需另行测量。
三个目录的正式版 SHA-256 均为 `685278149fcadc7ab02e01537ab5483b54dc0a127f2cf60eb0b753725dace410`，与构建产物一致。

### 试动画 12 · 上版真机验收

上一版使用 `缩短1秒-待机2秒.mp4`（静音 H.264，640×480，16 fps，4.5 秒）。

- ARM64 容器中用 `StartupVideo` 解码内嵌资源，72 帧均按预期时间输出，推进到 8 秒未循环。
- 三个目录的正式版 SHA-256 均与构建产物一致，值为 `0a4e4d1993eec1028faea9dff96efbd6a5c5604dbb214d409c5addbaadf379d5`。
- 部署后用户确认真机测试通过。

---

<a id="miniloong"></a>
## 14. MiniLoong（RK3566 / LoongOS）视频硬解（2026-12-26）

设备：MiniLoong（`/proc/device-tree/model` = `Rockchip RK3566 RK817 MINILOONG LP4X Board`），
LoongOS 1.4.0.52，kernel 5.10.209，glibc 2.38，720×960@60 面板，显示由 weston（DRI）合成。
端口根目录 `/mnt/sdcard/Roms/ports/FiveHearts`（不是 `/mnt/mmc/...`）。SD 卡是 vfat 且默认
`noexec`：直接跑 `FiveHearts.sh` 会 `Permission denied` / 退出 126，先
`mount -o remount,exec /mnt/sdcard`。这台没有 TrimUI 的 dmenu `/tmp/.next` 交接，在 weston 里
`cd FiveHearts && nohup setsid bash ../FiveHearts.sh >/tmp/fh.log 2>&1 </dev/null &` 即可。

### 14.1 现象与根因

BrickGame 分支构建的 `unityloader` 部署到 FiveHearts 后：游戏 UI、静态 poster 正常，所有
VideoPlayer 画面都是黑屏。游戏自己的诊断 `conf/diag_trace.log`：

```
22:36:01.812 [Error] [UILobby] LOBBY 播放错误: VideoPlayer cannot play clip : Assets/FiveHearts/AssetBundleSource/StoryVideos/LOBBY.mp4

Cannot read file.
```

能播放的机器上 intro 会紧接着出现 `[VideoTrace] prepared channel=0 name=INTRO ... failed=False`
和 `[StoryTrace] OnVideoPrepared`；这台完全没有 `prepared` 行。

打开 `BD_ENABLE_LOG=ON` 的排查版后，`log.txt` 第一现场：

```
[BD-MEDIA] extractor new
[BD-FFMPEG] dlopen libavutil.so.56 failed: libavutil.so.56: cannot open shared object file: No such file or directory
[BD-FFMPEG] dlopen libswresample.so.3 failed: ...
[BD-FFMPEG] dlopen libswscale.so.5 failed: ...
[BD-FFMPEG] dlopen libavcodec.so.58 failed: ...
[BD-FFMPEG] dlopen libavformat.so.58 failed: ...
```

MiniLoong 固件只带 **FFmpeg 6.1**：`libavcodec.so.60.31.102`、`libavformat.so.60.16.100`、
`libavutil.so.58.29.100`、`libswresample.so.4.12.100`、`libswscale.so.7.5.100`
（`/usr/bin/ffmpeg` 6.1，`--enable-rkmpp --enable-rkrga`）。`bd_ffmpeg::ensure_loaded()` 只
dlopen 4.2 的 soname → 五个全失败 → `AMediaExtractor_new` / `AMediaCodec_createDecoderByType`
返回 null → Unity VideoPlayer 报 `Cannot read file.` → 视频 RenderTexture 保持黑色；
UI / poster 不走 VideoPlayer，所以照常可见。全盘 `find / -name 'libavcodec.so.58*'` 也为空。

**不是 `libs/` 造成的**：把 `FiveHearts/libs` 改名 `libs.h700-disabled`（启动脚本随之不再把
它放进 `LD_LIBRARY_PATH`，loader 也找不到 `<exe>/libs`，`/proc/<pid>/maps` 无 `libvdecoder`）
后重试，仍是同一句 `Cannot read file.`。`libs/` 是 H700 的 CedarC 私有库，这台没有
`/dev/cedar_dev`，对 MiniLoong 无益；修好后已把 `FiveHearts/libs.h700-disabled` 整个删除
（FiveHearts2 安装包自始不含 `libs/`）。

### 14.2 实现：FFmpeg 6.1 + Rockchip MPP `h264_rkmpp`

固件的 FFmpeg 6.1 已经把 Rockchip MPP 接成 `h264_rkmpp` 解码器
（`ffmpeg -decoders | grep h264_rkmpp`；`ffmpeg -hwaccels` 有 `rkmpp`；
`ffmpeg -c:v h264_rkmpp -i <h264.mp4> -f null -` 本机实测可解）。

- `thunks/ndk/ffmpeg_optional.cpp`：`LIBAVCODEC_VERSION_MAJOR >= 60` 时 dlopen FFmpeg 6.1 的
  soname（`libavutil.so.58` / `libswresample.so.4` / `libswscale.so.7` /
  `libavcodec.so.60` / `libavformat.so.60`），否则保持原来的 4.2 列表。
- 新增 `bd_ffmpeg::preferred_video_decoder(id)`：`/dev/mpp_service` 存在且
  `avcodec_find_decoder_by_name("h264_rkmpp")` 找得到时，H.264 返回 `h264_rkmpp`；其它 codec
  和没有 MPP 的机器仍走 `avcodec_find_decoder(id)`。`BD_VIDEO_DECODER=software`（或 `0`）可强制
  软件 H.264 做 A/B。
- `thunks/ndk/media.cpp` 的 `AMediaCodec_createDecoderByType` 与
  `projects/unityloader/startup_video.cpp` 都改用这个选择函数。
- `h264_rkmpp` 由 MPP 硬解、经其内部 hwframe transfer 输出 NV12（`frame->format=23`）；现有
  `append_video()` 的 sws NV12→YUV420P、`bd_video` 的 I420→GLES 色转/上传、`yuv_gpu` 配置
  全不变，`unity.toml` 不用改。`thunks/ndk/ffmpeg_optional.h` 的 dlopen 符号表补了
  `avcodec_find_decoder_by_name`（仍全部走 `dlsym`，不新增链接依赖）。
- CMake 选项 `-DBD_RKMPP=ON -DBD_FFMPEG6_INCLUDE_DIR=<含 libavcodec/ 的目录>`：只给
  `thunks/ndk/media.cpp`、`thunks/ndk/ffmpeg_optional.cpp`、
  `projects/unityloader/startup_video.cpp` 三个源文件加 FFmpeg 6.1 头文件目录，其它构建照旧用
  系统 FFmpeg 4.2 头文件（未加 `BD_RKMPP` 的 H700/TrimUI 构建行为不变）。

容器内构建（`/opt/ffmpeg6/include` 是准备好的 FFmpeg 6.1 头文件，来源为 Ubuntu 24.04
noble arm64 的 `libavcodec-dev` / `libavformat-dev` / `libavutil-dev` /
`libswresample-dev` / `libswscale-dev` 6.1.1 dev 包，只取 include）：

```bash
# 排查档（RelWithDebInfo + LOG=ON，不 strip）——build-miniloong-rel
cmake -S . -B build-miniloong-rel -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=cmake/aarch64-linux-gnu.cmake -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DBD_ENABLE_LOG=ON -DBD_ENABLE_TRACE=OFF -DBD_ENABLE_VERBOSE=OFF -DIL2CPP_TRACE=OFF \
  -DJNIVM_ENABLE_RETURN_NON_ZERO=OFF -DBD_RKMPP=ON -DBD_FFMPEG6_INCLUDE_DIR=/opt/ffmpeg6/include
cmake --build build-miniloong-rel -j"$(nproc)" --target unityloader

# 发版（Release + LOG 全 OFF + strip）——build-miniloong-release，配方相同只改 build dir/类型/LOG
cmake -S . -B build-miniloong-release -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=cmake/aarch64-linux-gnu.cmake -DCMAKE_BUILD_TYPE=Release \
  -DBD_ENABLE_LOG=OFF -DBD_ENABLE_TRACE=OFF -DBD_ENABLE_VERBOSE=OFF -DIL2CPP_TRACE=OFF \
  -DJNIVM_ENABLE_RETURN_NON_ZERO=OFF -DBD_RKMPP=ON -DBD_FFMPEG6_INCLUDE_DIR=/opt/ffmpeg6/include
cmake --build build-miniloong-release -j"$(nproc)" --target unityloader
aarch64-linux-gnu-strip build-miniloong-release/unityloader
```

### 14.3 实机验证（2026-12-26，MiniLoong 192.168.31.116）

排查档（LOG=ON）启动后 `log.txt` 关键行：

```
[BD-FFMPEG] H264 decoder: h264_rkmpp (Rockchip MPP hardware)
[BD-MEDIA] create decoder mime=video/avc codec=27 found=h264_rkmpp
[BD-MEDIA] codec started type=0
[BD-MEDIA] decoded frame=0 format=23 bytes=1382400 pts=0 range=17..128
[BD-VIDEO] publish: 30.0 fps over 120 frames, 1.0 submits per publish
[BD-VIDEO] swap: ... drop=0 ...
```

`/proc/<loader-pid>/maps` 有 `/usr/lib/librockchip_mpp.so.0`，fd 里有 `/dev/mpp_service`（硬解在跑）。
游戏诊断：`prepared channel=0 name=INTRO current=True failed=False` 与 `OnVideoPrepared` 出现；
intro 61.4 s 播完（`loop=True` 会自动重播并再次 prepared）；两次 UDP `tap a` 进入大厅后
`phase=lobby-video-play` 出现，无 `Cannot read file` / `LOBBY 播放错误`。

`weston-screenshooter` 抓屏（720×960 竖拍，画面本身旋转 90°）：intro 显示人物视频帧；大厅背景
视频在两张间隔 3 s 的截图之间明显变化（整帧平均绝对差 ≈14.7），不再是修复前的静态 poster+黑
视频区。修复前/后的抓屏留在主机的 `build-arm64-dev/shot-*.png`（不随仓库发布）。

发版 `build-miniloong-release/unityloader` 为 6,484,552 字节、已 strip，
sha256 `6b32432cc4a56735d411bdfb8d91edb528dfd295bb85f10468451dbb37bc8c16`，已部署到
`/mnt/sdcard/Roms/ports/FiveHearts/unityloader`（设备端 `sha256sum` 一致）。用正式
`FiveHearts.sh` 启动后 `log.txt` 只有 SDL/EGL 原生噪声，`grep -F [BD-` 计数 0（LOG=OFF 发版）；
diag 同样出现 `prepared channel=0 name=INTRO ... failed=False`，`/proc/<pid>/fd` 有
`/dev/mpp_service`，maps 有 3 段 `librockchip_mpp.so.0`，`weston-screenshooter` 抓到正在播放的
intro 视频帧。回退：用本机备份 `unityloader`（原 sha256
`70b0b0d81a2c83a7af4f469d8b663a5cfa5d483cc1e40d3d0186dad334136d9d`）覆盖即可。
`FiveHearts/libs`（原改名 `libs.h700-disabled`）已删除——MiniLoong 不需要 libs，删掉不影响运行。

---

<a id="fivehearts2-miniloong"></a>

## 15. FiveHearts2 试玩版（阿西，美女室友竟然...？2）MiniLoong 安装包（2026-12-26）

`C:\Users\15349\Desktop\Zip` 的 H700 / Trimui 两个 `FiveHearts2-*-Demo.zip` 是同一份试玩版
（`com.fivehearts.offline.demo`，Unity 2022.3.62f2）。逐项比较两份 zip 的 `FiveHearts2/`
负载后，除 `gamecontrollerdb.txt`、`unityloader`、启动脚本与 README 外，游戏代码/资源
（`gamedata/`、`conf/FiveHearts/ContentPacks/core/`，111 段剧情 + 片头/大厅）逐字节一致。
H700 包的 `unityloader` 就是原版 sha `70b0b0d8…`（MiniLoong 上用它会回到 FFmpeg 4.2 黑屏）。

### 15.1 已安装到 MiniLoong

- `/mnt/sdcard/Roms/ports/FiveHearts2/`（139 个文件，约 849 MiB，含 `gamedata`、`conf`、
  `unity.toml`、`gamecontrollerdb.txt` 与 MiniLoong 的 `unityloader`）
- `/mnt/sdcard/Roms/ports/阿西，美女室友竟然...？2.sh`（MiniLoong 专用启动脚本）
- `/mnt/sdcard/Roms/ports/images/阿西，美女室友竟然...？2.png`（封面，沿用本机
  `Roms/ports/images/<脚本同名>.png` 约定）
- 没有 `libs/`、没有 `trimui_cedar_log.so`。
- 启动脚本比 H700 包多了：`mount -o remount,exec /mnt/sdcard`（LoongOS 的 vfat 默认
  noexec）、`XDG_DATA_HOME/XDG_CONFIG_HOME=$rundir/conf`、`BD_CEDAR_TRIMUI=0`。
- 已从 `noexec` 状态实机启动验证：脚本自动 remount，游戏起来；diag 出现
  `prepared channel=0 name=INTRO ... failed=False`，`/proc/<pid>/fd` 有 `/dev/mpp_service`，
  maps 有 `librockchip_mpp.so.0`（3 段）；`log.txt` 无 `[BD-*]`（Release 发版）；抓屏显示
  片头视频在播。`find ... -type f | wc -l` = 139，逐个文件大小与 zip 一致。
- 安装后临时放在 `fftest/FiveHearts2-MiniLoong-Demo.zip` 的包已从掌机删除（SD 剩余约 4.5G）。

### 15.2 MiniLoong 专用安装包

`C:\Users\15349\Desktop\Zip\FiveHearts2-MiniLoong-Demo.zip`（823,057,286 字节，
sha256 `a2bfb7e0a1cca64e1d845063b21c2a7d90920f42b0646aceaa4c726f9cc51c6c`；142 个条目、
解压 886,797,101 字节）。布局：

```
README-部署.txt
Roms/ports/阿西，美女室友竟然...？2.sh          (100755)
Roms/ports/images/阿西，美女室友竟然...？2.png
Roms/ports/FiveHearts2/unityloader              (100755, MiniLoong rkmpp release 6b32432c…)
Roms/ports/FiveHearts2/unity.toml
Roms/ports/FiveHearts2/gamecontrollerdb.txt
Roms/ports/FiveHearts2/gamedata/…
Roms/ports/FiveHearts2/conf/FiveHearts/ContentPacks/core/…
Roms/ports/FiveHearts2/conf/il2cpp/…
```

相对 H700 包：数据原样；`unityloader` 换成 MiniLoong 的 `BD_RKMPP` Release 构建
（sha256 `6b32432cc4a56735d411bdfb8d91edb528dfd295bb85f10468451dbb37bc8c16`）；封面路径改
`Roms/ports/images/`；启动脚本/README 改 MiniLoong 路径；删掉 H700 的 `libs/` 和 TrimUI 的
`trimui_cedar_log.so`。压缩方式沿用原包：`.bundle` 113 个 store，其余 deflate；带 Unix
权限位。SHA 已追加到 `FiveHearts2-Demo-SHA256.txt`。
