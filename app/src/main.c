#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/display.h>
#include <lvgl.h>
#include <stdio.h>

#include "fall_detection.h"
#include "wifi_net.h"
#include "sos_report.h"
#include "obstacle_alert.h"

#define ACCEL_G 9.80665

/* Fall detector is tuned for 25-100 Hz accel polling; display updates
 * are decimated so the UI still refreshes at 10 Hz. */
#define SAMPLE_PERIOD_MS   10
#define UI_UPDATE_EVERY    10
/* How long the SOS screen stays up before returning to live readings */
#define SOS_HOLD_MS        10000

static lv_obj_t *accel_label;
static lv_obj_t *gyro_label;
static lv_obj_t *dist_label;
static lv_obj_t *state_label;
static lv_obj_t *wifi_label;
static lv_obj_t *sos_screen;
static lv_obj_t *live_screen;

static void build_ui(void)
{
	/* Live readings screen */
	live_screen = lv_screen_active();
	lv_obj_set_style_bg_color(live_screen, lv_color_black(), 0);

	lv_obj_t *title = lv_label_create(live_screen);
	lv_obj_set_style_text_font(title, &lv_font_montserrat_16, 0);
	lv_obj_set_style_text_color(title, lv_palette_main(LV_PALETTE_GREY), 0);
	lv_label_set_text(title, "MPU-6050");
	lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 6);

	wifi_label = lv_label_create(live_screen);
	lv_obj_set_style_text_font(wifi_label, &lv_font_montserrat_16, 0);
	lv_obj_set_style_text_color(wifi_label, lv_palette_main(LV_PALETTE_GREY), 0);
	lv_label_set_text(wifi_label, LV_SYMBOL_WIFI);
	lv_obj_align(wifi_label, LV_ALIGN_TOP_LEFT, 10, 6);

	state_label = lv_label_create(live_screen);
	lv_obj_set_style_text_font(state_label, &lv_font_montserrat_16, 0);
	lv_obj_set_style_text_color(state_label, lv_palette_main(LV_PALETTE_GREEN), 0);
	lv_label_set_text(state_label, "IDLE");
	lv_obj_align(state_label, LV_ALIGN_TOP_RIGHT, -10, 6);

	accel_label = lv_label_create(live_screen);
	lv_obj_set_style_text_font(accel_label, &lv_font_montserrat_22, 0);
	lv_obj_set_style_text_color(accel_label, lv_palette_main(LV_PALETTE_CYAN), 0);
	lv_obj_align(accel_label, LV_ALIGN_LEFT_MID, 10, -38);
	lv_label_set_text(accel_label, "accel: --");

	gyro_label = lv_label_create(live_screen);
	lv_obj_set_style_text_font(gyro_label, &lv_font_montserrat_22, 0);
	lv_obj_set_style_text_color(gyro_label, lv_palette_main(LV_PALETTE_ORANGE), 0);
	lv_obj_align(gyro_label, LV_ALIGN_LEFT_MID, 10, 0);
	lv_label_set_text(gyro_label, "gyro:  --");

	dist_label = lv_label_create(live_screen);
	lv_obj_set_style_text_font(dist_label, &lv_font_montserrat_22, 0);
	lv_obj_set_style_text_color(dist_label, lv_palette_main(LV_PALETTE_YELLOW), 0);
	lv_obj_align(dist_label, LV_ALIGN_LEFT_MID, 10, 38);
	lv_label_set_text(dist_label, "dist:  --");

	/* SOS screen, shown when a fall is detected */
	sos_screen = lv_obj_create(NULL);
	lv_obj_set_style_bg_color(sos_screen, lv_palette_darken(LV_PALETTE_RED, 4), 0);

	lv_obj_t *sos = lv_label_create(sos_screen);
	lv_obj_set_style_text_font(sos, &lv_font_montserrat_48, 0);
	lv_obj_set_style_text_color(sos, lv_color_white(), 0);
	lv_label_set_text(sos, "SOS");
	lv_obj_align(sos, LV_ALIGN_CENTER, 0, -30);

	lv_obj_t *msg = lv_label_create(sos_screen);
	lv_obj_set_style_text_font(msg, &lv_font_montserrat_22, 0);
	lv_obj_set_style_text_color(msg, lv_color_white(), 0);
	lv_label_set_text(msg, "FALL DETECTED");
	lv_obj_align(msg, LV_ALIGN_CENTER, 0, 25);

	lv_obj_t *sending = lv_label_create(sos_screen);
	lv_obj_set_style_text_font(sending, &lv_font_montserrat_16, 0);
	lv_obj_set_style_text_color(sending, lv_palette_lighten(LV_PALETTE_RED, 3), 0);
	lv_label_set_text(sending, "Sending alert...");
	lv_obj_align(sending, LV_ALIGN_BOTTOM_MID, 0, -10);
}

int main(void)
{
	const struct device *const mpu = DEVICE_DT_GET(DT_ALIAS(imu));
	const struct device *const sonar = DEVICE_DT_GET(DT_ALIAS(sonar));
	const struct device *const display = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));
	bool sonar_ready;
	bool sos_active = false;
	int64_t sos_since;
	unsigned int tick = 0;

	if (!device_is_ready(display)) {
		printf("Display not ready\n");
		return 0;
	}

	build_ui();

	if (!device_is_ready(mpu)) {
		printf("MPU-6050 not ready (check wiring on GPIO43/44)\n");
		lv_label_set_text(accel_label, "MPU-6050 not found!");
		lv_label_set_text(gyro_label, "Check SDA=43 SCL=44");
		lv_timer_handler();
		display_blanking_off(display);
		return 0;
	}

	sonar_ready = device_is_ready(sonar);
	if (!sonar_ready) {
		printf("HC-SR04 not ready (check wiring on GPIO1/GPIO2)\n");
		lv_label_set_text(dist_label, "dist: no sensor");
	}

	if (obstacle_alert_init() != 0) {
		printf("Buzzer GPIO init failed\n");
	}

	fall_detection_init();
	sos_report_init();
	wifi_net_init();
	lv_timer_handler();
	display_blanking_off(display);

	printf("MPU-6050 found, fall detection armed\n");

	while (1) {
		struct sensor_value accel[3];
		struct sensor_value gyro[3];
		int rc = sensor_sample_fetch(mpu);

		if (rc == 0) {
			rc = sensor_channel_get(mpu, SENSOR_CHAN_ACCEL_XYZ, accel);
		}
		if (rc == 0) {
			rc = sensor_channel_get(mpu, SENSOR_CHAN_GYRO_XYZ, gyro);
		}

		if (rc == 0) {
			double ax = sensor_value_to_double(&accel[0]);
			double ay = sensor_value_to_double(&accel[1]);
			double az = sensor_value_to_double(&accel[2]);

			/* Detector works in g, sensor API reports m/s^2 */
			fall_detection_update(ax / ACCEL_G, ay / ACCEL_G, az / ACCEL_G);

			if (!sos_active && fall_detection_get_status()) {
				sos_active = true;
				sos_since = k_uptime_get();
				printf("SOS: fall detected!\n");
				sos_report_trigger();
				obstacle_alert_mute();
				lv_screen_load(sos_screen);
			} else if (sos_active &&
				   (k_uptime_get() - sos_since) >= SOS_HOLD_MS) {
				sos_active = false;
				fall_detection_reset();
				printf("SOS cleared, back to live readings\n");
				lv_screen_load(live_screen);
			}

			if (!sos_active && (++tick % UI_UPDATE_EVERY) == 0) {
				double gx = sensor_value_to_double(&gyro[0]);
				double gy = sensor_value_to_double(&gyro[1]);
				double gz = sensor_value_to_double(&gyro[2]);

				lv_label_set_text_fmt(accel_label,
					"A %6.2f %6.2f %6.2f", ax, ay, az);
				lv_label_set_text_fmt(gyro_label,
					"G %6.2f %6.2f %6.2f", gx, gy, gz);
				lv_label_set_text(state_label,
					fall_detection_state_to_string(fall_detection_get_state()));
				lv_obj_set_style_text_color(wifi_label,
					wifi_net_is_connected()
						? lv_palette_main(LV_PALETTE_GREEN)
						: lv_palette_main(LV_PALETTE_GREY), 0);

				/* HC-SR04 distance. Read only here (10 Hz) so its
				 * blocking fetch never slows the fall detector. */
				double dist_cm = -1.0;

				if (sonar_ready) {
					struct sensor_value dist;

					if (sensor_sample_fetch(sonar) == 0 &&
					    sensor_channel_get(sonar, SENSOR_CHAN_DISTANCE,
							       &dist) == 0) {
						dist_cm = sensor_value_to_double(&dist) * 100.0;
						lv_label_set_text_fmt(dist_label,
							"dist: %5.1f cm", dist_cm);
					} else {
						/* No echo: out of range (>~1.7 m) or nothing ahead */
						lv_label_set_text(dist_label, "dist:  --- cm");
					}
					obstacle_alert_set_distance(dist_cm);
				}

				printf("accel [m/s^2]: x=%7.3f y=%7.3f z=%7.3f | "
				       "gyro [rad/s]: x=%7.3f y=%7.3f z=%7.3f | "
				       "dist=%.1fcm | %s\n",
				       ax, ay, az, gx, gy, gz, dist_cm,
				       fall_detection_state_to_string(fall_detection_get_state()));
			}
		} else {
			printf("sample fetch/get failed: %d\n", rc);
		}

		obstacle_alert_tick();
		lv_timer_handler();
		k_sleep(K_MSEC(SAMPLE_PERIOD_MS));
	}

	return 0;
}
