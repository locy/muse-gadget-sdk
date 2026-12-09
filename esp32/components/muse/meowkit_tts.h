#pragma once
/* MeowKit 語音回覆：文字送自架 TTS，收 MP3（CONFIG_MEOWKIT_TTS，見 meowkit_tts.c） */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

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
/* 作廢進行中的那則（turn 結束、取消）。 */
void meowkit_tts_cancel(void);
/* 取到手的 MP3 位元組；*state 在全部取完後變 ENDED／FAILED。不阻塞。 */
size_t meowkit_tts_read(uint8_t *buf, size_t max, meowkit_tts_state_t *state);

#ifdef __cplusplus
}
#endif
