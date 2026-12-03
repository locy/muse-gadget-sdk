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

/* Host shim: no devicetree; sw0 is a gpio-keys key whose level the test
 * sets (host_sw0_level: 1 down, 0 up; host_sw0_rc: a failed read), and led0 an output whose writes the
 * test sees (host_led_level) and can fail (host_led_rc). Only mg_button.c
 * and mg_led.c include it. */

#ifndef HOST_SHIM_GPIO_H_
#define HOST_SHIM_GPIO_H_

#include <stdbool.h>

#define DT_ALIAS(alias)                 alias
#define DT_NODE_EXISTS(id)              1
#define DT_PARENT(id)                   id
#define DT_NODE_HAS_COMPAT(id, compat)  1
#define GPIO_DT_SPEC_GET(id, prop)      {0}
#define GPIO_INPUT                      1
#define GPIO_OUTPUT_INACTIVE            2

struct gpio_dt_spec {
	int unused;
};

extern int host_sw0_level, host_sw0_rc;
extern int host_led_level, host_led_rc;

static inline bool gpio_is_ready_dt(const struct gpio_dt_spec *spec)
{
	(void)spec;
	return true;
}

static inline int gpio_pin_get_dt(const struct gpio_dt_spec *spec)
{
	(void)spec;
	return host_sw0_rc ? host_sw0_rc : host_sw0_level;
}

static inline int gpio_pin_set_dt(const struct gpio_dt_spec *spec, int value)
{
	(void)spec;
	if (host_led_rc == 0) {
		host_led_level = value;
	}
	return host_led_rc;
}

static inline int gpio_pin_configure_dt(const struct gpio_dt_spec *spec, int flags)
{
	(void)spec;
	(void)flags;
	return 0;
}

#endif
