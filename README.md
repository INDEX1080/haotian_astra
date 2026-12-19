# 极速高刷 Astra Pro · 小米 15 Pro (`haotian`) 适配版

![Version](https://img.shields.io/badge/version-v1.3-blue)
![Device](https://img.shields.io/badge/device-Xiaomi%2015%20Pro%20(haotian)-orange)
![Root](https://img.shields.io/badge/root-KernelSU%20%7C%20Magisk%20%7C%20APatch-green)
![License](https://img.shields.io/badge/license-GPLv3-lightgrey)

专为 **小米 15 Pro (`haotian` / HyperOS 4)** 打造的独立伴生式超频切频引擎与 KernelSU WebUI（纯 Astra 接管模式）。  
需配合已刷入的超频内核模块（推荐搭配 [haotian_display](https://github.com/INDEX1080/haotian_display)）或超频 DTBO 使用。

- **模块 ID**: `haotian_astra`
- **当前版本**: `v1.3` (`versionCode: 130`)
- **适配署名**: `GitHub:MoChara`
- **上游参考**: `Astra_MaxRefresh_Pro 6.1`（GNU GPLv3，详见 [LICENSE](LICENSE)）

> [!NOTE]
> **维护状态提示**：如无底层修改或可解决的 Bug 出现，本仓库将不再进行更新，待作者能力上升后再继续修复现存顽固 Bug。

---

## 核心特性（相对原版 Astra 6.1 的 6 项深度适配）

### 1. HyperOS 4 `{normal}` 档位精确过滤
- 小米 15 Pro 的 `dumpsys SurfaceFlinger` 每个分辨率暴露 11 个模式（含 `60@10idle` / `60@1idle` / `60@127test` / `120@30auto` 等 LTPO 子模式），原版扫描会重复抓取。
- [common.sh](module/common.sh) 严格匹配 `^\s*\{id=..., hwcId=.*\{normal\}` 并按 `id` 去重，每次开机实时重新扫描当前 SurfaceFlinger 模式（避免超频 KO 未加载或恢复启动时残留旧档位 ID），干净提取双分辨率全部 `{normal}` 档位：
  - `1440×3200` 与 `1080×2400` 各提供 **`60 / 90 / 120(基准) / 144 / 165 / 185Hz`**（动态适配已安装的超频 KO/DTBO 模式表）。

### 2. HyperOS 4 `SF 1035 + SF 31117` 组合控频
- 移除原版仅对 OPLUS 生效的 `persist.oplus.display.*`，改用 HyperOS 原生 `SurfaceFlinger 31117` 锁定超频档（防止 110ms 静态 LTPO 掉回 60Hz，同时保留高通 DPU Idle PC 省电），配合 `SurfaceFlinger 1035` 精确切换档位与分辨率。
- **永不拉高系统刷新率上限超过 120Hz**：将 `system/{peak_refresh_rate,user_refresh_rate}` 与 `secure/{miui_refresh_rate,user_refresh_rate}` 同步限制在 `<=120Hz`，根治解锁 `31117(0)` 时 `MiSurfaceFlingerImpl::mUnsetFps` 反跳回 144/165Hz 的问题。
- 支持 **4 种 LTPO 策略**，可在 WebUI「设置」页热切换（无需重刷）：

| 策略 | 名称 | 行为说明 |
| :--- | :--- | :--- |
| `compat` | **分档（默认推荐）** | `<=120Hz` 保留 HyperOS 原生 LTPO 并限制 `peak_refresh_rate` 上限；`>120Hz` 启用 `31117` 锁定 |
| `disable` | **全锁** | 所有选定档位全部启用 `31117` 锁定，彻底禁止 LTPO 动态降频 |
| `hb` | **仅高频** | `<=132Hz` 保留原生 LTPO，`144/165Hz`（`>1.5Gbps` 高频段）启用 `31117` 锁定 |
| `keep` | **保留** | 安全降频后释放 `31117/1035` 并恢复 `orig.conf` 系统刷新率设置 |

### 3. CSOT M9 闭环硬件安全阶梯升降频 & 两阶段 AOD/Doze 护栏
- 实现于 [haotian_astra_d.c](daemon/haotian_astra_d.c)，通过 **闭环 `hw_vsync_info` 实测校验 + 主动推帧 (`SF 1004+1005`) 静默沉降**，解决静态阅读界面下 `msm_drm` `dyn_bit_clk_pending` 延迟提交导致 PLL 未切换至 `1414.6M/1286M` 就跳进 `60@auto` 花屏的底层问题。
- **升频阶梯**：`120 (基准) → 144 → 165 → 185`（移除冗余 `132Hz` 过渡桥并动态校验档位存在性 `has_fps_tier()`；**暗屏 `NOLP` 极速预爬升**合并单 Shell 推帧指令 `sf_call_31117_kick`，唤醒爬升耗时压缩至 `~80–120ms`，抢在桌面渲染与背光爬亮前切回目标高刷）。
- **降频阶梯 & 高切低退场防抖**：切入高刷应用与 WebUI 手动切档维持 **0 延迟即时生效**；从高刷超频应用退回低刷应用／桌面（如 `185→165→144`）需连续稳定 **`3.5s`**（`OC_DOWNSHIFT_DEBOUNCE_MS`）并补齐 `120ms` 降档沉降，避开横竖屏旋转与通知栏手势乒乓抖动。
- **跨分辨率切换**：强制先安全降至 `120Hz` 再经 `1035` 切换分辨率，随后逐级爬升。
- **小窗 / 分屏主应用锁**：`query_window_state()` 单次解析 Display 0 的 `mFocusedApp`、可见 Task 与首条 ActivityRecord；小窗（`freeform` / `pinned`）取焦自动锁定底层全屏主应用刷新率，双分屏锁定较高目标档位，彻底根治小窗与主应用异刷新率花屏。
- **全屏 AOD / Doze 两阶段护栏 + 背光降亮即时锁屏侦测（不改写锁屏上限）**：
  - **阶段 1（Pre-Doze 全屏 AOD，`Power mode = On`）**：监听 `MI_DISP_EVENT_BRIGHTNESS_CLONE` 降亮即时查验 `mAwake=false`（节流 `400ms`，不开分应用规则亦生效），`t≈0.1s` 即启动 **`3.0s`** 倒计时（短时 1–3 秒熄屏解锁全程留在 `144Hz`），长时锁屏在 `LP1 (~6.2s)` 前 `>2.5s` 完成安全落点 **`60Hz (6d 01, 31117=60)`**，彻底消除 HyperOS 在 `LP1` 内强插 `120→60`。
  - **阶段 2（真实内核 `Doze / LP1 / Off`，`MI_DISP_EVENT_POWER > 0`）**：维持阶段 1 落点 **`0` 指令**进入 `poll(-1)` 零唤醒深睡（`0.00% CPU`）；深睡解锁 `DSI_CMD_SET_NOLP` 瞬间在暗屏视窗内 `~186ms` 抢跑爬回目标高刷（搭配 `haotian_display` `unified` 版全程 `1564.8M` 零换频 0 灰条），`+350ms` 无条件复核 `mAwake`（锁屏通知／失败指纹轻唤改用 `800ms` 快速回落 `60Hz`，彻底杜绝以 `144Hz` 撞进 `LP1`）。

### 4. 原生 C 零轮询内核事件引擎
- 监听 `/dev/mi_display/disp_feature`（`POWER(0)` + `FPS(4)` + `BRIGHTNESS_CLONE(5)` + `FULLSCREEN_AOD(15)`，Pre-Doze 期间加设 `200ms` 兜底，正常亮屏桌面忽略亮度事件、零额外开销）与 `/data/adb/haotian_astra` 目录 `inotify`。
- **息屏/AOD** 或 **未启用单应用规则**：`poll(timeout = -1)` 无限休眠，**0.00% CPU、0 次/秒唤醒**；WebUI 切档通过 `inotify` 在 `<5ms` 内即时生效。
- **亮屏且存在单应用规则**：基于 `CLOCK_MONOTONIC` 单调截止时间（`next_app_check_ms`）按设定间隔（1–10 秒，默认 2 秒）查询 `mFocusedApp=`，彻底免疫 `compat` 模式下 LTPO 频繁触发 `MI_DISP_EVENT_FPS` 导致的计时器饿死。

### 5. Synaptics TCM2 触控采样率直控联动
- 通过 `/dev/xiaomi-touch` 原生 ioctl（`mode=1011`）联动触控报点率，支持 WebUI「设置」页即时切换：

| 模式 | 行为说明 |
| :--- | :--- |
| `auto`（默认） | `<=144Hz → 240Hz`，`>=165Hz → 300Hz` |
| `240` / `300` | 全局锁定 240Hz 或 300Hz |
| `stock` | 跟随系统默认策略 |

### 6. 小米显示调试 & 与 `haotian_display_oc` 底层调校联动
- **小米显示调试（即时生效）**：WebUI「设置」页与 `astra.sh debug-get/set` 支持一键开关刷新率悬浮窗（`SF 1034`）、开机自启悬浮窗与硬件 VSync 同步（`hwui.disable_vsync`）。
- **底层超频调校联动（重启生效）**：与 [haotian_display](https://github.com/INDEX1080/haotian_display) 同时安装时，`haotian_astra_d` 启动后自动向 `haotian_ltpo_tierd` 发送 `SIGTERM` 平滑接管 `1035/31117` 与触控控制权；WebUI「设置」页直接联动 `oc_ctl.sh tuning-get/set` 可视化切换 `HyperOS tp-idle 压制`、`Porch 消隐缩放`、`传输时间窗口缩放`、`重算最小 DSI 时钟`、`原厂 D-PHY 时序缩放` 5 项底层开关并实时显示同步状态。

---

## 快速安装

1. 确保设备已刷入超频内核模块（如 [haotian_display](https://github.com/INDEX1080/haotian_display/releases)）或超频 DTBO。
2. 前往 [Releases](https://github.com/INDEX1080/haotian_astra/releases) 下载 `haotian_astra_v1.3.zip`。
3. 在 **KernelSU / Magisk / APatch** 管理器中刷入模块（刷入过程中支持通过音量键选择默认 LTPO 模式），重启生效。
4. 在 KernelSU 管理器中点击模块 WebUI 即可进入 4 页可视化控制台（首页 / 档位 / 应用 / 设置）。

---

## 常用 CLI 命令

```bash
# 查看当前扫描到的 {normal} 档位
su -c 'sh /data/adb/modules/haotian_astra/astra.sh scan'

# 查看后台引擎状态与上下文切换（验证零轮询）
su -c 'sh /data/adb/modules/haotian_astra/astra.sh status'
```

---

## 从源码构建

在 ARM64 Android 环境（如 Termux，需安装 `clang` 与 `python3`）执行：

```bash
bash ./build.sh
# 构建产物输出至 dist/haotian_astra_v1.3.zip
```

---

## 目录结构

```text
haotian_astra/
├── README.md
├── LICENSE                       # GNU GPLv3
├── build.sh                      # 编译 ARM64 haotian_astra_d 并打包模块 zip
├── daemon/
│   └── haotian_astra_d.c         # 零轮询原生 C 阶梯切频引擎
├── module/
│   ├── META-INF/com/google/android/
│   ├── module.prop
│   ├── customize.sh              # 刷入检测 + 音量键选择默认 LTPO 模式
│   ├── post-fs-data.sh
│   ├── service.sh
│   ├── common.sh                 # HyperOS {normal} 档位扫描与设置备份恢复
│   ├── astra.sh                  # CLI 工具 (scan / apps / reload / reset / status)
│   └── uninstall.sh              # 安全阶梯降频 -> 释放 31117/1035 -> 恢复 orig.conf
└── webroot/                      # 4 页 KernelSU WebUI（首页 / 档位 / 应用 / 设置）
```

---

## 致谢与协议

- 上游项目：`Astra_MaxRefresh_Pro 6.1`
- 开源协议：本项目遵循 [GNU General Public License v3.0](LICENSE)。
