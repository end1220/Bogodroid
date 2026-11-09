# FiveHearts 掌机移植 —— 遗留问题交接文档

> 2026-11-09 整理。本次会话结束时**三个问题都未解决/无明显改善**，以下把现象、实测数据、
> 试过的方案与否定证据全部记录，供新会话接手。请先读 §4「建议的下一步」再看 §2 的实验时间线。

---

## 1. 环境与交付物位置

| 项目 | 路径 |
|---|---|
| Unity 工程 | `E:\BaiduNetdiskDownload\Games\FiveHeartsProject` |
| 构建 APK | `cd E:\BaiduNetdiskDownload\Games\FiveHeartsProject && python Tools\unity_batch.py build-apk --wait`（约 3 分钟） |
| 移植仓库（loader / 脚本 / 文档） | `D:\Locke\gitee\Bogodroid-brickgame` |
| 出包目录（拷进 SD 卡） | `D:\Locke\gitee\LinuxArmPorts\fivehearts_port_stage\FiveHearts` |
| 构建产物同步 | `python D:\Locke\gitee\LinuxArmPorts\fivehearts_port_stage\hwtools\sync_apk.py` |
| 掌机 agent | `D:\Locke\gitee\dropbeak\dist\dropbeak-cli.exe`，`set DROPBEAK_HOST=<掌机IP>` |
| 容器测试镜像 | `bogo-arm64-test:20.04`（qemu + 软件 GL，**比掌机慢 3~4 倍**） |
| 容器测试脚本 | `D:\Locke\gitee\Bogodroid-brickgame\scripts\fivehearts\*.sh` |
| 容器启动样例 | `docker run --rm --platform linux/arm64 -v "D:/…/FiveHearts:/game" -v "D:/…/tmp/docker-boot:/boot" -v "D:/…/scripts/fivehearts:/work/scripts/fivehearts" -e SECS=80 -e BD_PAD_REPLAY="16000:a" bogo-arm64-test:20.04 bash /work/scripts/fivehearts/run.sh` |

掌机侧关键点：

- 游戏目录 `/mnt/mmc/Roms/PORTS/FiveHearts`，必须**从 Ports 菜单启动**（`FiveHearts.sh` 会设置
  音频/权限；用 `dropbeak exec` 直接前台跑会缺环境）。
- 掌机 IP 每次可能变（本次先后 172.16.4.110 / 172.16.6.12 / 172.16.6.199），`dropbeak ping` 确认在线。
- **同步铁律**：`gamedata` 下这 7 个文件必须来自同一次构建，缺一个就会启动即 SIGSEGV
  （曾因 `libunity.so` 用旧版崩溃，tombstone 报 `stack pointer is close to top of stack`）：

  ```
  lib/arm64-v8a/libunity.so
  lib/arm64-v8a/libil2cpp.so
  lib/arm64-v8a/lib_burst_generated.so
  assets/bin/Data/data.unity3d
  assets/bin/Data/boot.config
  assets/bin/Data/Managed/Metadata/global-metadata.dat
  assets/bin/Data/unity_app_guid
  ```

- 日志：`log.txt`（loader stdout，仅少量 Unity 日志）、`conf/diag_trace.log`（DiagFileLogger，
  只收白名单 tag，见 `Assets/FiveHearts/Scripts/Core/DiagFileLogger.cs`）。

现成诊断开关（放到 `conf/` 即生效）：

| 文件 | 作用 |
|---|---|
| `pad_debug.on` | `[PadSnapDiag]` 吸附候选坐标、`[LobbyStat]`/`[LobbySub]` 大厅结构统计、`[StoryUiPos]` 剧情 UI 矩形 |
| `lobby_warmup.on` | 内容为秒数；INTRO 期间隐藏预热大厅（默认 2.5） |
| `lobby_video_delay.txt` | 大厅视频起播延迟秒数（默认 0.35） |
| `story_cover.on` / `story_letterbox.on` | 剧情视频铺满 / 回退 16:9 黑边 |
| `ui_dump_all_on` | 全 UI 层级 dump（`UiDumpProbe`） |

---

## 2. 遗留问题（本次会话结束时状态）

### A. 进入大厅时定格约 4 秒，UI 按钮动画被卡住（**未解决**）

**现象（用户掌机实测）**：背景图很快出现 → 画面定住约 4 秒 → 之后 UI 按钮才随动画出现 →
再约 1 秒大厅视频开始播放。用户的补充观察很关键：**按钮动画是被"冻住"的，一旦视频开始
播放，按钮立刻恢复正常**。

**设备实测**（`[Perf]`/`[Hitch]`，`HitchMs=150`）：

```
[LobbyLoad] show ... total=11ms                      ← Show() 本身只要 11ms
[Hitch] 607ms  @11.6s phase=lobby-warmup             ← 预热只花 0.6s，不是着色器编译
[Hitch] 4166ms @23.7s phase=lobby-video-bind         ← 4 秒长帧
[UILobby] LOBBY 播放中
```

**容器实测**（同一路径，qemu 下放大到 ~6s）：

```
[LobbyLoad] coroutineStart bgm=0ms                   ← BGM 已异步，不在关键路径
[LobbyLoad] show total=11~41ms
[LobbyStep] delay done t=…
[Hitch] 5892~6570ms phase=lobby-video-bind
[LobbyLoad] prepare=523~591ms                        ← Prepare 本身只要 0.5s
```

**已排除的假设（都有实测支撑）**：

| 假设 | 结论 | 证据 |
|---|---|---|
| BGM 同步加载 | 已修，不在关键路径 | `[Audio] BGM 异步就绪 891ms`；`videoStart=8ms` |
| prefab 实例化/激活慢 | 否 | `[PrefabLoad] UILobby instantiate=78~93ms activate=3~4ms` |
| 首绘/着色器编译 | 否 | 预热只占 607ms，预热后 4 秒照旧 |
| 命中区归一化协程 | 否 | 关掉 `CoNormalizeEntryHitAreas` 后长帧仍在 |
| bundle 加载（UWR + LZ4 主线程解压） | **部分** | 改 `AssetBundle.LoadFromFileAsync` 后 bundle 50~166ms、clip 99ms；但之后仍有一次 4~6s 长帧 |
| 把大厅接进 `VideoPlaybackManager` 共享池（原版做法） | **失败** | 掌机/容器都变成**纯黑**（`prepared=True`/`playing=True`/`LOBBY 播放中` 都打了，画面不出）；已回退 |
| 用共享池的 Buf 通道提前 Preload | 无效 | 容器里 `Preload` 的 Prepare 在 INTRO 占着解码器时 8s 超时仍 `prepared=False`（**解码器疑似单会话**） |
| 起播前把 clip 绑好并 Prepare（本次最后尝试） | 无效 | 容器 `[LobbyPrepare] 大厅视频就绪 459ms prepared=True` 后，仍出现 `[Hitch] 5846ms phase=lobby-video-play` |

**当前代码状态**：`UILobbyView` 自己持有 VideoPlayer + RenderTexture；
`GameBootstrap.EnterLobby()` 已改成：`VideoPlaybackManager.Stop()`（只停解码、保留 INTRO 最后一帧）
→ `_lobby.PrepareVideoBeforeShow()`（建播放器 + 绑 clip + Prepare）→ 再 `_lobby.Show()`。
**用户实测仍无改善**。

### B. 剧情界面 UI 没有贴屏幕边界（**未解决**，用户明确"问题依旧"）

用户澄清：按钮**本来就在屏幕内**，只是离边界太远（我此前误把吸附候选日志里的
`Back(22,493)` 当成"UI 在屏幕外"，那是错误判断，已更正）。

**Unity 侧实测**（`GetWorldCorners → WorldToScreenPoint`，640×480，bottom-origin）：

| 节点 | 对齐前 | 现在（10px 边距） |
|---|---|---|
| `Back` 父节点 | bl=(10,423) tr=(33,443) → 距上边 37px | bl=(10,450) tr=(33,470) |
| `Back/Image`（**真正绘制的图标**） | bl=(11,398) tr=(49,440) → 比父节点低 40px | bl=(11,428) tr=(49,470) |
| `Home` 父节点 | bl=(63,377) tr=(96,410) → 距上边 70px | bl=(63,437) tr=(96,470) |
| `Home/Image` | bl=(59,431) tr=(97,473) | bl=(59,428) tr=(97,470) |
| `Pause/Play/Skip/Seek*` | bl y=11（**本来就贴底**） | bl y=11（未动） |
| `Interface` 容器 | bl=(0,-23) tr=(640,60) | 未动 |

关键结论：

1. **底栏本来就贴底**（11px），问题只在顶栏；我前几版把底栏又往上推（44px）反而更远，已撤销。
2. **图标画在子节点 `Image` 上，且该子节点比父节点低 40px**——只移动 `Back`/`Home` 父节点，
   视觉上完全没变化。这就是"改了没效果"的直接原因。
3. 剧情界面里**同名节点不止一个**（`UIStoryOption/Root/Back`、`UIStoryExplore/TopFixed/Back`、
   `AlbumBar/Back`、`UIStorySelect/Back` 等），`UIPrefabHost.Find(option,…)` 找到的那个
   不一定是要看的那个，已改成整屏按名字扫。

**但**：即使矩形坐标已经对齐到 10px，容器截图上看图标仍在离顶 55~90px 处。
**容器截图流水线不可靠**（多次不同 run 得到同一张图、sha256 相同），不能作为验收依据。
需要在掌机上用 `conf/pad_debug.on` 打开 `[StoryUiPos]` 日志确认真实矩形。

### C. 剧情节点图吸附（代码已改，**用户未复测确认**）

- 现象：d-pad 只能吸到节点连线上的心形，吸不到视频缩略图节点。
- 根因（有 `[PadSnapDiag]` 实测）：`Consider()` 里"全屏点击区不参与吸附"的判断拿
  `rect.size`（canvas 单位）的面积去比 `Screen.width*height`（像素），单位不一致；
  缩略图节点 400×300 被当成遮罩过滤，心形 130×130 侥幸通过。另外节点挂在
  `!canvas.isActiveAndEnabled` 的嵌套 Canvas 上，也被挡掉。
- 已改：节点候选跳过尺寸过滤 + 不再要求 canvas 组件激活；`[PadSnapDiag]` 移到节点循环之后、
  与 `[PadSnap]` 分开限流（此前诊断日志本身是错的，一直在误导排查）。
- 容器实测通过：`[PadSnap] dir=(1,0) → (320,240) target=Node_10100`。

### D. 大厅左下角入口按钮吸附不准（代码已改，**用户未复测确认**）

- 根因：四个入口按钮根矩形都是 200×200 且互相重叠（`Button_Album(56,64)`、
  `Ranking(122,61)`、`Achievement(191,61)`、`Special(259,61)`，间距仅 66px），
  吸"根矩形中心"必然落到邻居。
- 已改：吸附优先用 `NormalizeEntryHitArea()` 建的 `HitArea` 子节点中心。
  容器实测 `[PadSnap] dir=(-1,0) → (32,41) target=Button_Album`（落在图标上）。

---

## 3. 本次会话已经改好、不要再回退的部分

| 改动 | 提交 | 说明 |
|---|---|---|
| 手柄吸附落点锁定 | `88719e1`（游戏侧） | 吸附后锁到松手，不再被持续按住带偏；容器验证光标稳定 |
| 剧情节点/入口按钮吸附 | 同上 | 见 §2 C/D |
| 视频包 `LoadFromFileAsync` | `fc4cb51` | 避免 UnityWebRequest 的 LZ4 主线程解压；INTRO 464ms→LOBBY 99ms（容器） |
| BGM 异步加载 | `e329b7e` | `Resources.LoadAsync`，大厅 `videoStart` 5792ms→8ms（容器） |
| INTRO 跳过 splash | `ab42728` | `UIIntroView.Show()` 直接 `SetPhase(Video_Intro)`，用户要求 |
| 剧情视频铺满 4:3 | `983f825`/`f8e6e7a` | `StoryVideoFit`，默认 cover，`story_letterbox.on` 可回退 |
| 水印排查 | `64a2659` | 结论：Unity 试用版引擎水印，换 Personal 许可后消失（已解决） |

---

## 4. 建议的下一步（接手会话请从这里开始）

### A. 大厅 4 秒定格——先精确定位，再动手

现在的 `[Hitch] phase=` 只是"最后一次设置的标签"，容易误判。建议：

1. 在设备上用逐帧耗时 + 明确的调用点打点，而不是打标签：
   - `VideoPlayer.clip = clip` 前后
   - `VideoPlayer.Prepare()` 前后
   - 首帧 `frameReady`（`VideoPlayer.frameReady` 或 `frame` 变化）
   - `LobbyView.Show()` 内部每一段
   每处用 `Stopwatch` 输出毫秒，且**不要用共享的 Phase 标签**。
2. 重点验证两个猜想：
   - **猜想 1**：那 4 秒在 `player.clip = clip`（解码会话建立，同步）。
   - **猜想 2**：那 4 秒在 `Prepare()` 完成后的**首帧解码/上传**（与 `prepare=523ms` 不矛盾，
     因为 Prepare 返回 ≠ 首帧就绪）。
3. 若确认是"首次绑定 clip 的同步开销"，可选方案（按风险排序）：
   - **(b) 加载遮罩**：INTRO 结束 → 海报 + "加载中" → 绑定/Prepare → 再显示大厅。
     观感上把 4 秒变成"加载"，不会出现"UI 冻住"。
   - **单播放器架构**：让 INTRO / 大厅 / 剧情**共用同一个 VideoPlayer 实例**（现在是
     `VideoPlaybackManager` 两个通道 + 大厅自己一个，共 3 个）。共用时只切换 clip，
     理论上没有"新建会话"成本。注意：本次把大厅接进 `VideoPlaybackManager` 后画面纯黑，
     需要先解决"共享池通道的 RT 绑到大厅 RawImage 不出画"的问题（可能和
     `Bind()`/`target.texture`/canvas 层级/RT 尺寸有关）。
   - **放弃大厅视频**：直接显示静态背景图（原版海报），彻底没有这个问题——如果用户能接受。

### B. 剧情 UI 贴边——建议改 prefab，不要再运行时挪

运行时挪位置要跟 `FiveHeartsTween` 入场动画、同名节点、子节点偏移三重搏斗，本次已证明
收益极低。建议：

1. 直接改 prefab `UIStoryOption`：把 `Root`/`Back`/`Home`/`Interface` 的锚点按 **1920×1440**
   重排（原来按 1920×1080 设计），或者关掉这些节点的入场 Tween。
2. 代码里已经留好 `CoFitStoryUi()`（`UIStoryScreen.cs`），改完 prefab 后可以直接删掉。
3. 验证：`conf/pad_debug.on` 打开后 `[StoryUiPos]` 会打印 Back/Home/Pause 的屏幕矩形，
   要求 `tr.y ≈ Screen.height - 10`、底栏 `bl.y ≈ 10`。**别用容器截图验收**。

### C. 容器测试的已知陷阱（会浪费大量时间）

- **截图不可靠**：同一条流程多次得到完全相同的 PNG（sha256 一致），看起来像"改动没生效"。
  真要视觉验收，改用 Unity 侧坐标日志，或在掌机上人工看。
- **qemu 只有 5~17fps**：一切"帧数"相关的等待（协程 30 帧、0.35s 淡入）在容器里都要 4~6 秒，
  测时长帧会失真；`[Hitch]` 的绝对值只能看数量级，倍数约 3~4 倍。
- 容器里视频走软件解码，播放期间本来就有 5~6 秒级长帧，别和大厅切换的长帧混淆。
- 容器里 `VideoPlaybackManager.Preload` 会被 INTRO 占用的解码器挡住（8s 超时 `prepared=False`）。
- 掌机 IP 会变；`dropbeak exec` 里避免管道/`$`/引号，复杂命令写成脚本 push 上去跑。

---

## 5. 提交清单（游戏侧 `E:\…\FiveHeartsProject`）

```
ab42728  INTRO 跳过 splash，进界面直接开播
e329b7e  BGM 异步加载 + 大厅视频延后起播 + [LobbyLoad] 探针
88719e1  吸附锁定 / 剧情节点与入口按钮吸附修正
963bd42  大厅改走 VideoPlaybackManager（已回退，见 fc4cb51）
fc4cb51  回退大厅自建播放器 + 视频包 LoadFromFileAsync
26b8a75  INTRO 结束后先 Prepare 大厅视频再显示大厅
a0e0166  剧情 UI 顶栏（含 Image 子节点）按屏幕像素对齐
```

若要把大厅相关改动整体回到"能正常看到视频"的版本：

```
git checkout fc4cb51 -- Assets/FiveHearts/Scripts/UI/UILobbyView.cs Assets/FiveHearts/Scripts/UI/GameBootstrap.cs
```

（`fc4cb51` 之前的那版就是用户确认"视频可见、只是卡 4 秒"的状态。）

---

## 6. 其他已知但本次未处理的问题

- 章节选择界面 `UIChapterSelect` 首次 `SetActive` 激活耗时 **630~1986ms**（`[PrefabLoad] activate=`），
  也是一个可优化点（列表构建可考虑分帧）。
- 大厅首帧 `unity=158~184MB`；两路视频通道同时存在时会涨到 184MB，1GB 机器余量约 400MB。
- 相册回放（`AlbumPlay`）在容器里没走通（点卡片无响应），`StoryVideoFit` 的相册路径未验证。
- 真机 `[Perf]` 稳态约 45~56fps；容器稳态 5~17fps。

---

## 7. 会话结束时的代码基线（重要）

2026-11-09 会话结束时，已把本轮**未生效的实验性改动全部回退**，代码基线为：

- 游戏侧提交 `9c9e48d`（在 `a0e0166` 之上）：
  - `UILobbyView.cs` / `GameBootstrap.cs` 恢复到 `fc4cb51` —— 即"大厅自建播放器 + 视频包
    LoadFromFileAsync + 起播延迟 0.35s"，也就是用户确认过"**视频可见、只是卡 4 秒**"的状态；
  - `UIStoryScreen.cs` 里运行时对齐（`CoFitStoryUi`）的调用已注释掉，剧情 UI 回到 prefab 原始布局。
- 因此新会话接手时：
  - 大厅那 4 秒定格**仍在**，但不会再出现黑屏/更差的表现；
  - 剧情 UI 顶栏仍偏内，需要从 prefab 侧改（见 §4 B）；
  - `LoadFromFileAsync`、BGM 异步、吸附修正、INTRO 去 splash、剧情铺满这些**保留**。
- 若要回到更早的稳定点：`git checkout 317e360 -- Assets/FiveHearts/Scripts`（仍是自建播放器版本）。
- stage 目录已同步到该基线（`sync_apk.py`），掌机未推送（会话结束时掌机已关机）。