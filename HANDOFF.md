# HANDOFF — 主页新闻卡两页「新闻 / 东财 7x24」（2027-01-01）

> 阿皮要求主页新闻卡「改为和 oneapp 一样」(oneapp 同日已上线同款, 见其仓库 `.memory/HANDOFF.md` 顶条)。
> 代码已刷机 (`app-flash` /dev/cu.usbmodem11301), **串口实锤抓取成功; 屏上观感待阿皮复测**。

- **改动**：`app/apps/app_home/app_home.{h,cpp}` + 新增 `app/apps/utils/news/news_em.h`（分支 `web-platform`）。
  - 页 0 = 原 RSS 轮播，**行为与文字一字未动**（默认页）；页 1 = 东方财富 7x24 快讯（`news_em::items()` 设备直连
    `np-weblist.eastmoney.com/comm/web/getFastNewsList` pageSize=50，解析成与 RSS 同形条目，进程内 90s TTL 缓存，失败留旧缓存 30s 后再试）。
  - 卡上左右拨动切页 —— **PRESSED 记起点 / RELEASED 算位移**（|dx|≥60 且 ≥2|dy| 才切，斜拨/竖滚不误切）。
    **首版用 `LV_EVENT_GESTURE` 实锤无效（阿皮报「左右拨动无效」）**，根因在 `lv_indev.c`：`indev_gesture()` 开头 `if(scroll_obj) return;`——卡在竖滚容器里，手指稍带竖向分量（>scroll_limit 10px）容器就 claim 按压，GESTURE 永远不发；且 `gesture_sum` 在速度低于 `gesture_min_velocity` 时清零，慢拨也累积不到 50px 阈值。`LV_EVENT_RELEASED` 在滚动 claim 后仍发给 act_obj，故位移判定稳（app_news 的「第二轨」同款）。SHORT_CLICKED 只在未被 claim 时发且晚于 RELEASED → `_news_swiped` 吞掉收尾 click；长按已开弹窗（`_modal`）时不切。
    右上角两枚 8px 圆点 = 页码（`LV_OBJ_FLAG_IGNORE_LAYOUT` 不被 flex 排，不可点击，当前页 `theme accent`）。
  - 短按推进当前页下一条（闪环照旧）；长按详情弹窗显示当前页条目（东财条目 meta 行用单条发稿时间 `ts`，`CarItem` 加了第 4 字段，RSS 条目留空回落整源 fetched）；10s 轮换按页各走各下标；东财数据到达由 `_em_dirty` 触发立即上屏；拉取随 60s 仪表轮询（`_fetchEm`，在途去重），首切到页 1 且无数据时立即拉。
  - 页 1 文案：「【东财】标题」（`news_em::CAT`，详情弹窗标题同；2027-01-01 23:40 阿皮要求由「东方财富 7x24」改短，只动常量 + 占位两串，其余出现处均为代码注释）；无数据占位「【东财】快讯加载中…」/ 首次失败后「【东财】快讯暂不可用」。
- **关键坑**：东财 WAF 见**外站 Referer 直接回 567 挑战页**（无 CORS 头；oneapp 侧六组对照实锤）。设备端 `esp_http_client` 默认不发 Referer，只给 UA 即可（与 `ipo_direct.h` 带同站 Referer 的做法等价安全）。
- **验证**：`idf.py build`（IDF 5.5.2 / esp32p4）通过，改动文件零警告（首编两处错已修：`lv_obj_clear_flag` 只收单个 flag；`const char[] + const char*` 不能相加；`lv_indev_get_point` 本版返回 void）。
  三次 `app-flash`（23:17 首版 / 23:31 手势修复版 / 23:40 标签改「东财」版）写 ~6.14MB 校验通过、硬复位；串口（`/tmp/radio-watch.log`）：`[app-home] on open` → `[newsem] fetched 50 items`，无 panic/abort，SystemInfo free sram 首版 ~75–77K 稳定（刷前旧固件 16.7h 运行后 63.1K）；标签版启动 17s 瞬时 67.6K 后 26/36/46s 回到 73.1/73.3/73.5K（仅改短字符串常量，无内存逻辑变化）。
- **待办/注意点**：①屏上复测：左右拨动切页、圆点变色、页 1 轮播/短按/长按详情、切回页 0；刷机后若白屏按 EN（下文既有坑）。②`app_news` 新闻 App 的源页签未加东财（本次只改主页卡，与 oneapp 范围一致）。③构建命令：`IDF_PATH=~/esp-idf-v5.5.2 IDF_PYTHON_ENV_PATH=~/.espressif/python_env/idf5.5_py3.14_env ESP_IDF_VERSION=v5.5.2` + `source export.sh`，工程 `platforms/tab5`。④刷前 `kill` 了串口 logger（pid 2215）和另一会话的读口进程（33786），刷后已重启 `python3 /tmp/tab5_serial_log.py`。

---

# HANDOFF — LoRa Chat 全链路日（2026-11-08）

> 本日从「LoRa Chat 卡等待」一路打到三向互通 + 语音输入。**全部结论与坑已同步进长期记忆**
> （`m5tab5-lora-chat` / `m5tab5-cardputerzero-lora` / `m5tab5-flash-workflow` / `m5tab5-porta-units` / 项目内
> `memory/m5tab5-cockpit-project.md`），本文是**断点续作指南**：现在到哪儿了、下一步按什么顺序做什么、
> 现场有什么坑。

---

## ✅ 已达成（全部已刷机已推送）

| # | 事项 | commit | 设备状态 |
|---|---|---|---|
| 1 | **PORT A 共存终态**：C6L 侧 TX 开漏（必需）+ Tab5 保持推挽 | `f796a3b` | NFC+LoRa 同 Hub 不拔插，RFID ✓ |
| 2 | **C6L 固件对齐 CardputerZero**：868/SF12/BW125/sync0x34 + TX 超时 3s→20s | （UnitC6L-LoRa 仓库，非 git） | C6L 经 USB@12401 刷入 |
| 3 | **C6L BW 编码表修正**：125k 被错映射 0x02(=31.25k)→0x04，全表按 datasheet 重写 | 同上 | **本日最大坑**：SF7/BW500 时代 0x06 碰巧正确掩盖一切 |
| 4 | **CardputerZero 官方应用 PI4IO bug 补丁**：极性写偶数地址 0x02 被 NACK→放弃 radio 初始化→聋哑；0x2f7f0 `tbz`→NOP | （直接改 Zero 上的二进制） | 备份 `.bak` 同目录；**deb 升级会覆盖需重打** |
| 5 | **三向互通达成**：Tab5↔C6L↔CardputerZero | — | C6L 控制台 `LoRa→UART: "...CardputerZhello" RSSI=-10` 实锤 |
| 6 | **LoRa Chat 语音输入**：输入行新增「语音」按钮（大麦克风模式，识别中文填入输入框） | `4697dc4` | 已刷机，**未验收** |

- Tab5 当前固件 = `5ab4876`（voice 输入 + 白屏加固 + 白屏定性注记），ELF SHA `29a5b516d` 之后的新 build（含 hal 注记回撤）。
- C6L 当前 = sync0x34 + BW 表修正 + TX 超时 20s（OLED 应显示 `C6L 868M SF12 BW125`）。
- **C6L↔ADV Cardputer (SF7/BW500) 现在不互通**——回连 = C6L 改 `LORA_BW_KHZ 500`/`LORA_SF 7` 两常量重刷。

## ⏳ 断点：下一步（按序）

1. **语音+中文端到端验收**（白屏打断，未做）：
   - Tab5 → 工具页 → LoRa Chat → 点「语音」→ 说中文 → 停顿 2s 自动识别 → 文字落输入框 → 发送
   - 看 Tab5 聊天页中文气泡 ✓？
   - **看 CardputerZero 屏幕显示什么**（中文/乱码/方块）——Zero 官方应用字体编死在二进制里，若乱码则 Zero 端要单独处理（找 M5 源码加 CJK 字体重建，或接受 Tab5 单端中文）
   - **中文 UART 悬案**：上一轮中文消息在 C6L 端收到乱码（`\xd6k\xd3k` 两字节周期，非合法 UTF-8/GB2312）——当时 BW 表是错的，需重测；若 ASCII 干净而中文必乱 → 查 Tab5 发送编码/UART 信号
2. **白屏**（间歇性，未结）：刷机后（下载模式 30s + USB 域硬复位）偶发面板无视频=白屏（背光亮、固件正常跑、日志全对）。**恢复=按一下实体复位键（EN），今日 3/3**。已试无效：LCD_RST 双脉冲（BSP 保留）、USB 复位检测+esp_restart 软自愈（数字域清不到 DSI PHY 模拟域，已撤）。**复发先拔 Hub 隔离**（本日一次拔 Hub 实验：USB 复位仍白、EN 键恢复——外设排除）。根治方向=DSI PHY 域级复位（无公开 API，要碰 PCR 寄存器）。
3. （可选）**向 M5 反馈**：Cap-LoRa-1262 v1.0.1 的 PI4IO 寄存器映射 bug（TCA9535 图对 PI4IO 图芯片）。

## ⚠️ 现场坑（断点续作必读）

- **刷机后白屏 → 按一下复位键**（今日 3/3），别浪费轮次排查固件。
- **C6L 刷机**：USB 插 Mac 枚举在 **12401**（占 Passport 位；先 `esptool --chip esp32c6 chip_id` 验芯片 + `pkill -f usbmodem12401`（我的控制台 reader 占口挡刷机））。C6L 的 ESP_LOG 走 USB 不走 Grove；**排障利器=USB 插 Mac 读控制台**（reader 脚本模式见下）。
- **C6L UART 全断 → 先 USB 插拔重启 C6L 再深挖**（曾 wedge 一次即愈）。
- **Zero（192.168.1.115，SSH pi，密码用户提供不入档）**：sshd 限连发（Permission denied 就 sleep 几秒）；应用日志不吐 radio 层——**排障用内核 SPI 追踪**（`/sys/kernel/tracing events/spi/spi_transfer_start`，解码原始命令字节=射频参数终极真相，方法全记在 `m5tab5-cardputerzero-lora`）。
- **Tab5 串口日志**：`/tmp/radio-watch.log`（logger 已在跑）；**静默≠死机**（管道假死+积压补发假时间线）；刷机前 `pkill -f tab5_serial_log.py` + `lsof -t /dev/cu.usbmodem1301 | xargs kill`。
- **Tab5 早前遗留**：白屏案定性注记在 `platforms/tab5/main/hal/hal_esp32.cpp`（RESET REASON 附近）。
- 长期记忆索引：`MEMORY.md`（自动记忆）/ 项目 `memory/MEMORY.md`。

## 工具/文件速查

| 什么 | 哪里 |
|---|---|
| C6L 固件源（非 git） | `~/Projects/UnitC6L-LoRa`（main.c=参数/协议，sx1262.c=驱动） |
| C6L 控制台 reader | `nohup python3 -c "import serial,sys; s=serial.Serial('/dev/cu.usbmodem12401',115200,timeout=2); ..."` → `/tmp/c6l-console.log`（**占口，刷机前 pkill -f usbmodem12401**） |
| Zero 补丁二进制 | `/usr/share/Cap-LoRa-1262/bin/Cap-LoRa-1262`（备份 `.bak`；补丁=vaddr 0x2f7f0 `a0 05 00 36`→`1f 20 03 d5`） |
| Zero 昵称 | `~/.config/Cap-LoRa-1262/nickname`（**UI 编辑优先于文件**；当前=用户 UI 里自设） |
| Tab5 串口 logger | `platforms/tab5/tools/tab5_serial_log.py` → `/tmp/radio-watch.log` |
| ESP-IDF | v5.5.2 + `IDF_PYTHON_ENV_PATH=~/.espressif/python_env/idf5.5_py3.14_env` + `ESP_IDF_VERSION=v5.5.2`；Tab5 工程 `platforms/tab5`，app 层只 app-flash |
