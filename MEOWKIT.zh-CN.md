# Muse Gadget SDK × MeowKit-S3

[繁體中文](MEOWKIT.md) ｜ [English](MEOWKIT.en.md) ｜ **简体中文**

把 Meta 的 [Muse Gadget SDK](https://github.com/facebookincubator/muse-gadget-sdk)（完整 UI 版）移植到 [MeowKit-S3](https://docs.meowkit.cc/tech-specs)，与社区固件 FeralCat 双启动共存。这是非官方的个人移植，与 Meta、MeowKit 均无关。

> 状态：个人实验项目。表格中标“已实机验证”的功能在一台 MeowKit-S3（REV 5.0）上测试过；其余请自行验证。

## 功能一览

| 硬件 | 型号 | 状态 | 用途 |
|---|---|---|---|
| 屏幕 | ST7789 2.0" 320×240 | ✅ 已实机验证 | Muse 界面，用 LovyanGFX 驱动（IDF 的 esp_lcd_st7789 在这块板子上会全黑） |
| 触摸 | FT6336 | ✅ 已实机验证 | 点按 Muse 界面与设置页 |
| 扬声器／麦克风 | ES8311＋NS4150B／ES7210 | ✅ 已实机验证 | 语音对话 |
| 中文字体 | Noto Sans 20px 4bpp | ✅ 已实机验证 | 从 microSD 加载（约 3 秒），不占 ota_1 空间 |
| 语音回复 | 自建 EdgeTTS | ✅ 已实机验证 | SDK 设备端没有 TTS，见“语音回复” |
| 按键 A／B、摇杆 | — | ✅ 已实机验证 | 见“操作” |
| 电源管理 | AXP173 | ✅ 读数已验证 | 电量、USB／充电状态；电池休眠、低电量关机、菜单关机**未实测** |
| 红外收发 | TX GPIO7／RX GPIO5 | ⚠️ 已烧录、未实测 | `ir.learn` / `ir.send`，原始波形存 microSD |
| 时钟 | PCF8563 | ✅ 已实机验证 | 开机时设置 Muse 时钟，之后每小时写回 |
| RGB 灯 | WS2812B（GPIO38） | ⚠️ 已烧录、未确认颜色 | 聆听绿、思考蓝、说话青、错误红 |
| 六轴 | BMI270 | ✅ 已实机验证 | `motion.read`：角度、摆放方向、步数 |
| 指南针 | BMM150（BMI270 AUX） | ✅ 读数已验证 | `compass.read` / `compass.calibrate`；方位准确度未对照 |
| Wi-Fi 语音切换 | — | ⚠️ 已烧录、未实测 | 仅限已保存的网络 |
| 计时器／闹钟 | — | ✅ 已实机验证 | `timer.set`：到点念出提醒，可顺便发红外；存 microSD |
| 翻面静音／摇一摇重播 | BMI270 | ⚠️ 已烧录、未实测 | 屏幕朝下 1.5 秒静音；摇一摇重播上一条回复（重播本身已验证） |
| 推送念出 | — | ✅ 已实机验证 | 其他程序 `POST /say` 让掌机开口，见“推送” |
| **NFC** | ST25R3916（**选配模块**） | ❌ **未经实体硬件测试，默认关闭** | 见“NFC” |
| 外接 Flash | W25Q64 | — 未使用 | |

## 双启动布局

| 分区 | 地址 | 大小 | 内容 |
|---|---|---|---|
| ota_0 | 0x20000 | 7.5 MB | FeralCat（不动） |
| ota_1 | 0x7A0000 | 3 MB | **Muse**（约 2.4 MB） |
| assets | 0xAA0000 | 5.25 MB | 原 xiaozhi 资源（不动） |
| muse_nvs | 0xFE0000 | 64 KB | Muse 专用 NVS（`meowkit_dualboot` 用 `--wrap` 把所有 NVS 访问导到这里，不污染 FeralCat 的设置） |

分区表在 `esp32/partitions_meowkit_dualboot.csv`。在 Muse 中长按 **B 3 秒**会切回 FeralCat。

## 构建

需要 ESP-IDF **v6.0.3**。不要与其他版本在同一个 shell 混用 `export.sh`。

```bash
cd esp32
D='sdkconfig.defaults;devices/sdkconfig.muse;devices/sdkconfig.muse-meowkit-s3;devices/sdkconfig.meowkit.local'
. ~/esp/esp-idf-v6.0.3/export.sh
idf.py -B build-meowkit-ui -D IDF_TARGET=esp32s3 -D SDKCONFIG=build-meowkit-ui/sdkconfig \
       -D "SDKCONFIG_DEFAULTS=$D" build
```

`devices/sdkconfig.meowkit.local` 存放私人设置，不进 git。不存在也能构建，只是没有语音回复。例如：

```
CONFIG_MEOWKIT_TTS_URL="http://<你的服务器>:8005/tts"
```

### 烧录

只烧 Muse 到 ota_1：

```bash
esptool.py --chip esp32s3 write_flash 0x7A0000 build-meowkit-ui/muse-gadget.bin
```

首次安装还要写入分区表：`0x8000 build-meowkit-ui/partition_table/partition-table.bin`。这份分区表假设 ota_0 放的是 FeralCat 的双启动布局，**烧录前请先备份整颗 flash**。

### SDK token

申请 Muse 的 SDK token 后，从串口发送：

```
>sdk_token=<你的 token>
```

token 存在 NVS，不会编译进固件。

## microSD 文件

| 路径 | 用途 | 生成方式 |
|---|---|---|
| `/muse/noto20.bin` | 中文字体 | 见下方 |
| `/muse/cjk16.bin` | 备用 16px 点阵字体 | 可省略 |
| `/muse/ir/<名称>.ir` | 学到的红外信号 | `ir.learn` 自动生成 |
| `/muse/compass.cal` | 指南针校准值 | 校准后自动生成 |

生成字体（这里用 xiaozhi-fonts 的常用字 Noto Sans 子集；也可以换成自己的 TTF 和字集）：

```bash
npx -y lv_font_conv@1.5.3 --font NotoSans.ttf --size 20 --bpp 4 --format bin --no-compress \
    -r "<字符范围>" -o noto20.bin
```

字体超过 1 MB 时需要 `CONFIG_LV_FONT_FMT_TXT_LARGE=y`（overlay 已开启），否则字会破碎。

不想拆卡的话，可以经 USB 串口直接写进 microSD：

```bash
python tools/meowkit/sdput.py noto20.bin muse/noto20.bin --port /dev/ttyACM0
```

这个工具会用大小和 CRC32 校验文件，校验通过才会改名生效。

## 语音回复（自建 TTS）

Muse 开源 SDK 的设备端只会收到**文字**回复，手机 App 才是自己做语音合成。本移植新增了：

- `tools/meowkit-tts/tts_server.py`：只用标准库的 HTTP 服务加 [edge-tts](https://github.com/rany2/edge-tts)。`POST /tts` 接收文字，返回流式 MP3；`GET /version` 返回版本。
- 设备端 `meowkit_tts.c`：回复文字一边到达、一边分句送去合成，MP3 依序播放。合成失败时退回只显示文字。

```bash
python -m venv .venv && .venv/bin/pip install edge-tts
.venv/bin/python tools/meowkit-tts/tts_server.py --port 8005 --voice zh-CN-XiaoxiaoNeural
```

EdgeTTS 用的是微软 Edge 的在线语音服务，不是官方公开 API，请自行评估使用条款。

## 推送（让其他程序叫掌机开口）

例如 Claude Code 跑完任务时让 MeowKit 说一声。两种方式，共用同一个 token：

1. **经 TTS 服务**（推荐，设备在 NAT 后面也能用）：设备每 5 秒向 TTS 服务问一次 `GET /say/poll`。
   ```bash
   curl -X POST -H "Authorization: Bearer $SAY_TOKEN" http://<TTS 服务>:8005/say --data-binary '任务完成'
   ```
2. **直接发给设备**（同一个局域网）：`POST http://<设备 IP>:8080/say`，请求头和正文都一样。

token 设置：
- 设备端：在 `devices/sdkconfig.meowkit.local` 加 `CONFIG_MEOWKIT_SAY_TOKEN="…"`。
- TTS 服务端：设环境变量 `SAY_TOKEN` 或参数 `--say-token`。

没设 token 就不会开启。

### 出门使用（公开 HTTPS 备援）

在家时设备走局域网 HTTP。局域网 3 秒连不上，就改连 `CONFIG_MEOWKIT_TTS_URL_PUBLIC`（HTTPS，用 ESP-IDF 证书包验证）；局域网失败会记 5 分钟，期间推送轮询放慢成 30 秒一次。TTS 服务设了 `SAY_TOKEN` 后，`/tts`、`/say`、`/say/poll` 全部都要 token，公开出去也只有持有 token 的人能用。

设备端（`devices/sdkconfig.meowkit.local`，不进 git）：

```
CONFIG_MEOWKIT_TTS_URL="http://<局域网 IP>:8005/tts"
CONFIG_MEOWKIT_TTS_URL_PUBLIC="https://tts.example.com/tts"
CONFIG_MEOWKIT_TTS_TOKEN="<长随机字符串>"
```

服务器端二选一：

**A. Cloudflare Tunnel**（不用开路由器端口，证书自动处理）

```bash
cloudflared tunnel login                       # 第一次：浏览器授权域名
cloudflared tunnel create meowkit-tts          # 已有 tunnel 可跳过，直接加 ingress
cloudflared tunnel route dns <tunnel> tts.example.com
```

`config.yml` 的 ingress 加一段（要放在最后的 `http_status:404` 之前），再重启 cloudflared：

```yaml
- hostname: tts.example.com
  service: http://localhost:8005
```

代价：TLS 在 Cloudflare 端解开，回复与推送内容 Cloudflare 看得到；需要一个托管在 Cloudflare 的域名。

**B. 自建反向代理**（流量不经第三方）

路由器把 443 转到服务器，用 Caddy 自动申请 Let's Encrypt 证书：

```
tts.example.com {
    reverse_proxy localhost:8005
}
```

代价：要有固定 IP 或 DDNS、开路由器端口，主机直接面对互联网（管好防火墙）。

两种都要注意：

- 每次 TTS 请求都要做 TLS 握手，出门时开口会慢 0.3～1 秒（估计）。
- 握手时内部 RAM 会往下掉，请先看心跳 log 的 `dma=`，确认不会低于 16 KB。
- 设备丢失时，服务器和设备都要换 token。

### 功能开关（省内部 RAM）

存在 microSD 的 `/muse/features.txt`。可以用语音切换（`device.features`），也可以用串口 `>features`、`>feature=名称:0|1`，改了立刻生效。

| 名称 | 默认 | 内部 RAM（实测） |
|---|---|---|
| `say_poll` | 开 | 几乎 0（每 5 秒短轮询一次，不常驻连接） |
| `say_direct` | 关 | 约 2.7 KB（设备上的 :8080 HTTP 服务器） |
| `gestures` | 开 | 约 0.25 KB（翻面静音、摇一摇重播） |

Muse 返回指令结果需要约 16 KB 可用于 DMA 的内部 RAM，目前开机稳定后约 20 KB。所以要开 `say_direct` 前，请先确认心跳 log 里的 `dma=` 够用。

## 操作

| 按键 | 功能 |
|---|---|
| A | 按住说话；松开发送 |
| B 短按 | 屏幕开／关 |
| B 长按 3 秒 | 重启进入 FeralCat |
| 摇杆上／下 | 音量 ±10% |
| 摇杆左 | 显示摆放方向与俯仰／翻滚角 |
| 摇杆右 | 显示方位；未校准时进入 15 秒指南针校准（拿着在空中转圈、每面都翻到） |
| 触摸 | Muse 界面与设置页，包括 Wi-Fi 扫描、用屏幕键盘输入密码加入 |

## 新增的 Muse 指令（AI 可调用）

| 指令 | 说明 |
|---|---|
| `ir.learn` / `ir.send` / `ir.list` / `ir.delete` | 学习／发送红外（原始波形或 NEC 码） |
| `motion.read` | 加速度、俯仰／翻滚、摆放方向、步数 |
| `compass.read` / `compass.calibrate` | 方位（含倾斜补偿）／15 秒校准 |
| `wifi.list` / `wifi.scan` / `wifi.switch` / `wifi.forget` | 仅限**已保存**的网络；密码留在设备上，不经云端 |
| `timer.set` / `timer.list` / `timer.cancel` | 计时器／闹钟（几分钟后或指定时刻 `HH:MM`），到点念出，可附红外 |
| `nfc.scan` | 仅在开启 `CONFIG_MEOWKIT_NFC` 时才有，未经测试 |

## 串口指令（115200，指令以 `>` 开头）

`>sdk_token=…`、`>sdopen=` / `>sdput=` / `>sdclose=`（sdput.py 使用）、`>imu`、`>compass`、`>compass.cal`、`>rtc.save`、`>say=<文字>`、`>replay`、`>clock=<unix 秒>,<UTC 偏移分钟>`（SDK 内置）、`>ptt=1` / `>ptt=0`（模拟按 A）、`>chat=<文字>`、`>power`。

## NFC

MeowKit 的 NFC 是**选配扩展模块**（ST25R3916-AQWT），开发用的机器没有安装。`esp32/main/st25r3916.c` 和 `nfc_commands.c` 是依据 ST RFAL 写的精简读卡驱动，范围是：NFC-A 106 kbps、UID、NTAG 上的 NDEF 文字／网址，约 700 行。

**这段代码从未在真实芯片上运行过**，只验证过“芯片不存在时报告错误、不会死机”，所以默认关闭。如果你有这个模块，可以加 `CONFIG_MEOWKIT_NFC=y` 试试，也欢迎反馈结果。

寄存器地址与 NFC-A 模拟设置值取自 ST RFAL（ST SLA0052 授权），仅限搭配 ST 的芯片使用。

## 已知限制

- 电池相关行为未实测：休眠、低电量自动关机、菜单关机。
- 时钟芯片沿用原厂和 FeralCat 的做法，存本地时间。手机未设置时区时默认 UTC+8。
- 指南针只做硬铁校准，没有软铁校准，方位准确度未对照。
- OTA 关闭：从 ota_1 做 OTA 会覆盖 FeralCat，更新请用 USB。
- `devices/sdkconfig.meowkit-link` 是早期的无屏幕 Link 版，已不再维护。

## 授权

- Muse Gadget SDK 与本移植的代码：Apache-2.0（见 `LICENSE`）。
- LovyanGFX：FreeBSD 授权，由组件管理器下载。
- ST25R3916 寄存器与模拟设置值：取自 ST RFAL（SLA0052）。
- 字体文件不在 repo 里。Noto Sans 为 SIL OFL 1.1；GNU Unifont 为 GPL＋font exception。
