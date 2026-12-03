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

/* Real presses vs injected input: whether a press came from the button's
 * GPIO is set at the source (mg_button.c's input callback) and travels with
 * that event, never read from a shared "last input" variable. What follows
 * serves both confirm prompts (Link setup's and the update's): a real press
 * counts only if its key was seen up while the LED showed that prompt, and
 * an injected one only once it was queued after the newest prompt was put
 * up. The boot's holds (SAFE, reset) read the GPIO directly and have no
 * injection path. Host test_input_policy, test_press_bound, test_button.
 *
 * No clock decides it: each time the LED starts showing a prompt (or shows
 * one that was put up again) is one more showing (a counter), and a key's
 * last up evidence carries the showing it was taken in. The input stream
 * delivers a key's events in the order gpio-keys reported them and loses
 * none: the app takes input synchronously (prj.conf), so each report runs
 * the callbacks where gpio-keys makes it. (In Zephyr's threaded mode, which
 * a board may pick, a full input queue drops a report: a dropped release
 * leaves the key down here, so the first press after the next cue confirms
 * nothing and the one after it does.) A key's state is gpio-keys' own
 * debounced state: down from its reported press to its reported release.
 * gpio-keys samples each key and reports every change in one work item on
 * the system work queue, and the LED tick puts a showing's marker into that
 * same stream on that queue, right before it lights the cue in the same
 * work item, so at the marker the stream holds every change gpio-keys made
 * before it: the key's state there is its debounced state as the cue lit.
 * The tick also reads the key's pin in that step, right before the marker,
 * and the marker carries what it read. A key up by both (its debounced
 * state and its pin) has up evidence of that showing, so its first press
 * counts. One down by either has none from that marker and never counts
 * for it: held, pressed and reported before the cue, or down at the pin
 * but not reported yet (in gpio-keys' debounce, or its work stalled); a
 * failed read is no up evidence either. Its release is up evidence, so the
 * next press does. While the showing lasts, the tick reads such a pin again
 * at each frame of the cue, and the first read that finds it up sends the
 * showing's marker again with it: a key whose debounced state is up there
 * too gets the evidence (a pulse gpio-keys debounced away costs no press).
 * A release later in the stream than a showing's marker is up evidence of
 * that showing too. A press is its debounced edge and counts from the last
 * read that found its key up: one that began before the cue counts only if
 * its contact bounce read up at one of those reads.
 * Before a key's first event its state is up, as gpio-keys' is for a key
 * not held at boot; a key held at boot reports its release first, which
 * sets its evidence before any press it reports. */

#ifndef MG_INPUT_POLICY_H
#define MG_INPUT_POLICY_H

#include <stdbool.h>
#include <stdint.h>

/* One key's up evidence, in input stream order (one context only: the
 * input callbacks', which run on the system work queue because every input
 * reporter does: gpio-keys' work item and the LED tick; a board that
 * enables the input shell keeps sw0 a gpio-keys key, so the shell's
 * reports never reach it). The callbacks must not sleep, wait on that
 * queue or take the update lock. Showings are never 0: 0 is no evidence. */
struct mg_input_order {
	uint32_t stream; /* the newest showing whose marker the stream passed */
	uint32_t up;     /* the showing the key was last seen up in (0: none) */
	bool down;       /* its debounced state: a press reported, its release not yet */
};

/* The marker of showing `show` came through the stream, with the LED tick's
 * read of the key's pin right before it (read_up: read up, or the board has
 * no such read: its debounced state alone decides). A key up there by both
 * (its debounced state as the cue lit, and that read) has up evidence of
 * that showing. A later marker of the same showing (the pin read again) can
 * only add it, never take it away. */
static inline void mg_input_on_marker(struct mg_input_order *o, uint32_t show, bool read_up)
{
	if (!o->down && read_up) {
		o->up = show;
	}
	o->stream = show;
}

/* A key event in stream order: a release is the key seen up after every
 * marker the stream passed. Returns the showing of the key's last up
 * evidence, which a press carries. */
static inline uint32_t mg_input_on_key(struct mg_input_order *o, bool pressed)
{
	o->down = pressed;
	if (!pressed) {
		o->up = o->stream;
	}
	return o->up;
}

/* Whether a press's key was seen up in the showing a prompt shows in now
 * (up_show: what mg_input_on_key() returned for it; shown: 0 while that
 * prompt isn't showing). Only that showing itself. The counter skips 0 and
 * would come back to a value only after 2^32 showings (each a prompt put
 * up, or its cue covered and shown again), far more than a gadget sees, so
 * no wrap handling. */
static inline bool mg_input_up_in(uint32_t up_show, uint32_t shown)
{
	return shown != 0 && up_show == shown;
}

/* Whether a press counts at a prompt: a real one if its key was seen up
 * while that prompt showed (up_ok: mg_input_up_in() for that prompt; such
 * evidence comes only from markers after it was put up, so it is the
 * press's order too, and putting up another prompt never voids it), an
 * injected one if it was queued after the newest prompt was put up
 * (after_arm). */
static inline bool mg_input_press_counts(bool real, bool after_arm, bool up_ok)
{
	return real ? up_ok : after_arm;
}

/* At the queue's exit: injected events queued before the prompt are dropped;
 * real ones always go through, in order (a release must follow its press). */
static inline bool mg_input_keep_at_prompt(bool real, bool after_arm)
{
	return real || after_arm;
}

#endif /* MG_INPUT_POLICY_H */
