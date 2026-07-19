/*
 * Proximity beeper: the closer the obstacle, the faster the beeps.
 *
 *   < 25 cm   solid tone
 *   25-50 cm  fast beeps   (~6 /s)
 *   50-90 cm  medium beeps (~3 /s)
 *   90-130 cm slow beeps   (~1.5 /s)
 *   beyond / no echo: silent
 *
 * Assumes an active buzzer (internal oscillator) driven directly by a
 * GPIO. If the buzzer only clicks instead of beeping, it is a passive
 * type and needs PWM tone generation instead.
 */

#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>

#include "obstacle_alert.h"

#define BEEP_ON_MS 60

static const struct gpio_dt_spec buzzer =
	GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), buzzer_gpios);

/* Beep period per proximity band; 0 = silent, BEEP_ON_MS = solid */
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
	} else if (dist_cm < 25.0) {
		period_ms = BEEP_ON_MS; /* no gap: solid tone */
	} else if (dist_cm < 50.0) {
		period_ms = 160;
	} else if (dist_cm < 90.0) {
		period_ms = 330;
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
	} else if (period_ms == BEEP_ON_MS) {
		want_on = true;
	} else {
		want_on = (now - phase_start) % period_ms < BEEP_ON_MS;
	}

	if (want_on != buzzing) {
		buzzing = want_on;
		gpio_pin_set_dt(&buzzer, want_on);
	}
}
