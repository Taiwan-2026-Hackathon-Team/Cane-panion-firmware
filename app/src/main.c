#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <stdio.h>

#include "fall_detection.h"
#include "wifi_net.h"
#include "sos_report.h"
#include "obstacle_alert.h"
#include "gnss.h"

#define ACCEL_G 9.80665

/* Fall detector is tuned for 25-100 Hz accel polling; the sonar read and
 * the console log are decimated to 10 Hz. */
#define SAMPLE_PERIOD_MS   10
#define REPORT_EVERY       10
/* How long the SOS state is held before returning to normal operation */
#define SOS_HOLD_MS        10000
/* A flaky connector must not take the whole cane down: if the IMU is missing
 * at boot or drops out later, keep running -- obstacle alert is independent
 * of it -- and retry the sensor in the background. */
#define IMU_RETRY_MS       2000
#define IMU_FAIL_LIMIT     20

int main(void)
{
	const struct device *const mpu = DEVICE_DT_GET(DT_ALIAS(imu));
	const struct device *const sonar = DEVICE_DT_GET(DT_ALIAS(sonar));
	bool sonar_ready;
	bool imu_ok;
	unsigned int imu_fails = 0;
	int64_t imu_next_retry = 0;
	bool sos_active = false;
	int64_t sos_since = 0;
	unsigned int tick = 0;
	double ax = 0.0, ay = 0.0, az = 0.0;
	double gx = 0.0, gy = 0.0, gz = 0.0;

	imu_ok = device_is_ready(mpu);
	if (!imu_ok) {
		printf("MPU-6050 not ready (check wiring: SDA=GPIO1, SCL=GPIO2)"
		       " -- retrying every %d ms\n", IMU_RETRY_MS);
	}

	sonar_ready = device_is_ready(sonar);
	if (!sonar_ready) {
		printf("HC-SR04 not ready (check wiring: TRIG=GPIO3, ECHO=GPIO4)\n");
	}

	if (obstacle_alert_init() != 0) {
		printf("Buzzer GPIO init failed (GPIO21)\n");
	}

	fall_detection_init();
	/* sos_report_init() brings up settings, so it must precede anything
	 * that reads persisted state. */
	sos_report_init();
	wifi_net_init();
	/* GNSS takes ~35s to a cold fix and never gets one indoors, so start it
	 * at boot rather than when a fall happens. */
	gnss_init();

	if (imu_ok) {
		printf("MPU-6050 found, fall detection armed\n");
	}

	while (1) {
		if (!imu_ok) {
			/* Re-run the sensor's init periodically so a reseated
			 * connector recovers without a reboot. */
			if (k_uptime_get() >= imu_next_retry) {
				imu_next_retry = k_uptime_get() + IMU_RETRY_MS;
				(void)device_init(mpu);
				if (device_is_ready(mpu)) {
					imu_ok = true;
					imu_fails = 0;
					fall_detection_init();
					printf("MPU-6050 back online, fall detection armed\n");
				}
			}
		} else {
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
				imu_fails = 0;
				ax = sensor_value_to_double(&accel[0]);
				ay = sensor_value_to_double(&accel[1]);
				az = sensor_value_to_double(&accel[2]);
				gx = sensor_value_to_double(&gyro[0]);
				gy = sensor_value_to_double(&gyro[1]);
				gz = sensor_value_to_double(&gyro[2]);

				/* Detector works in g, sensor API reports m/s^2 */
				fall_detection_update(ax / ACCEL_G, ay / ACCEL_G, az / ACCEL_G);

				if (!sos_active && fall_detection_get_status()) {
					sos_active = true;
					sos_since = k_uptime_get();
					printf("SOS: fall detected!\n");
					sos_report_trigger();
					obstacle_alert_mute();
				}
			} else if (++imu_fails >= IMU_FAIL_LIMIT) {
				/* Lost the sensor mid-run -- drop back to retrying
				 * instead of spinning on a dead bus. */
				imu_ok = false;
				imu_next_retry = k_uptime_get() + IMU_RETRY_MS;
				printf("MPU-6050 stopped responding (%d failures) -- retrying\n",
				       IMU_FAIL_LIMIT);
			}
		}

		/* The SOS hold must expire even if the IMU died right after the
		 * fall (a hard impact can knock the connector loose) -- otherwise
		 * sos_active would latch and mute the beeper forever. */
		if (sos_active && (k_uptime_get() - sos_since) >= SOS_HOLD_MS) {
			sos_active = false;
			fall_detection_reset();
			printf("SOS cleared, back to normal operation\n");
		}

		/* Obstacle alert is independent of the IMU, so it keeps running
		 * even while the IMU is offline. Muted while an SOS is active. */
		if ((++tick % REPORT_EVERY) == 0) {
			double dist_cm = -1.0;

			if (sonar_ready) {
				struct sensor_value dist;

				if (sensor_sample_fetch(sonar) == 0 &&
				    sensor_channel_get(sonar, SENSOR_CHAN_DISTANCE,
						       &dist) == 0) {
					dist_cm = sensor_value_to_double(&dist) * 100.0;
				}
				/* dist_cm stays -1 on no echo: out of range
				 * (>~1.7 m) or nothing ahead */
				if (!sos_active) {
					obstacle_alert_set_distance(dist_cm);
				}
			}

			if (IS_ENABLED(CONFIG_CANE_TELEMETRY_LOG)) {
				printf("accel [m/s^2]: x=%7.3f y=%7.3f z=%7.3f | "
				       "gyro [rad/s]: x=%7.3f y=%7.3f z=%7.3f | "
				       "dist=%.1fcm | imu=%s | wifi=%s | %s\n",
				       ax, ay, az, gx, gy, gz, dist_cm,
				       imu_ok ? "ok" : "OFFLINE",
				       wifi_net_is_connected() ? "up" : "down",
				       fall_detection_state_to_string(
					       fall_detection_get_state()));
			}
		}

		obstacle_alert_tick();
		k_sleep(K_MSEC(SAMPLE_PERIOD_MS));
	}

	return 0;
}
