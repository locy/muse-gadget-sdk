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

#include "mg_button.h"

#include <zephyr/drivers/gpio.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "mg_app.h"
#include "mg_core.h"
#include "mg_input_policy.h"
#include "mg_transport.h"

LOG_MODULE_REGISTER(mg_button, CONFIG_MG_LOG_LEVEL);

/* Button events are queued so none is lost between work runs, each with
 * the time it happened, where it came from (mg_input_policy.h), a sequence
 * number taken when it was queued and, for the button's own events, the
 * showing of its key's last up evidence: a confirm prompt drops injected
 * events queued before it and tells a real press from before it from one
 * after, filtered as they come out, in order (never drained and queued
 * again, which could reorder them). */
struct button_evt {
	int64_t at;
	uint32_t seq;
	uint32_t up_show; /* the showing the key was last seen up in */
	uint8_t pressed;
	uint8_t real; /* from the button's GPIO, not injected */
};
K_MSGQ_DEFINE(button_q, sizeof(struct button_evt), 8, 8);
static atomic_t seq_next = ATOMIC_INIT(1);
/* Events count from mg_button_init(), once the core is up: gpio-keys reports
 * edges from boot, before the app's state exists (an edge then is dropped,
 * never queued for a core that can't take it). */
static atomic_t taking;
static atomic_t armed_seq; /* the first sequence number queued after the newest prompt went up */
/* Per prompt, the showing it shows in now (0: not showing). The LED tick
 * sets it once the cue's first lit frame is out; a prompt put up again, or
 * no longer lit, clears it. */
static atomic_t shown[MG_BUTTON_PROMPTS];
static atomic_t again; /* prompts put up again or hidden (bits), for the LED tick */
/* Clearing a prompt's showing (any context) and the LED tick publishing
 * one: each check and store in one step, so a prompt put up again or
 * hidden as the tick publishes never keeps the showing begun before. */
static struct k_spinlock show_lock;
/* The LED tick's (system work queue): showings begun so far, the prompt
 * whose showing is on, and the one whose showing begins with the frame the
 * tick outputs now (its marker in, its cue not lit yet). */
static uint32_t showings;
static enum mg_button_prompt lit;
static enum mg_button_prompt step;
static uint32_t step_show;
static uint16_t unread; /* keys the reads of the lit showing haven't found up (MARK_*) */

/* A showing's marker in the input stream (mg_input_policy.h): value is the
 * showing. Sent as this private source, so no other device's vendor event
 * (or the input shell's, which reports with no device) is taken for one. */
#define MG_INPUT_EV_SHOWING INPUT_EV_VENDOR_START
/* A marker the input queue had no room for (threaded input mode) is tried
 * again this much later, the cue still waiting. */
#define SHOWING_RETRY_MS 10
static const struct device marker_src = {.name = "mg_showing"};
/* What the LED tick read of each key's pin right before a marker, in the
 * marker's code: set, the key read up there, or its board has no such read
 * (its debounced state alone decides). */
#define MARK_TALK_UP   BIT(0)
#define MARK_UPDATE_UP BIT(1)
#define MARK_ALL_UP    (MARK_TALK_UP | MARK_UPDATE_UP)

/* The talk key's events come from sw0's gpio-keys device only (the test of
 * MG_SW0_GPIO_KEYS in a form #if takes): another input device's ENTER, or
 * the input shell's (no device), is never the button. A board whose sw0
 * isn't a gpio-keys key takes ENTER from any device, as it always has. */
#if DT_NODE_EXISTS(DT_ALIAS(sw0)) && defined(CONFIG_INPUT_GPIO_KEYS) &&                            \
	DT_NODE_HAS_COMPAT(DT_PARENT(DT_ALIAS(sw0)), gpio_keys)
#define TALK_KEY_DEV DEVICE_DT_GET(DT_PARENT(DT_ALIAS(sw0)))
/* Read only, never configured: gpio-keys owns the pin (check_button_pin). */
static const struct gpio_dt_spec talk_pin = GPIO_DT_SPEC_GET(DT_ALIAS(sw0), gpios);
#endif

/* Up evidence in input stream order: touched only by the input callbacks. */
static struct mg_input_order talk_order;
#if defined(CONFIG_MG_UPDATE_KEY)
static struct mg_input_order update_order;
#endif

static void button_fn(struct k_work *w)
{
	struct button_evt e;

	ARG_UNUSED(w);
	while (k_msgq_get(&button_q, &e, K_NO_WAIT) == 0) {
		bool after_arm = (int32_t)(e.seq - (uint32_t)atomic_get(&armed_seq)) >= 0;

		if (!mg_input_keep_at_prompt(e.real, after_arm)) {
			LOG_INF("button: an injected %s queued before a confirm prompt dropped",
				e.pressed ? "press" : "release");
			continue;
		}
		LOG_INF("button %s%s", e.pressed ? "down" : "up", e.real ? "" : " (injected)");
		/* Which prompt the press answers is the core's to say: it checks
		 * the press's showing there (mg_button_press_counts()). */
		mg_core_button_ev(e.pressed, e.at, e.real, after_arm, e.up_show);
	}
}

/* Defined, not initialized at run time: an edge can come before any init. */
static K_WORK_DEFINE(button_work, button_fn);

static void put(bool pressed, bool real, uint32_t up_show)
{
	if (!atomic_get(&taking)) {
		LOG_INF("button: %s%s before the core is up: dropped", pressed ? "press" : "release",
			real ? "" : " (injected)");
		return;
	}
	struct button_evt v = {.at = k_uptime_get(),
			       .seq = (uint32_t)atomic_inc(&seq_next),
			       .up_show = up_show,
			       .pressed = pressed,
			       .real = real};

	if (k_msgq_put(&button_q, &v, K_NO_WAIT) == 0) {
		k_work_submit_to_queue(mg_app_wq(), &button_work);
	}
}

#if defined(CONFIG_MG_UPDATE_KEY)
__weak int mg_board_update_key_level(void)
{
	return -ENOTSUP;
}
#endif

/* Each key's pin now (MARK_*): a key reads up only if its read worked and
 * found it up. A talk key that isn't sw0's gpio-keys key, and an update key
 * whose board has no read (-ENOTSUP), go by their debounced state alone. */
static uint16_t keys_read_up(void)
{
	uint16_t up = MARK_ALL_UP;

#if defined(TALK_KEY_DEV)
	if (!gpio_is_ready_dt(&talk_pin) || gpio_pin_get_dt(&talk_pin) != 0) {
		up &= ~MARK_TALK_UP;
	}
#endif
#if defined(CONFIG_MG_UPDATE_KEY)
	int level = mg_board_update_key_level();

	if (level != 0 && level != -ENOTSUP) {
		up &= ~MARK_UPDATE_UP;
	}
#endif
	return up;
}

/* On the system work queue, where gpio-keys samples its keys and reports
 * every change in the same work item: each key's pin is read here, and the
 * marker's place in the input stream follows every change reported before
 * it, so each key's state there is its debounced state now
 * (mg_input_policy.h). In the app's synchronous input mode the callbacks
 * take it right here and it never fails; in the threaded mode a full queue
 * refuses it. */
static bool mark(uint32_t show, uint16_t up)
{
	static bool full; /* logged once until a marker goes in */

	if (input_report(&marker_src, MG_INPUT_EV_SHOWING, up, (int32_t)show, true, K_NO_WAIT) < 0) {
		if (!full) {
			LOG_WRN("button: input queue full; the prompt's marker waits for room");
		}
		full = true;
		return false;
	}
	full = false;
	return true;
}

/* The next showing: the counter skips 0 (no evidence); it would wrap only
 * after 2^32 showings (mg_input_up_in()). */
static uint32_t next_showing(void)
{
	if (++showings == 0) {
		showings = 1;
	}
	return showings;
}

/* No prompt shows, and none is being begun. */
static void hide_all(void)
{
	k_spinlock_key_t key = k_spin_lock(&show_lock);

	for (int i = 0; i < MG_BUTTON_PROMPTS; i++) {
		atomic_set(&shown[i], 0);
	}
	k_spin_unlock(&show_lock, key);
	lit = MG_BUTTON_PROMPT_NONE;
	step = MG_BUTTON_PROMPT_NONE;
}

void mg_button_flush_injected(enum mg_button_prompt p)
{
	atomic_set(&armed_seq, atomic_get(&seq_next));
	if (p > MG_BUTTON_PROMPT_NONE && p < MG_BUTTON_PROMPTS) {
		/* Nothing from an earlier showing counts for it: the LED tick
		 * begins its showing again. */
		k_spinlock_key_t key = k_spin_lock(&show_lock);

		atomic_or(&again, BIT(p));
		atomic_set(&shown[p], 0);
		k_spin_unlock(&show_lock, key);
	}
}

void mg_button_prompts_hidden(void)
{
	k_spinlock_key_t key = k_spin_lock(&show_lock);

	atomic_or(&again, BIT(MG_BUTTON_PROMPT_SETUP) | BIT(MG_BUTTON_PROMPT_UPDATE));
	for (int i = 0; i < MG_BUTTON_PROMPTS; i++) {
		atomic_set(&shown[i], 0);
	}
	k_spin_unlock(&show_lock, key);
}

int mg_button_prompt_ready(enum mg_button_prompt p)
{
	if (p <= MG_BUTTON_PROMPT_NONE || p >= MG_BUTTON_PROMPTS) {
		/* Covered, ended or dark: no press counts for what isn't lit. */
		if (lit != MG_BUTTON_PROMPT_NONE || step != MG_BUTTON_PROMPT_NONE) {
			hide_all();
		}
		return 0;
	}
	if ((atomic_and(&again, ~BIT(p)) & BIT(p)) == 0 && p == lit) {
		/* Its showing goes on. A key whose pin its reads haven't found
		 * up yet is read again at each frame; once one reads up, the
		 * showing's marker goes in again with it (a full queue: the
		 * next frame tries again). */
		if (unread) {
			uint16_t up = keys_read_up();

			if ((up & unread) && mark(step_show, up)) {
				unread &= ~up;
			}
		}
		return 0;
	}
	/* A new showing: each key's pin read and its marker now, its cue's
	 * first lit frame in this same work item. With no room for the marker
	 * nothing is lit or armed and the next tick begins it again. */
	hide_all();
	step_show = next_showing();
	uint16_t up = keys_read_up();

	if (!mark(step_show, up)) {
		return SHOWING_RETRY_MS;
	}
	unread = MARK_ALL_UP & ~up;
	step = p;
	return MG_BUTTON_PROMPT_BEGINS;
}

void mg_button_prompt_shown(enum mg_button_prompt p, bool ok)
{
	if (p <= MG_BUTTON_PROMPT_NONE || p >= MG_BUTTON_PROMPTS) {
		return;
	}
	if (p == step) {
		step = MG_BUTTON_PROMPT_NONE;
		if (!ok) {
			return; /* not lit: the next tick begins it again */
		}
		/* Put up again or hidden since its marker: the next tick begins
		 * it again. */
		k_spinlock_key_t key = k_spin_lock(&show_lock);

		if ((atomic_get(&again) & BIT(p)) == 0) {
			atomic_set(&shown[p], (atomic_val_t)step_show);
			lit = p;
		}
		k_spin_unlock(&show_lock, key);
		return;
	}
	if (p == lit && !ok) {
		/* The cue may not show: its showing ends, and the next tick
		 * begins it again. */
		atomic_set(&shown[p], 0);
		lit = MG_BUTTON_PROMPT_NONE;
	}
}

bool mg_button_press_counts(enum mg_button_prompt p, uint32_t up_show)
{
	if (p <= MG_BUTTON_PROMPT_NONE || p >= MG_BUTTON_PROMPTS) {
		return false;
	}
	return mg_input_up_in(up_show, (uint32_t)atomic_get(&shown[p]));
}

void mg_button_inject(bool pressed)
{
	put(pressed, false, 0); /* the bench console: never the GPIO; goes by order */
}

static void input_cb(struct input_event *evt, void *user_data)
{
	ARG_UNUSED(user_data);
	if (evt->type == MG_INPUT_EV_SHOWING) {
		if (evt->dev != &marker_src) {
			return; /* not ours */
		}
		uint32_t show = (uint32_t)evt->value;

		mg_input_on_marker(&talk_order, show, (evt->code & MARK_TALK_UP) != 0);
#if defined(CONFIG_MG_UPDATE_KEY)
		mg_input_on_marker(&update_order, show, (evt->code & MARK_UPDATE_UP) != 0);
#endif
		return;
	}
	if (evt->type == INPUT_EV_KEY && evt->code == INPUT_KEY_ENTER) {
#if defined(TALK_KEY_DEV)
		if (evt->dev != TALK_KEY_DEV) {
			return; /* not the button */
		}
#endif
		bool pressed = evt->value != 0;

		/* gpio-keys: the real button */
		put(pressed, true, mg_input_on_key(&talk_order, pressed));
	}
}

INPUT_CALLBACK_DEFINE(NULL, input_cb, NULL);

#if defined(CONFIG_MG_UPDATE_KEY)
/* The update key's presses, each with the showing its key was last seen up
 * in: the input callback only records the key's order and queues the press
 * (it runs on the system work queue and never waits there); the app work
 * queue takes it to the update prompt, under the update lock
 * (mg_core_update_press()). A press the full queue drops answers nothing;
 * its release is still up evidence, so the next press does. */
struct update_evt {
	uint32_t up_show;
	uint8_t real;
};
K_MSGQ_DEFINE(update_q, sizeof(struct update_evt), 4, 4);

static void update_fn(struct k_work *w)
{
	struct update_evt e;

	ARG_UNUSED(w);
	while (k_msgq_get(&update_q, &e, K_NO_WAIT) == 0) {
		mg_core_update_press(e.real, e.up_show);
	}
}

static K_WORK_DEFINE(update_work, update_fn);

void mg_button_update_key(bool pressed, bool real)
{
	uint32_t up_show = real ? mg_input_on_key(&update_order, pressed) : 0;
	struct update_evt v = {.up_show = up_show, .real = real};

	if (!pressed || !atomic_get(&taking)) {
		return; /* a release only orders; before the core is up nothing is taken */
	}
	if (k_msgq_put(&update_q, &v, K_NO_WAIT) == 0) {
		k_work_submit_to_queue(mg_app_wq(), &update_work);
	}
}
#endif

bool mg_button_held_at_boot(void)
{
#if DT_NODE_EXISTS(DT_ALIAS(sw0))
	static const struct gpio_dt_spec sw = GPIO_DT_SPEC_GET(DT_ALIAS(sw0), gpios);

	if (!gpio_is_ready_dt(&sw)) {
		return false;
	}
	if (!MG_SW0_GPIO_KEYS) {
		(void)gpio_pin_configure_dt(&sw, GPIO_INPUT);
	}
	return gpio_pin_get_dt(&sw) == 1;
#else
	return false;
#endif
}

void mg_button_init(void)
{
	atomic_set(&taking, 1);
}
