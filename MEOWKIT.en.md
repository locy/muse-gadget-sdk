# Muse Gadget SDK × MeowKit-S3

[繁體中文](MEOWKIT.md) ｜ **English** ｜ [简体中文](MEOWKIT.zh-CN.md)

A port of Meta's [Muse Gadget SDK](https://github.com/facebookincubator/muse-gadget-sdk) (full UI build) to the [MeowKit-S3](https://docs.meowkit.cc/tech-specs), dual-booting alongside the community firmware FeralCat. Unofficial personal port, not affiliated with Meta or MeowKit.

> Status: personal experiment. Features marked "verified" were tested on one MeowKit-S3 (REV 5.0); verify the rest yourself.

## Features

| Hardware | Part | Status | Use |
|---|---|---|---|
| Display | ST7789 2.0" 320×240 | ✅ verified | Muse UI, driven by LovyanGFX (IDF's esp_lcd_st7789 stays black on this board) |
| Touch | FT6336 | ✅ verified | Muse screens and Settings |
| Speaker / mic | ES8311 + NS4150B / ES7210 | ✅ verified | Voice chat |
| CJK font | Noto Sans 20 px 4 bpp | ✅ verified | Loaded from microSD (~3 s), keeps ota_1 small |
| Spoken replies | self-hosted EdgeTTS | ✅ verified | The SDK has no on-device TTS — see "Spoken replies" |
| Buttons A/B, joystick | — | ✅ verified | See "Controls" |
| Power | AXP173 | ✅ readings verified | Battery %, USB / charging; battery rest, low-battery and menu power-off **untested** |
| Infrared | TX GPIO7 / RX GPIO5 | ⚠️ flashed, untested | `ir.learn` / `ir.send`, raw timings on microSD |
| RTC | PCF8563 | ✅ verified | Sets Muse's clock at boot, written back hourly |
| RGB LED | WS2812B (GPIO38) | ⚠️ flashed, colours unconfirmed | listening green, thinking blue, speaking cyan, error red |
| IMU | BMI270 | ✅ verified | `motion.read`: angles, how it lies, steps |
| Compass | BMM150 (BMI270 AUX) | ✅ readings verified | `compass.read` / `compass.calibrate`; heading accuracy not checked |
| Wi-Fi by voice | — | ⚠️ flashed, untested | Saved networks only |
| Timers / alarms | — | ✅ verified | `timer.set`: spoken reminder, optional IR; kept on microSD |
| Face-down mute / shake to replay | BMI270 | ⚠️ flashed, untested | Screen down 1.5 s mutes; shake replays the last reply (replay itself verified) |
| Push to speak | — | ✅ verified | Other programs `POST /say` to make it talk — see "Push" |
| **NFC** | ST25R3916 (**optional add-on**) | ❌ **never tested on hardware, off by default** | See "NFC" |
| External flash | W25Q64 | — unused | |

## Dual-boot layout

| Partition | Offset | Size | Contents |
|---|---|---|---|
| ota_0 | 0x20000 | 7.5 MB | FeralCat (untouched) |
| ota_1 | 0x7A0000 | 3 MB | **Muse** (~2.4 MB) |
| assets | 0xAA0000 | 5.25 MB | former xiaozhi assets (untouched) |
| muse_nvs | 0xFE0000 | 64 KB | Muse's own NVS (`meowkit_dualboot` redirects every NVS call here with `--wrap`, leaving FeralCat's settings alone) |

Table: `esp32/partitions_meowkit_dualboot.csv`. Hold **B for 3 s** in Muse to reboot into FeralCat.

## Build

Needs ESP-IDF **v6.0.3**. Don't source another version's `export.sh` in the same shell.

```bash
cd esp32
D='sdkconfig.defaults;devices/sdkconfig.muse;devices/sdkconfig.muse-meowkit-s3;devices/sdkconfig.meowkit.local'
. ~/esp/esp-idf-v6.0.3/export.sh
idf.py -B build-meowkit-ui -D IDF_TARGET=esp32s3 -D SDKCONFIG=build-meowkit-ui/sdkconfig \
       -D "SDKCONFIG_DEFAULTS=$D" build
```

`devices/sdkconfig.meowkit.local` holds private settings and is git-ignored. It may be missing; you just get no spoken replies. Example:

```
CONFIG_MEOWKIT_TTS_URL="http://<your-server>:8005/tts"
```

### Flash

Muse into ota_1 only:

```bash
esptool.py --chip esp32s3 write_flash 0x7A0000 build-meowkit-ui/muse-gadget.bin
```

A first install also needs the partition table at `0x8000` (`build-meowkit-ui/partition_table/partition-table.bin`). It assumes FeralCat's dual-boot layout in ota_0. **Back up the whole flash first.**

### SDK token

Send it over serial once:

```
>sdk_token=<your token>
```

It is stored in NVS and never compiled into the firmware.

## microSD files

| Path | Use | How |
|---|---|---|
| `/muse/noto20.bin` | CJK font | see below |
| `/muse/cjk16.bin` | fallback 16 px bitmap font | optional |
| `/muse/ir/<name>.ir` | learned IR signals | written by `ir.learn` |
| `/muse/compass.cal` | compass calibration | written by calibration |

Font (here a common-characters Noto Sans subset from xiaozhi-fonts; any TTF and character set works):

```bash
npx -y lv_font_conv@1.5.3 --font NotoSans.ttf --size 20 --bpp 4 --format bin --no-compress \
    -r "<ranges>" -o noto20.bin
```

Fonts over 1 MB need `CONFIG_LV_FONT_FMT_TXT_LARGE=y` (set in the overlay), otherwise glyphs come out broken.

You can write the microSD over USB serial without removing the card:

```bash
python tools/meowkit/sdput.py noto20.bin muse/noto20.bin --port /dev/ttyACM0
```

The tool checks size and CRC32 and renames the file into place only after the check passes.

## Spoken replies (self-hosted TTS)

The open SDK's device side only receives **text** replies; the phone app does its own speech synthesis. This port adds:

- `tools/meowkit-tts/tts_server.py`: a stdlib HTTP server around [edge-tts](https://github.com/rany2/edge-tts). `POST /tts` takes text and returns streamed MP3; `GET /version` returns the version.
- `meowkit_tts.c` on the device: sends the reply sentence by sentence as it arrives and plays the MP3 in order. If synthesis fails, it falls back to text only.

```bash
python -m venv .venv && .venv/bin/pip install edge-tts
.venv/bin/python tools/meowkit-tts/tts_server.py --port 8005 --voice zh-TW-HsiaoChenNeural
```

EdgeTTS uses Microsoft Edge's online voice service, not a public API — check its terms yourself.

## Push (let other programs make it talk)

For example, have the MeowKit say something when a Claude Code task finishes. There are two ways, both using the same token:

1. **Through the TTS server** (recommended; works with the device behind NAT): the device asks the TTS server `GET /say/poll` every 5 s.
   ```bash
   curl -X POST -H "Authorization: Bearer $SAY_TOKEN" http://<tts-server>:8005/say --data-binary 'Task done'
   ```
2. **Straight to the device** (same LAN): `POST http://<device-ip>:8080/say` with the same header and body.

Setting the token:
- Device: add `CONFIG_MEOWKIT_SAY_TOKEN="…"` to `devices/sdkconfig.meowkit.local`.
- TTS server: set the `SAY_TOKEN` environment variable or pass `--say-token`.

Both stay off without a token.

### Away from home (public HTTPS fallback)

At home the device talks to the TTS server over LAN HTTP. If that doesn't answer within 3 s, it uses `CONFIG_MEOWKIT_TTS_URL_PUBLIC` (HTTPS, verified with the ESP-IDF certificate bundle). It remembers the LAN failure for 5 minutes, and push polling slows to every 30 s in the meantime. With `SAY_TOKEN` set, the server requires the token on `/tts`, `/say` and `/say/poll`, so only token holders can use it once it's public.

Device (`devices/sdkconfig.meowkit.local`, git-ignored):

```
CONFIG_MEOWKIT_TTS_URL="http://<lan-ip>:8005/tts"
CONFIG_MEOWKIT_TTS_URL_PUBLIC="https://tts.example.com/tts"
CONFIG_MEOWKIT_TTS_TOKEN="<long random string>"
```

Server, pick one:

**A. Cloudflare Tunnel** (no open router port, certificates handled for you)

```bash
cloudflared tunnel login                       # first time: authorise your domain in a browser
cloudflared tunnel create meowkit-tts          # skip if you already have a tunnel; just add the ingress
cloudflared tunnel route dns <tunnel> tts.example.com
```

Add this to the ingress in `config.yml`, before the final `http_status:404` rule, then restart cloudflared:

```yaml
- hostname: tts.example.com
  service: http://localhost:8005
```

Trade-off: TLS ends at Cloudflare, so Cloudflare can see replies and pushed text. It also needs a domain on Cloudflare.

**B. Your own reverse proxy** (no third party in the path)

Forward port 443 on the router to the server and let Caddy get a Let's Encrypt certificate:

```
tts.example.com {
    reverse_proxy localhost:8005
}
```

Trade-off: it needs a fixed IP or DDNS and an open router port, and the host faces the internet directly, so keep its firewall tight.

Either way:

- Every TTS request does a TLS handshake, so speech starts 0.3–1 s later away from home (estimate).
- The handshake also dips internal RAM. Check `dma=` in the heartbeat log and make sure it stays above 16 KB.
- If the device is lost, change the token on both the server and the device.

### Feature switches (save internal RAM)

They live in `/muse/features.txt` on the microSD. Switch them by voice (`device.features`) or over serial with `>features` and `>feature=name:0|1`; changes apply at once.

| Name | Default | Internal RAM (measured) |
|---|---|---|
| `say_poll` | on | ~0 (asks every 5 s, no open connection) |
| `say_direct` | off | ~2.7 KB (the device's own :8080 HTTP server) |
| `gestures` | on | ~0.25 KB (face-down mute, shake to replay) |

Muse needs about 16 KB of free DMA-capable internal RAM to send a command result, and it has about 20 KB after boot. Before turning `say_direct` on, check that `dma=` in the heartbeat log has room for it.

## Controls

| Input | Action |
|---|---|
| A | Hold to talk, release to send |
| B short | Screen on/off |
| B hold 3 s | Reboot into FeralCat |
| Joystick up/down | Volume ±10% |
| Joystick left | Show orientation, pitch and roll |
| Joystick right | Show heading; if uncalibrated, runs a 15 s compass calibration (turn it around in the air, every side) |
| Touch | Muse screens and Settings, including Wi-Fi scan and joining with the on-screen keypad |

## Added Muse commands (callable by the AI)

| Command | What |
|---|---|
| `ir.learn` / `ir.send` / `ir.list` / `ir.delete` | Learn / send IR (raw timings or NEC) |
| `motion.read` | Acceleration, pitch/roll, orientation, steps |
| `compass.read` / `compass.calibrate` | Tilt-compensated heading / 15 s calibration |
| `wifi.list` / `wifi.scan` / `wifi.switch` / `wifi.forget` | **Saved** networks only; passwords stay on the device, never through the cloud |
| `timer.set` / `timer.list` / `timer.cancel` | Timers / alarms (in N minutes or at `HH:MM`), spoken when due, optional IR |
| `nfc.scan` | Only with `CONFIG_MEOWKIT_NFC`, untested |

## Serial commands (115200, lines start with `>`)

`>sdk_token=…`, `>sdopen=` / `>sdput=` / `>sdclose=` (used by sdput.py), `>imu`, `>compass`, `>compass.cal`, `>rtc.save`, `>say=<text>`, `>replay`, `>clock=<unix s>,<UTC offset min>` (SDK built-in), `>ptt=1` / `>ptt=0` (press A), `>chat=<text>`, `>power`.

## NFC

The MeowKit's NFC is an **optional add-on** (ST25R3916-AQWT) that the development unit doesn't have. `esp32/main/st25r3916.c` and `nfc_commands.c` are a slim reader written from ST's RFAL: NFC-A 106 kbps, UID, NDEF text/URI on NTAG, about 700 lines.

**This code has never run against a real chip.** Only the "chip absent" path was exercised (it reports an error, no crash), so it is off by default. If you have the add-on, try `CONFIG_MEOWKIT_NFC=y` — reports welcome.

The register addresses and NFC-A analog settings are taken from ST RFAL (ST SLA0052 licence, for use with ST devices).

## Known limitations

- Battery behaviour is untested: rest, low-battery shutdown, menu power-off.
- The RTC keeps local time, as the stock firmware and FeralCat do; the time zone defaults to UTC+8 until the phone sets one.
- The compass has hard-iron calibration only (no soft-iron), and its heading hasn't been checked against a reference.
- OTA is off: OTA from ota_1 would overwrite FeralCat. Update over USB.
- `devices/sdkconfig.meowkit-link` is the early screenless Link build and is no longer maintained.

## Licences

- Muse Gadget SDK and this port: Apache-2.0 (`LICENSE`).
- LovyanGFX: FreeBSD licence, fetched by the component manager.
- ST25R3916 register and analog values: from ST RFAL (SLA0052).
- No font files are in the repo. Noto Sans is SIL OFL 1.1; GNU Unifont is GPL with a font exception.
