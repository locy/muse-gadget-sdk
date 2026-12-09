#pragma once
/* MeowKit 語音回覆：文字送自架 TTS，收 MP3（CONFIG_MEOWKIT_TTS，見 meowkit_tts.c） */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_http_client.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { MEOWKIT_TTS_RUNNING, MEOWKIT_TTS_ENDED, MEOWKIT_TTS_FAILED } meowkit_tts_state_t;

/* 開始新的一則（前一則作廢），之後分段 say、最後 finish；MP3 依序接起來。
 * 沒設 URL 或排不進去回 false。 */
bool meowkit_tts_begin(void);
bool meowkit_tts_say(const char *text, size_t len);
bool meowkit_tts_finish(void);
/* begin + 整段 say + finish */
bool meowkit_tts_start(const char *text);
/* 對話以外讓裝置唸出 text（計時器、/say）：整段合成完再播，排隊最多 4 則。 */
bool meowkit_say(const char *text);
/* 重播上一則回覆的語音（最多 256 KB MP3，約 40 秒）；沒有可播的回 false。 */
bool meowkit_replay_last(void);
/* 連到自架 TTS 服務的 path（如 "/tts"、"/say/poll?wait=0"）：先區網、不通改公開 HTTPS，帶 token。
 * body_len >= 0 時設純文字 Content-Type 並 open 成可寫 body；-1 用於 GET。回傳已 open 的 client，失敗 NULL。 */
esp_http_client_handle_t meowkit_tts_open(const char *path, esp_http_client_method_t method, int body_len,
                                          int timeout_ms);
/* 上一次連到的是公開網址（不在家）：輪詢放慢 */
bool meowkit_tts_public(void);
/* TTS 服務連線狀態：0 未知、1 區網、2 公開 HTTPS、-1 都連不到（畫面狀態字用） */
int meowkit_tts_link(void);
/* 作廢進行中的那則（turn 結束、取消）。 */
void meowkit_tts_cancel(void);
/* 取到手的 MP3 位元組；*state 在全部取完後變 ENDED／FAILED。不阻塞。 */
size_t meowkit_tts_read(uint8_t *buf, size_t max, meowkit_tts_state_t *state);

#ifdef __cplusplus
}
#endif
