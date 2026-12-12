## v1.2

- **小窗／分屏主应用锁**：`query_window_state()` 单次解析 Display 0 的 `mFocusedApp`（含 task ID）、可见 Task 与首条 ActivityRecord；小窗（`freeform` / `pinned`）取焦自动锁定底层全屏主应用刷新率，双分屏锁定较高目标档位，彻底根治小窗与主应用异刷新率花屏
- **禁止在 `LP1/LP2` 内强插 `31117=60`**：AOD Stage 2 不再向已进入 `LP1` 的面板强插 `SF 31117=60`，维持 Stage 1 原生 `120Hz (1286M, 31117=120)` 零指令深睡
- **暗屏 `NOLP` `~117ms` 零等候极速预爬升**：合并单 Shell 推帧指令（`sf_call_31117_kick()` + `sf_kick_frame()`，由 `~55ms` 压至 `~25ms`）；`MI_DISP_EVENT_POWER == 0` 抵达瞬间在暗屏指纹验证视窗内完成 `120 → 132 → 144Hz`，抢在桌面渲染与背光爬亮前切回目标高频段，大幅压制深睡解锁滚动条纹

## v1.1

- **两阶段全屏 AOD / Doze 护栏 + 3.0s 延后降频**：Pre-Doze 全屏 AOD 延后 `3.0s` 再阶梯降至原生 `120Hz (1286M)`（中途解锁立即中止，1–3 秒短时锁屏全程停在 `144Hz` 零降频）；真实 `Doze / LP1 / Off` 在同 `1286M` 下平滑切至 `60Hz` 并进入 `poll(-1)` 零唤醒深睡
- **内核唤醒事件订阅**：补齐 `MI_DISP_EVENT_BRIGHTNESS_CLONE (5)` 与 `MI_DISP_EVENT_FULLSCREEN_AOD (15)`（Pre-Doze 加设 `200ms` 兜底，亮屏桌面零额外开销），解决 Pre-Doze 指纹解锁低刷卡顿
- **深睡 `LP1/LP2` 解锁极速抢跑升频（`~150–180ms`）**：移除冗余唤醒等待、改由 `dynamic_fps` 零子进程定位档位、跳过冗余 `120→120` 阶梯并采用 `45/65ms` 紧凑沉降，抢在背光爬亮前锁回目标高刷
- **精简降频路径**：移除无效 `120→132→120` 折返，维持干净的 `144→132→120` 安全阶梯降频
- 解决了息屏状态下的花屏问题，但仍有偶发的花屏现象，不影响日用
- ps. 如果有人有解决方法请求指导 qwq

## v1.0

- HyperOS 4 `{normal}` 档位精确过滤（双分辨率 12 档：60 / 90 / 120 / 132 / 144 / 165Hz）
- `SF 1035 + SF 31117` 组合控频，支持 `compat` / `disable` / `hb` / `keep` 四种 LTPO 策略热切换
- CSOT M9 闭环硬件安全阶梯升降频与全屏 AOD/Doze 原生 60Hz 护栏
- 零轮询原生 C 内核事件引擎，支持单应用规则与 Synaptics TCM2 240/300Hz 触控联动
- 与 `haotian_display_oc` 无缝共存，支持 KernelSU 在线更新检查
