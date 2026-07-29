/*
 * Proximity beeper: the closer the obstacle, the faster the beeps.
 *
 *   < 15 cm   very fast beeps (~8 /s)
 *   15-40 cm  fast beeps      (~5 /s)
 *   40-80 cm  medium beeps    (~3 /s)
 *   80-130 cm slow beeps      (~1.5 /s)
 *   beyond / no echo: silent
 *
 * Deliberately no solid tone at close range: a continuous alarm is harsh
 * to wear all day, and a rapid beep carries the same urgency. Perceived
 * loudness is set by BEEP_ON_MS -- a short pulse does not let the element
 * reach full amplitude, so shortening it is the software volume control.
 *
 * Assumes an active buzzer (internal oscillator) driven directly by a
 * GPIO. If the buzzer only clicks instead of beeping, it is a passive
 * type and needs PWM tone generation instead.
 */

#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>

#include "obstacle_alert.h"

/* Pulse width, i.e. the volume control: lower = quieter and softer. */
#define BEEP_ON_MS 25

static const struct gpio_dt_spec buzzer =
	GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), buzzer_gpios);

/* Beep period per proximity band; 0 = silent */
static uint32_t period_ms;
static bool buzzing;
static int64_t phase_start;

int obstacle_alert_init(void)
{
	if (!gpio_is_ready_dt(&buzzer)) {
		return -ENODEV;
	}
	return gpio_pin_configure_dt(&buzzer, GPIO_OUTPUT_INACTIVE);
}

void obstacle_alert_set_distance(double dist_cm)
{
	if (dist_cm < 0.0 || dist_cm > 130.0) {
		period_ms = 0;
	} else if (dist_cm < 15.0) {
		period_ms = 120;
	} else if (dist_cm < 40.0) {
		period_ms = 200;
	} else if (dist_cm < 80.0) {
		period_ms = 340;
	} else {
		period_ms = 660;
	}
}

void obstacle_alert_mute(void)
{
	period_ms = 0;
}

void obstacle_alert_tick(void)
{
	const int64_t now = k_uptime_get();
	bool want_on;

	if (period_ms == 0) {
		want_on = false;
	} else {
		want_on = (now - phase_start) % period_ms < BEEP_ON_MS;
	}

	if (want_on != buzzing) {
		buzzing = want_on;
		gpio_pin_set_dt(&buzzer, want_on);
	}
}
