# Muse Gadget SDK × MeowKit-S3

**繁體中文** ｜ [English](MEOWKIT.en.md) ｜ [简体中文](MEOWKIT.zh-CN.md)

把 Meta 的 [Muse Gadget SDK](https://github.com/facebookincubator/muse-gadget-sdk)（完整 UI 版）移植到 [MeowKit-S3](https://docs.meowkit.cc/tech-specs)，與社群韌體 FeralCat 雙開機並存。這是非官方的個人移植，跟 Meta、MeowKit 都沒有關係。

> 狀態：個人實驗專案。表格中標「已實機驗證」的功能在一台 MeowKit-S3（REV 5.0）上測過；其餘請自行驗證。

## 功能一覽

| 硬體 | 型號 | 狀態 | 用途 |
|---|---|---|---|
| 螢幕 | ST7789 2.0" 320×240 | ✅ 已實機驗證 | Muse 畫面，用 LovyanGFX 驅動（IDF 的 esp_lcd_st7789 在這塊板子上會全黑） |
| 觸控 | FT6336 | ✅ 已實機驗證 | 點按 Muse 畫面與設定頁 |
| 喇叭／麥克風 | ES8311＋NS4150B／ES7210 | ✅ 已實機驗證 | 語音對話 |
| 中文字型 | Noto Sans 20px 4bpp | ✅ 已實機驗證 | 從 microSD 載入（約 3 秒），不佔 ota_1 空間 |
| 語音回覆 | 自架 EdgeTTS | ✅ 已實機驗證 | SDK 裝置端沒有 TTS，見〈語音回覆〉 |
| 按鍵 A／B、搖桿 | — | ✅ 已實機驗證 | 見〈操作〉 |
| 電源管理 | AXP173 | ✅ 讀值已驗證 | 電量、USB／充電狀態；電池休眠、低電量關機、選單關機**未實測** |
| 紅外線收發 | TX GPIO7／RX GPIO5 | ⚠️ 已燒錄、未實測 | `ir.learn` / `ir.send`，原始波形存 microSD |
| 時鐘 | PCF8563 | ✅ 已實機驗證 | 開機時設定 Muse 時鐘，之後每小時寫回 |
| RGB 燈 | WS2812B（GPIO38） | ⚠️ 已燒錄、未確認顏色 | 聽取綠、思考藍、說話青、錯誤紅 |
| 六軸 | BMI270 | ✅ 已實機驗證 | `motion.read`：角度、擺放方向、步數 |
| 指南針 | BMM150（BMI270 AUX） | ✅ 讀值已驗證 | `compass.read` / `compass.calibrate`；方位準確度未對照 |
| Wi-Fi 語音切換 | — | ⚠️ 已燒錄、未實測 | 只限已儲存的網路 |
| 計時器／鬧鐘 | — | ✅ 已實機驗證 | `timer.set`：時間到唸出提醒，可順便發紅外線；存 microSD |
| 翻面靜音／搖一搖重播 | BMI270 | ⚠️ 已燒錄、未實測 | 螢幕朝下 1.5 秒靜音；搖一搖重播上一則回覆（重播本身已驗證） |
| 推播唸出 | — | ✅ 已實機驗證 | 其他程式 `POST /say` 讓掌機開口，見〈推播〉 |
| **NFC** | ST25R3916（**選配模組**） | ❌ **未經實體硬體測試，預設關閉** | 見〈NFC〉 |
| 外接 Flash | W25Q64 | — 未使用 | |

## 雙開機配置

| 分割區 | 位址 | 大小 | 內容 |
|---|---|---|---|
| ota_0 | 0x20000 | 7.5 MB | FeralCat（不動） |
| ota_1 | 0x7A0000 | 3 MB | **Muse**（約 2.4 MB） |
| assets | 0xAA0000 | 5.25 MB | 原 xiaozhi 資源（不動） |
| muse_nvs | 0xFE0000 | 64 KB | Muse 專用 NVS（`meowkit_dualboot` 用 `--wrap` 把所有 NVS 存取導到這裡，不污染 FeralCat 的設定） |

分割表在 `esp32/partitions_meowkit_dualboot.csv`。在 Muse 長按 **B 3 秒**會切回 FeralCat。

## 建置

需要 ESP-IDF **v6.0.3**。不要跟其他版本在同一個 shell 混用 `export.sh`。

```bash
cd esp32
D='sdkconfig.defaults;devices/sdkconfig.muse;devices/sdkconfig.muse-meowkit-s3;devices/sdkconfig.meowkit.local'
. ~/esp/esp-idf-v6.0.3/export.sh
idf.py -B build-meowkit-ui -D IDF_TARGET=esp32s3 -D SDKCONFIG=build-meowkit-ui/sdkconfig \
       -D "SDKCONFIG_DEFAULTS=$D" build
```

`devices/sdkconfig.meowkit.local` 放私人設定，不進 git，不存在也能建置，只是沒有語音回覆。例如：

```
CONFIG_MEOWKIT_TTS_URL="http://<你的伺服器>:8005/tts"
```

### 燒錄

只燒 Muse 到 ota_1：

```bash
esptool.py --chip esp32s3 write_flash 0x7A0000 build-meowkit-ui/muse-gadget.bin
```

第一次安裝還要寫入分割表：`0x8000 build-meowkit-ui/partition_table/partition-table.bin`。這份分割表假設 ota_0 放的是 FeralCat 的雙開機配置，**燒錄前請先備份整顆 flash**。

### SDK token

到 Muse 申請 SDK token 後，從序列埠送出：

```
>sdk_token=<你的 token>
```

token 存在 NVS，不會編進韌體。

## microSD 檔案

| 路徑 | 用途 | 產生方式 |
|---|---|---|
| `/muse/noto20.bin` | 中文字型 | 見下方 |
| `/muse/cjk16.bin` | 備用 16px 點陣字型 | 可省略 |
| `/muse/ir/<名稱>.ir` | 學到的紅外線訊號 | `ir.learn` 自動產生 |
| `/muse/compass.cal` | 指南針校正值 | 校正後自動產生 |

產生字型（這裡用 xiaozhi-fonts 的常用字 Noto Sans 子集；你也可以換成自己的 TTF 和字集）：

```bash
npx -y lv_font_conv@1.5.3 --font NotoSans.ttf --size 20 --bpp 4 --format bin --no-compress \
    -r "<字元範圍>" -o noto20.bin
```

字型超過 1 MB，需要 `CONFIG_LV_FONT_FMT_TXT_LARGE=y`（overlay 已經開了），否則字會破碎。

不想拆卡的話，可以經 USB 序列埠直接寫進 microSD：

```bash
python tools/meowkit/sdput.py noto20.bin muse/noto20.bin --port /dev/ttyACM0
```

這支工具會用大小和 CRC32 驗證檔案，驗證過才會改名生效。

## 語音回覆（自架 TTS）

Muse 開源 SDK 的裝置端只會收到**文字**回覆，手機 App 才是自己做語音合成。這個移植加了：

- `tools/meowkit-tts/tts_server.py`：只用標準函式庫的 HTTP 服務加 [edge-tts](https://github.com/rany2/edge-tts)。`POST /tts` 收文字，回傳串流 MP3；`GET /version` 回傳版本。
- 裝置端 `meowkit_tts.c`：回覆文字一邊到、一邊分句送出合成，MP3 依序播放。合成失敗時退回只顯示文字。

```bash
python -m venv .venv && .venv/bin/pip install edge-tts
.venv/bin/python tools/meowkit-tts/tts_server.py --port 8005 --voice zh-TW-HsiaoChenNeural
```

EdgeTTS 用的是微軟 Edge 的線上語音服務，不是官方公開 API，請自行評估使用條款。

## 推播（讓其他程式叫掌機開口）

例如 Claude Code 跑完任務時讓 MeowKit 講一聲。兩種方式，共用同一個 token：

1. **經 TTS 服務**（推薦，裝置在 NAT 後面也能用）：裝置每 5 秒向 TTS 服務問一次 `GET /say/poll`。
   ```bash
   curl -X POST -H "Authorization: Bearer $SAY_TOKEN" http://<TTS 服務>:8005/say --data-binary '任務完成'
   ```
2. **直接打裝置**（同一個區網）：`POST http://<裝置 IP>:8080/say`，標頭和本文都一樣。

token 設定：
- 裝置端：在 `devices/sdkconfig.meowkit.local` 加 `CONFIG_MEOWKIT_SAY_TOKEN="…"`。
- TTS 服務端：設環境變數 `SAY_TOKEN` 或參數 `--say-token`。

沒設 token 就不會開啟。

### 出門使用（公開 HTTPS 備援）

在家時裝置走區網 HTTP。區網 3 秒連不上，就改連 `CONFIG_MEOWKIT_TTS_URL_PUBLIC`（HTTPS，用 ESP-IDF 憑證包驗證）；區網失敗會記 5 分鐘，期間推播輪詢放慢成 30 秒一次。TTS 服務設了 `SAY_TOKEN` 後，`/tts`、`/say`、`/say/poll` 全部都要 token，公開出去也只有持有 token 的人能用。

裝置端（`devices/sdkconfig.meowkit.local`，不進 git）：

```
CONFIG_MEOWKIT_TTS_URL="http://<區網 IP>:8005/tts"
CONFIG_MEOWKIT_TTS_URL_PUBLIC="https://tts.example.com/tts"
CONFIG_MEOWKIT_TTS_TOKEN="<長隨機字串>"
```

伺服器端二選一：

**A. Cloudflare Tunnel**（不用開路由器 port，憑證自動處理）

```bash
cloudflared tunnel login                       # 第一次：瀏覽器授權網域
cloudflared tunnel create meowkit-tts          # 已有 tunnel 可略過，直接加 ingress
cloudflared tunnel route dns <tunnel> tts.example.com
```

`config.yml` 的 ingress 加一段（要放在最後的 `http_status:404` 之前），再重啟 cloudflared：

```yaml
- hostname: tts.example.com
  service: http://localhost:8005
```

代價：TLS 在 Cloudflare 端解開，回覆與推播內容 Cloudflare 看得到；需要一個託管在 Cloudflare 的網域。

**B. 自架反向代理**（流量不經第三方）

路由器把 443 轉到伺服器，用 Caddy 自動申請 Let's Encrypt 憑證：

```
tts.example.com {
    reverse_proxy localhost:8005
}
```

代價：要有固定 IP 或 DDNS、開路由器的 port，主機直接面對網際網路（顧好防火牆）。

兩種都要注意：

- 每次 TTS 請求都要做 TLS 握手，出門時開口會慢 0.3～1 秒（推估）。
- 握手時內部 RAM 會往下掉，請先看心跳 log 的 `dma=`，確認不會低於 16 KB。
- 裝置遺失時，伺服器和裝置都要換 token。

### 功能開關（省內部 RAM）

存在 microSD 的 `/muse/features.txt`。可以用語音切換（`device.features`），也可以用序列埠 `>features`、`>feature=名稱:0|1`，改了立刻生效。

| 名稱 | 預設 | 內部 RAM（實測） |
|---|---|---|
| `say_poll` | 開 | 幾乎 0（每 5 秒短輪詢一次，不常駐連線） |
| `say_direct` | 關 | 約 2.7 KB（裝置上的 :8080 HTTP 伺服器） |
| `gestures` | 開 | 約 0.25 KB（翻面靜音、搖一搖重播） |

Muse 回傳指令結果需要約 16 KB 可用於 DMA 的內部 RAM，目前開機穩定後約 20 KB。所以要開 `say_direct` 前，請先確認心跳 log 裡的 `dma=` 夠用。

## 操作

| 按鍵 | 功能 |
|---|---|
| A | 按住說話；放開送出 |
| B 短按 | 螢幕開／關 |
| B 長按 3 秒 | 重開機進 FeralCat |
| 搖桿上／下 | 音量 ±10% |
| 搖桿左 | 顯示擺放方向與俯仰／翻滾角 |
| 搖桿右 | 顯示方位；未校正時進入 15 秒指南針校正（拿著在空中轉圈、每面都翻到） |
| 觸控 | Muse 畫面與設定頁，含 Wi-Fi 掃描、用螢幕鍵盤輸入密碼加入 |

## 新增的 Muse 指令（AI 可呼叫）

| 指令 | 說明 |
|---|---|
| `ir.learn` / `ir.send` / `ir.list` / `ir.delete` | 學習／發送紅外線（原始波形或 NEC 碼） |
| `motion.read` | 加速度、俯仰／翻滾、擺放方向、步數 |
| `compass.read` / `compass.calibrate` | 方位（含傾斜補償）／15 秒校正 |
| `wifi.list` / `wifi.scan` / `wifi.switch` / `wifi.forget` | 只限**已儲存**的網路；密碼留在裝置上，不經雲端 |
| `timer.set` / `timer.list` / `timer.cancel` | 計時器／鬧鐘（幾分鐘後或指定時刻 `HH:MM`），時間到唸出，可附紅外線 |
| `nfc.scan` | 只有開啟 `CONFIG_MEOWKIT_NFC` 時才有，未經測試 |

## 序列埠指令（115200，指令以 `>` 開頭）

`>sdk_token=…`、`>sdopen=` / `>sdput=` / `>sdclose=`（sdput.py 使用）、`>imu`、`>compass`、`>compass.cal`、`>rtc.save`、`>say=<文字>`、`>replay`、`>clock=<unix 秒>,<UTC 偏移分鐘>`（SDK 內建）、`>ptt=1` / `>ptt=0`（模擬按 A）、`>chat=<文字>`、`>power`。

## NFC

MeowKit 的 NFC 是**選配擴充模組**（ST25R3916-AQWT），開發用的機器沒有裝。`esp32/main/st25r3916.c` 和 `nfc_commands.c` 是依 ST RFAL 寫的精簡讀卡驅動，範圍是：NFC-A 106 kbps、UID、NTAG 上的 NDEF 文字／網址，大約 700 行。

**這段程式從未對真實晶片執行過**，只驗證過「晶片不存在時回報錯誤、不會當機」，所以預設關閉。如果你有這個模組，可以加 `CONFIG_MEOWKIT_NFC=y` 試試看，也歡迎回報結果。

暫存器位址與 NFC-A 類比設定值取自 ST RFAL（ST SLA0052 授權），只限搭配 ST 的晶片使用。

## 已知限制

- 電池相關行為未實測：休眠、低電量自動關機、選單關機。
- 時鐘晶片沿用原廠和 FeralCat 的做法，存本地時間。手機沒設過時區時預設 UTC+8。
- 指南針只做硬鐵校正，沒有軟鐵校正，方位準確度未對照。
- OTA 關閉：從 ota_1 做 OTA 會蓋掉 FeralCat，更新請用 USB。
- `devices/sdkconfig.meowkit-link` 是早期的無螢幕 Link 版，已不再維護。

## 授權

- Muse Gadget SDK 與本移植的程式碼：Apache-2.0（見 `LICENSE`）。
- LovyanGFX：FreeBSD 授權，由元件管理器下載。
- ST25R3916 暫存器與類比設定值：取自 ST RFAL（SLA0052）。
- 字型檔不在 repo 裡。Noto Sans 是 SIL OFL 1.1；GNU Unifont 是 GPL＋font exception。
