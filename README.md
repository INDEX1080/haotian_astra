# 极速高刷 Astra Pro · 小米 15 Pro (`haotian`) 适配版

![Version](https://img.shields.io/badge/version-v1.3-blue)
![Device](https://img.shields.io/badge/device-Xiaomi%2015%20Pro%20(haotian)-orange)
![Root](https://img.shields.io/badge/root-KernelSU%20%7C%20Magisk%20%7C%20APatch-green)
![License](https://img.shields.io/badge/license-GPLv3-lightgrey)

专为 **小米 15 Pro (`haotian` / HyperOS 4)** 打造的伴生式超频切频引擎与 KernelSU WebUI（纯 Astra 接管模式）。  
需搭配已刷入的超频内核模块（推荐 [haotian_display](https://github.com/INDEX1080/haotian_display)）或超频 DTBO 使用。

- **模块 ID**：`haotian_astra`
- **当前 Release**：`v1.3`（`versionCode: 130`，支持 KernelSU `updateJson` 在线更新）
- **适配署名**：`GitHub:MoChara`
- **上游参考**：`Astra_MaxRefresh_Pro 6.1`（GNU GPLv3，详见 [LICENSE](LICENSE)）

> [!NOTE]
> **维护状态提示**：如无底层修改或可解决的 Bug 出现，本仓库将不再进行更新，待作者能力上升后再继续修复现存顽固 Bug。

---

## 核心特性

相对原版 Astra 6.1（OPLUS 专属），针对 HyperOS 4 与小米 15 Pro 做了 6 项深度重构：

### 1. HyperOS 4 `{normal}` 档位精确过滤
- 小米 15 Pro 的 `dumpsys SurfaceFlinger` 单分辨率暴露大量 LTPO 子模式（`60@10idle` / `60@1idle` / `120@30auto` 等），原版扫描会重复抓取。
- [common.sh](module/common.sh) 严格匹配 `{normal}` 并按 `id` 去重，每次开机实时扫描 SurfaceFlinger 模式表，动态适配当前已安装的超频 KO / DTBO（如双分辨率 **`60 / 90 / 120(基准) / 144 / 165 / 185Hz`**）。

### 2. HyperOS 4 `SF 1035 + SF 31117` 组合控频
- 移除失效的 OPLUS `persist.oplus.display.*`，改用 HyperOS 原生 `SurfaceFlinger 31117` 锁定超频档（防止 110ms 静态 LTPO 掉回 60Hz，同时保留高通 DPU Idle PC 省电），配合 `SF 1035` 精确切换档位与分辨率。
- **永不拉高系统刷新率上限超过 120Hz**：将 `system` 与 `secure` 刷新率上限同步限制在 `<=120Hz`，根治解锁 `31117(0)` 时 `mUnsetFps` 异常反跳。
- 支持 **4 种 LTPO 策略**，可在 WebUI「设置」页热切换（无需重刷）：

| 策略 | 名称 | 行为说明 |
| :--- | :--- | :--- |
| `compat` | **分档（默认推荐）** | `<=120Hz` 保留 HyperOS 原生 LTPO 并限制系统上限；`>120Hz` 启用 `31117` 锁定 |
| `disable` | **全锁** | 所有选定档位均启用 `31117` 锁定，彻底关闭 LTPO 动态降频 |
| `hb` | **仅高频** | 仅对高频超频档启用 `31117` 锁定，低档保留原生 LTPO |
| `keep` | **保留** | 安全降频后释放 `31117/1035` 并恢复系统原始设置 |

### 3. 硬件安全阶梯切频、小窗锁与两阶段 AOD 护栏
实现于原生 C 守护进程 [haotian_astra_d.c](daemon/haotian_astra_d.c)：
- **动态阶梯升降频**：按当前可用档位动态步进（`120 ↔ 144 ↔ 165 ↔ 185Hz`），通过闭环 `hw_vsync_info` 实测校验与主动推帧（`SF 1004+1005`）静默沉降，跨分辨率切换强制先落回 `120Hz` 再爬升。
- **高切低退场防抖（`3.5s`）**：切入高刷应用与 WebUI 手动切档 **0 延迟即时生效**；从高刷应用退回低刷／桌面需连续稳定 `3.5s` 才降档，避免横竖屏旋转或下拉通知栏触发乒乓抖动。
- **小窗 / 分屏主应用锁**：单次解析 Display 0 窗口状态——小窗（`freeform` / `pinned`）取焦自动锁定底层全屏主应用刷新率，双分屏锁定较高目标档位，根治小窗与主应用异刷新率异常。
- **两阶段全屏 AOD / Doze 护栏**：
  - **阶段 1（Pre-Doze 全屏 AOD）**：监听背光下降事件即时查验 `mAwake=false`，延迟 **`3.0s`** 再落回安全 `60Hz`（1–3 秒短时熄屏解锁零降频，长时锁屏确保在 `LP1` 前完成安全落点，消除 HyperOS 在 `LP1` 内强插切频）。
  - **阶段 2（真实 `Doze / LP1 / Off`）**：维持阶段 1 落点 **0 指令**进入 `poll(-1)` 零唤醒深睡（`0.00% CPU`）；解锁 `DSI_CMD_SET_NOLP` 瞬间在暗屏视窗内 `~80–120ms` 极速抢跑爬回目标高刷，`+350ms` 复核 `mAwake`（锁屏通知／失败指纹轻唤 `800ms` 快速回落）。

### 4. 零轮询内核事件引擎
- 直接监听 `/dev/mi_display/disp_feature`（`POWER` / `FPS` / `BRIGHTNESS_CLONE` / `FULLSCREEN_AOD`）与配置目录 `inotify`。
- 息屏或未配置单应用规则时 `poll(timeout = -1)` 无限休眠（**0.00% CPU、0 唤醒/秒**）；WebUI 切档 `<5ms` 即时响应；亮屏且存在单应用规则时按 `CLOCK_MONOTONIC` 精确间隔检测前台应用，免疫 LTPO 频繁切帧导致的计时器饿死。

### 5. Synaptics TCM2 触控采样率直控联动
通过 `/dev/xiaomi-touch` 原生 ioctl（`mode=1011`）直控触控报点率，WebUI 即时切换：

| 模式 | 行为说明 |
| :--- | :--- |
| `auto`（默认） | `<=144Hz → 240Hz`，`>=165Hz → 300Hz`（含 `185Hz`） |
| `240` / `300` | 全局锁定 240Hz 或 300Hz |
| `stock` | 跟随系统默认策略 |

### 6. 小米显示调试 & `haotian_display_oc` 底层调校联动
- **小米显示调试（即时生效）**：WebUI「设置」页与 `astra.sh debug-get/set` 支持一键开关刷新率悬浮窗（`SF 1034`）、开机自启悬浮窗与硬件 VSync 同步（`hwui.disable_vsync`）。
- **底层超频调校联动（重启生效）**：与 [haotian_display](https://github.com/INDEX1080/haotian_display) 共存时自动平滑接管 `haotian_ltpo_tierd` 控制权，并在 WebUI「设置」页直接联动 `oc_ctl.sh tuning-get/set` 可视化管理 5 项底层开关（`HyperOS tp-idle 压制`、`Porch 消隐缩放`、`传输时间窗口缩放`、`重算最小 DSI 时钟`、`原厂 D-PHY 时序缩放`）。

---

## 快速安装

1. 确保设备已刷入超频内核模块（推荐 [haotian_display](https://github.com/INDEX1080/haotian_display/releases)）或超频 DTBO。
2. 前往 [Releases](https://github.com/INDEX1080/haotian_astra/releases) 下载最新模块压缩包。
3. 在 **KernelSU / Magisk / APatch** 管理器中刷入（刷入时可通过音量键选择默认 LTPO 模式），重启生效。
4. 在 KernelSU 管理器中打开模块 **WebUI**，即可使用 4 页可视化控制台（首页 / 档位 / 应用 / 设置）。

---

## 常用 CLI 命令

```bash
# 查看当前扫描到的 {normal} 档位
su -c 'sh /data/adb/modules/haotian_astra/astra.sh scan'

# 查看后台引擎状态与上下文切换（验证零轮询）
su -c 'sh /data/adb/modules/haotian_astra/astra.sh status'

# 读取 / 设置小米显示调试开关（如刷新率悬浮窗、hwui VSync）
su -c 'sh /data/adb/modules/haotian_astra/astra.sh debug-get'
```

---

## 从源码构建

在 ARM64 Android 环境（如 Termux，需安装 `clang` 与 `python3`）执行：

```bash
bash ./build.sh
# 构建产物输出至 dist/
```

---

## 目录结构

```text
haotian_astra/
├── README.md
├── CHANGELOG.md
├── LICENSE                       # GNU GPLv3
├── update.json                   # KernelSU 在线更新清单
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
│   ├── astra.sh                  # CLI 工具 (scan / apps / debug / reload / reset / status)
│   └── uninstall.sh              # 安全阶梯降频 -> 释放 31117/1035 -> 恢复 orig.conf
└── webroot/                      # 4 页 KernelSU WebUI（首页 / 档位 / 应用 / 设置）
```

---

## 致谢与协议

- 上游项目：`Astra_MaxRefresh_Pro 6.1`
- 开源协议：本项目遵循 [GNU General Public License v3.0](LICENSE)。
