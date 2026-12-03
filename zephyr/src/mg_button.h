/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef MG_BUTTON_H_
#define MG_BUTTON_H_

#include <stdbool.h>
#include <stdint.h>

/* Button events count from here (after mg_core_init()); an edge before it,
 * from boot on, is dropped. */
void mg_button_init(void);
/* The button is down (read directly; at power-up, before input events run). */
bool mg_button_held_at_boot(void);

/* sw0 belongs to gpio-keys (its parent is a gpio-keys node and the driver is
 * built): gpio-keys configured the pin and armed its trigger at POST_KERNEL,
 * and reconfiguring it removes that trigger in Zephyr's nRF GPIO driver, so
 * every press after it would be lost. Such a pin is only read; one that
 * isn't (a board without gpio-keys for it) is configured as an input first
 * (tools/check_button_pin.py). */
#define MG_SW0_GPIO_KEYS                                                                           \
	(DT_NODE_EXISTS(DT_ALIAS(sw0)) && IS_ENABLED(CONFIG_INPUT_GPIO_KEYS) &&                    \
	 DT_NODE_HAS_COMPAT(DT_PARENT(DT_ALIAS(sw0)), gpio_keys))
/* Feeds a press or release as if it came from the button (tests). */
void mg_button_inject(bool pressed);

/* The confirm prompts a press answers. */
enum mg_button_prompt {
	MG_BUTTON_PROMPT_NONE,
	MG_BUTTON_PROMPT_SETUP,  /* Link setup's confirm (the LED's setup cue) */
	MG_BUTTON_PROMPT_UPDATE, /* the update prompt (the LED's update cue) */
	MG_BUTTON_PROMPTS,
};
/* A confirm prompt was put up, before its LED cue is set (mg_setup.c,
 * mg_ota.c): injected events queued before now are dropped as they come out
 * of the queue, and no real press counts for it until the LED shows it
 * again (mg_button_prompt_ready()). Any context. */
void mg_button_flush_injected(enum mg_button_prompt p);
/* mg_button_prompt_ready(): the frame goes out and begins the prompt's
 * showing; the LED starts the cue's pattern over so the frame is lit. */
#define MG_BUTTON_PROMPT_BEGINS (-1)
/* The LED tick (system work queue), before it outputs a frame: the prompt
 * whose cue that frame shows (NONE: none, a higher cue covers it, or the
 * LED is dark). Returns 0 when the frame may go out (the prompt's showing
 * goes on, or there is none); more: the cue waits, the LED keeps what it
 * shows, and the tick asks again in that many ms. When the prompt changes,
 * or was put up again or hidden, a new showing begins: a marker goes into
 * the input stream (mg_input_policy.h), so each key's debounced state there
 * is its state as the cue lights, and MG_BUTTON_PROMPT_BEGINS says the
 * frame goes out in this work item, lit. A key up then counts at its first
 * press; one down needs its release first. */
int mg_button_prompt_ready(enum mg_button_prompt p);
/* The LED tick, right after outputting that frame: ok, it was written (and,
 * for the frame that begins a showing, lit). The showing begins only with
 * that frame; a frame that wasn't, or a failed write later, ends it, and
 * the next tick begins it again. */
void mg_button_prompt_shown(enum mg_button_prompt p, bool ok);
/* The LED went dark outside its tick (mg_led_shutdown()): no prompt shows;
 * its cue's return begins a new showing. Any context. */
void mg_button_prompts_hidden(void);
/* Whether a real press whose key was last seen up in showing up_show counts
 * for prompt p: p shows now and the key was seen up while it showed. */
bool mg_button_press_counts(enum mg_button_prompt p, uint32_t up_show);
/* CONFIG_MG_UPDATE_KEY: an event of the board's update key, from its input
 * callback (in input stream order; real: from its GPIO): records the
 * showing its key was last seen up in (mg_button_press_counts()) and
 * queues a press, with that showing, for mg_core_update_press() on the app
 * work queue. Never blocks. */
void mg_button_update_key(bool pressed, bool real);

#endif
