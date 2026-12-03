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

/* The button's event path (src/mg_button.c) and the LED tick that lights a
 * prompt's cue (src/mg_led.c) against the host kernel shim: gpio-keys
 * reports edges from boot, so an edge before mg_button_init() (the core up)
 * is dropped, never queued on a work item that isn't set up; from
 * mg_button_init() on, each edge reaches the core in order. At a confirm
 * prompt a real press counts only if its key was seen up while the LED
 * showed that prompt, however late the input stream delivers it. In the
 * app's synchronous input mode (prj.conf, CONFIG_INPUT_MODE_SYNCHRONOUS)
 * each report runs the callbacks as it is made; built as test_button_threaded
 * (Zephyr's default mode, for a board that picks it) the stream is a queue
 * the test drains when it likes (the input thread). gpio-keys' reports go
 * in as they're made, and a showing's marker as the LED tick lights the
 * prompt's cue. */

#include <stdio.h>

#include <zephyr/drivers/gpio.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>

#include "check.h"
#include "mg_button.h"
#include "mg_input_policy.h"
#include "mg_led.h"

extern void (*const host_input_cb)(struct input_event *, void *);

#define SETUP  MG_BUTTON_PROMPT_SETUP
#define UPDATE MG_BUTTON_PROMPT_UPDATE

static int core_events, core_pressed, core_real, core_after;
static uint32_t press_up; /* up_show of the last press the core got */
static bool press_after;  /* and whether it was queued after the newest prompt went up */
static bool press_real;

void mg_core_button_ev(bool pressed, int64_t at_ms, bool real, bool after_arm, uint32_t up_show)
{
	(void)at_ms;
	core_events++;
	core_pressed = pressed;
	core_real = real;
	core_after = after_arm;
	if (pressed) {
		press_up = up_show;
		press_after = after_arm;
		press_real = real;
	}
}

/* Whether the last press the core got confirms prompt p (mg_core.c's rule). */
static bool counts(enum mg_button_prompt p)
{
	return mg_input_press_counts(press_real, press_after, mg_button_press_counts(p, press_up));
}

/* The input stream, in order. */
#define UPDATE_KEY 0x100 /* the board's update key: its callback's code */
static struct input_event stream[16];
static int stream_head, stream_used;
static bool stream_full; /* the input queue has no room */
static int32_t last_marker; /* the value of the newest vendor event reported */
int host_sw0_level; /* the raw pin, read by the boot and by a showing's marker */
int host_sw0_rc;    /* nonzero: a read of it fails */
static int host_update_level; /* the update key's pin */
int host_led_level, host_led_rc;
const struct device host_device_sw0 = {.name = "gpio_keys"};
static const struct device board_keys = {.name = "board_keys"};
static int update_presses, update_counted;
static bool upd_lock_held; /* another thread holds the update lock */

/* The update key's press on the app work queue, as mg_core.c takes it to
 * the update prompt: under the update lock, which the input callback must
 * never wait for (the shim runs work it doesn't hold at once). */
void mg_core_update_press(bool real, uint32_t up_show)
{
	CHECK(!upd_lock_held);
	update_presses++;
	update_counted += real && mg_led_update_cue_showing() &&
			  mg_button_press_counts(UPDATE, up_show);
}

/* The board reads its update key's pin (mg_app.h). */
int mg_board_update_key_level(void)
{
	return host_update_level;
}

/* Every callback sees the event (the board's own callback passes its
 * update key's to mg_core_update_key(), which hands them to
 * mg_button_update_key()). */
static void process(struct input_event *e)
{
	host_input_cb(e, NULL);
	if (e->type == INPUT_EV_KEY && e->code == UPDATE_KEY) {
		mg_button_update_key(e->value != 0, true);
	}
}

/* As Zephyr's subsys/input/input.c: synchronous, the callbacks run in the
 * report; threaded, the event waits in the queue, and a full queue drops
 * it (gpio-keys has already changed its state and never reports it
 * again). */
int input_report(const struct device *dev, uint8_t type, uint16_t code, int32_t value, bool sync,
		 k_timeout_t timeout)
{
	struct input_event e = {.dev = dev, .sync = sync, .type = type, .code = code, .value = value};

	(void)timeout;
#if !defined(CONFIG_INPUT_MODE_SYNCHRONOUS)
	if (stream_full || stream_used == (int)ARRAY_SIZE(stream)) {
		return -ENOMSG;
	}
#endif
	if (type == INPUT_EV_VENDOR_START) {
		last_marker = value;
	}
#if defined(CONFIG_INPUT_MODE_SYNCHRONOUS)
	process(&e);
#else
	stream[(stream_head + stream_used++) % ARRAY_SIZE(stream)] = e;
#endif
	return 0;
}

/* The input thread runs: each queued event, in order (nothing waits in
 * the synchronous mode). */
static void deliver(void)
{
	while (stream_used) {
		struct input_event e = stream[stream_head];

		stream_head = (stream_head + 1) % ARRAY_SIZE(stream);
		stream_used--;
		process(&e);
	}
}

/* gpio-keys samples the talk key at level (its debounce over) and reports
 * the change. */
static void sample(int level)
{
	host_sw0_level = level;
	(void)input_report(&host_device_sw0, INPUT_EV_KEY, INPUT_KEY_ENTER, level, true, K_FOREVER);
}

static void edge(int value)
{
	sample(value);
	deliver();
}

static void update_sample(int level)
{
	host_update_level = level;
	(void)input_report(&board_keys, INPUT_EV_KEY, UPDATE_KEY, level, true, K_FOREVER);
}

static uint32_t flag_of(enum mg_button_prompt p)
{
	return p == SETUP ? MG_LED_PAIR_PENDING : MG_LED_UPDATE_PROMPT;
}

/* A prompt is put up (mg_setup.c, mg_ota.c) and its LED flag set; the
 * tick hasn't run yet. */
static void put_up(enum mg_button_prompt p)
{
	mg_button_flush_injected(p);
	mg_led_set(flag_of(p), true);
}

static void take_down(enum mg_button_prompt p)
{
	mg_led_set(flag_of(p), false);
	host_advance(0);
}

/* The LED tick runs, and the cue lights (both prompts' patterns begin
 * lit). */
#define LIGHT_MS 30
static void light(void)
{
	host_advance(LIGHT_MS);
}

static bool cue_lit(void)
{
	return host_led_level == 1;
}

static void test_edges_before_init(void)
{
	printf("  button: an edge before the core is up is dropped\n");
	mg_led_init();
	host_advance(0);
	edge(1);
	edge(0);
	mg_button_inject(true);
	CHECK(host_null_work_submits == 0);
	CHECK(core_events == 0);
	mg_button_init();
	edge(1);
	CHECK(host_null_work_submits == 0);
	CHECK(core_events == 1 && core_pressed && core_real);
	edge(0);
	CHECK(core_events == 2 && !core_pressed && core_real);
	mg_button_inject(true);
	CHECK(core_events == 3 && core_pressed && !core_real);
	mg_button_inject(false);
}

/* A press made before the prompt never confirms it, however late it's
 * reported; one made after its cue lit always does, the first one included;
 * nothing locks the key out. */
static void test_press_after_prompt(void)
{
	printf("  button: a press counts at a prompt only if its key was seen up while it showed\n");
	/* Up when the cue lit, pressed right after, before any other work ran
	 * and with no sample in between: the first press counts. */
	put_up(SETUP);
	light();
	CHECK(cue_lit());
	sample(1);
	deliver();
	CHECK(core_pressed && core_real && counts(SETUP));
	edge(0);
	take_down(SETUP);

	/* Put up, its cue not lit yet: nothing counts for it; once lit, the
	 * next press does. */
	put_up(SETUP);
	edge(1);
	CHECK(core_pressed && !counts(SETUP));
	edge(0);
	light();
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);

	/* A whole press taken before the prompt, its report stalled seconds
	 * past it. */
	sample(1);
	sample(0);
	put_up(SETUP);
	light();
	host_advance(5000);
	deliver();
	CHECK(!core_pressed && !counts(SETUP));
	edge(1); /* the next press */
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);

	/* In gpio-keys' debounce when the cue lit (the pin down, not reported
	 * yet), reported after its marker: the pin read right before the
	 * marker found it down, so it confirms nothing; the press after its
	 * release does. */
	host_sw0_level = 1;
	put_up(SETUP);
	light();
	edge(1);
	CHECK(core_pressed && !counts(SETUP));
	edge(0);
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);

	/* Pressed and reported before the cue, its release in gpio-keys'
	 * debounce when the cue lit (the pin up, the key down in the stream):
	 * no evidence from the marker; the release gpio-keys reports after it
	 * is, so the first press after that counts. */
	sample(1);
	host_sw0_level = 0;
	put_up(SETUP);
	light();
	sample(0);
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);

	/* The pin's read fails as the cue lights: no evidence. A press then
	 * confirms nothing and the next one does; a read that works at a
	 * later frame of the cue gives it, and the first press counts. */
	host_sw0_rc = -EIO;
	put_up(SETUP);
	light();
	edge(1);
	CHECK(core_pressed && !counts(SETUP));
	edge(0);
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);
	put_up(SETUP);
	light();
	host_sw0_rc = 0;
	host_advance(100);
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);

	/* Held through the prompt, its report stalled: the press doesn't count,
	 * the next one does. */
	sample(1);
	put_up(SETUP);
	light();
	host_advance(3000);
	sample(0);
	deliver();
	CHECK(!core_pressed && !counts(SETUP));
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);

	/* Made after the cue lit, reported seconds late: it counts. */
	put_up(SETUP);
	light();
	sample(1);
	host_advance(3000);
	deliver();
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);

	/* The prompt put up again on the cue that stays lit (a takeover): a key
	 * down since the earlier showing confirms nothing; the next press does. */
	put_up(SETUP);
	light();
	sample(1);
	put_up(SETUP);
	light();
	deliver();
	CHECK(core_pressed && !counts(SETUP));
	edge(0);
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);

	/* An injected press goes by order. */
	put_up(SETUP);
	mg_button_inject(true);
	CHECK(core_pressed && !core_real && core_after && counts(SETUP));
	mg_button_inject(false);
	take_down(SETUP);
}

/* The key's state at the marker is gpio-keys' debounced state and its pin
 * read then: a pin that reads down at the arm with no change reported (a
 * short pulse gpio-keys debounces away) gives nothing there, the cue's
 * next frame reads it up and gives the showing, and the first press counts;
 * a press reported before the cue, its pin bouncing up at the arm, doesn't
 * count. */
static void test_debounced_state(void)
{
	printf("  button: the key's state as the cue lit is its debounced state\n");
	host_sw0_level = 1;
	put_up(SETUP);
	light();
	CHECK(cue_lit());
	host_sw0_level = 0;
	host_advance(3000); /* gpio-keys samples it up, unchanged: no report; the cue's frames read it */
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);

	sample(1);
	host_sw0_level = 0;
	put_up(SETUP);
	light();
	host_sw0_level = 1;
	deliver();
	CHECK(core_pressed && !counts(SETUP));
	edge(0);
	edge(1); /* the next press counts */
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);
}

/* A full input queue. A release gpio-keys reports while it's full: the
 * app's synchronous mode has no queue, so the release reaches the button
 * and the first press after the next cue counts; in the threaded mode
 * it's dropped and the key stays down in the stream, so that press is taken
 * with no confirm, and its release lets the next one count. A marker the
 * queue had no room for (threaded): the cue waits for it rather than
 * lighting with no baseline, and one press after it lights counts. */
static void test_queue_full(void)
{
	printf("  button: a full input queue loses no release and holds the cue until its marker is in\n");
	edge(1);
	stream_full = true;
	sample(0);
	stream_full = false;
	put_up(SETUP);
	light();
	CHECK(cue_lit());
	edge(1);
#if defined(MG_TEST_INPUT_THREAD)
	CHECK(core_pressed && !counts(SETUP));
	edge(0);
	edge(1);
#endif
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);

#if !defined(CONFIG_INPUT_MODE_SYNCHRONOUS)
	stream_full = true;
	put_up(SETUP);
	light();
	CHECK(!cue_lit() && !mg_button_press_counts(SETUP, last_marker));
	stream_full = false;
	light();
	CHECK(cue_lit());
	sample(1);
	deliver();
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);
#endif
}

/* Each prompt goes by its own showing: an update prompt put up under the
 * setup cue never voids a setup press already queued. */
static void test_prompts_apart(void)
{
	printf("  button: putting up one prompt leaves a press queued for another\n");
	put_up(SETUP);
	light();
	host_hold_work = true; /* the app work queue is busy */
	edge(1);
	put_up(UPDATE);
	host_release_work();
	CHECK(core_pressed && !core_after && counts(SETUP) && !counts(UPDATE));
	edge(0);
	take_down(SETUP);
	take_down(UPDATE);
}

/* Every way the LED stops showing a prompt's cue ends its showing, and its
 * return begins a new one: the buzz's solid light, the LED going dark, a
 * write that failed. */
static void test_cue_covered(void)
{
	printf("  button: a buzz, a dark LED or a failed write ends the prompt's showing\n");
	put_up(SETUP);
	light();
	mg_led_buzz(0, 100, 1);
	host_advance(0);
	edge(1);
	CHECK(core_pressed && !counts(SETUP));
	edge(0);
	host_advance(100 + LIGHT_MS); /* the buzz over: the cue back, a new showing */
	CHECK(cue_lit());
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);

	mg_led_shutdown();
	edge(1);
	CHECK(core_pressed && !counts(SETUP));
	edge(0);
	mg_led_resume();
	light();
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);

	host_led_rc = -EIO;
	put_up(SETUP);
	light();
	edge(1);
	CHECK(core_pressed && !counts(SETUP));
	edge(0);
	host_led_rc = 0;
	host_advance(100);
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);

	/* The update cue (120 ms on, 120 off, 120 on, 440 off) covered by a
	 * buzz that ends in its long dark part: its new showing starts the
	 * pattern over, so it begins on a lit frame, and a press counts only
	 * once that frame is out. */
	put_up(UPDATE);
	host_advance(0);
	host_advance(400);
	mg_led_buzz(0, 100, 1);
	host_advance(0);
	host_advance(99);
	edge(1);
	CHECK(core_pressed && !counts(UPDATE));
	edge(0);
	host_advance(21); /* the buzz over, the cue back */
	CHECK(cue_lit());
	edge(1);
	CHECK(core_pressed && counts(UPDATE));
	edge(0);
	take_down(UPDATE);
}

/* Only the button's own markers move a key's evidence: another device's
 * vendor event, or one with no device (the input shell's report), naming
 * the next showing gives a press made before it nothing. */
static void test_foreign_marker(void)
{
	static const struct device other = {.name = "other"};

	printf("  button: a vendor event from another source is no marker\n");
	put_up(SETUP);
	light();
	(void)input_report(&other, INPUT_EV_VENDOR_START, 0, last_marker + 1, true, K_NO_WAIT);
	(void)input_report(NULL, INPUT_EV_VENDOR_START, 0, last_marker + 1, true, K_NO_WAIT);
	edge(1);
	put_up(SETUP); /* a takeover: the next showing, the key down */
	light();
	CHECK(core_pressed && !counts(SETUP));
	edge(0);
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);
}

/* Only sw0's gpio-keys device is the button: another device's ENTER, or
 * the input shell's, is neither a press nor a release of it. */
static void test_foreign_enter(void)
{
	static const struct device other = {.name = "other"};

	printf("  button: ENTER from another source is not the button\n");
	sample(1); /* held before the prompt */
	put_up(SETUP);
	light();
	deliver();
	int before = core_events;

	(void)input_report(&other, INPUT_EV_KEY, INPUT_KEY_ENTER, 0, true, K_NO_WAIT);
	(void)input_report(NULL, INPUT_EV_KEY, INPUT_KEY_ENTER, 0, true, K_NO_WAIT);
	(void)input_report(NULL, INPUT_EV_KEY, INPUT_KEY_ENTER, 1, true, K_NO_WAIT);
	deliver();
	CHECK(core_events == before && !counts(SETUP));
	edge(0);
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);
}

/* The update prompt: it counts presses only while its cue shows; a cover
 * (the setup cue, the mic's light) disarms it and its uncovering starts a
 * fresh showing; a prompt put up after a press was taken never counts it. */
static void test_update_prompt_shown(void)
{
	printf("  button: the update prompt counts presses only while its cue shows\n");
	put_up(UPDATE);
	light();
	edge(1);
	CHECK(counts(UPDATE) && !counts(SETUP));
	edge(0);

	/* Covered by the mic's light: a press then counts for nothing, nor
	 * once the cue is back while the key is still down; after its
	 * release the next press does. */
	mg_led_set(MG_LED_STREAMING, true);
	host_advance(0);
	sample(1);
	mg_led_set(MG_LED_STREAMING, false);
	light();
	deliver();
	CHECK(core_pressed && !counts(UPDATE));
	edge(0);
	edge(1);
	CHECK(counts(UPDATE));
	edge(0);

	/* Taken while it showed, consumed after a cover: it doesn't count. */
	edge(1);
	mg_led_set(MG_LED_STREAMING, true);
	host_advance(0);
	CHECK(!counts(UPDATE));
	edge(0);
	mg_led_set(MG_LED_STREAMING, false);
	light();

	/* A new update prompt put up after a press was taken: that press never
	 * answers it (checked again when the prompt takes it). */
	edge(1);
	put_up(UPDATE);
	CHECK(!counts(UPDATE));
	edge(0);
	light();

	/* The setup cue covers it: a press counts for setup, not the update;
	 * an update put up under the setup cue leaves setup's first press
	 * counting. */
	put_up(SETUP);
	light();
	put_up(UPDATE);
	light();
	edge(1);
	CHECK(counts(SETUP) && !counts(UPDATE));
	edge(0);
	take_down(SETUP); /* setup over: the update's cue shows, the key up */
	light();
	edge(1);
	CHECK(counts(UPDATE) && !counts(SETUP));
	edge(0);
	take_down(UPDATE);
}

/* The board's update key, by the same rule. */
static void test_update_key(void)
{
	printf("  button: the update key counts only if seen up while the update cue showed\n");
	put_up(UPDATE);
	light();
	update_sample(1); /* up when the cue lit: the first press counts */
	deliver();
	CHECK(update_presses == 1 && update_counted == 1);
	update_sample(0);
	deliver();
	take_down(UPDATE);

	update_sample(1); /* before the prompt, reported late */
	put_up(UPDATE);
	light();
	host_advance(3000);
	deliver();
	CHECK(update_presses == 2 && update_counted == 1);
	update_sample(0);
	update_sample(1); /* the next press */
	deliver();
	CHECK(update_presses == 3 && update_counted == 2);
	update_sample(0);
	deliver();

	mg_led_set(MG_LED_STREAMING, true); /* covered: no press of it counts */
	host_advance(0);
	update_sample(1);
	deliver();
	CHECK(update_presses == 4 && update_counted == 2);
	update_sample(0);
	deliver();
	mg_led_set(MG_LED_STREAMING, false);
	take_down(UPDATE);

	/* Its pin down as the cue lights, its press not reported yet: the
	 * press confirms nothing; the press after its release does. */
	host_update_level = 1;
	put_up(UPDATE);
	light();
	update_sample(1);
	deliver();
	CHECK(update_presses == 5 && update_counted == 2);
	update_sample(0);
	update_sample(1);
	deliver();
	CHECK(update_presses == 6 && update_counted == 3);
	update_sample(0);
	deliver();
	take_down(UPDATE);

	/* The update lock is held elsewhere as the key reports: the callback
	 * only queues the press and returns; the app work queue takes it once
	 * the lock is free, and it counts. */
	put_up(UPDATE);
	light();
	upd_lock_held = true;
	host_hold_work = true;
	update_sample(1);
	deliver();
	CHECK(update_presses == 6);
	update_sample(0);
	deliver();
	upd_lock_held = false;
	host_release_work();
	CHECK(update_presses == 7 && update_counted == 4);
	take_down(UPDATE);
}

HOST_MAIN(test_edges_before_init, test_press_after_prompt, test_debounced_state,
	  test_queue_full, test_prompts_apart, test_cue_covered, test_foreign_marker,
	  test_foreign_enter, test_update_prompt_shown, test_update_key)
