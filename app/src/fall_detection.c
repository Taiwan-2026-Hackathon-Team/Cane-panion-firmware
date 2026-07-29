/*
 * Fall detection state machine ported from rftag_firmware
 * (app/src/hw/sensors/fall_detection.c), with the same detection
 * thresholds and timing. Settings persistence, diagnostics and the
 * event-bus hookup were dropped; the fall flag latches here until
 * fall_detection_reset() is called.
 *
 * State machine: IDLE -> FREEFALL -> IMPACT -> MOTIONLESS -> fall.
 * Tuned for 25-100 Hz accelerometer polling.
 *
 * DIFFERENCE FROM RFTAG: rftag feeds this the output of a Fusion AHRS
 * (FusionAhrsGetEarthAcceleration) -- earth-frame acceleration with gravity
 * already removed, so at rest it reads 0g and free fall reads -1g on Z.
 * That is why rftag detects free fall as -avg(z) > threshold.
 *
 * Here the MPU-6050 is read directly, so the input still contains gravity:
 * at rest the magnitude is ~1g and free fall drives it toward 0g. The
 * free-fall gate is therefore on total magnitude falling BELOW the
 * threshold. The impact and motionless gates already worked on magnitude
 * and are unchanged. If the AHRS is added later (for orientation), this
 * gate has to move back to the earth-frame Z form.
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <math.h>
#include <string.h>

#include "fall_detection.h"

/* DBG during bring-up: logs every state transition, which is otherwise
 * invisible because main() only prints at ~8 Hz while the detector runs at
 * ~80 Hz. Drop back to LOG_LEVEL_INF once the drop test passes. */
LOG_MODULE_REGISTER(fall_detection, LOG_LEVEL_DBG);

#define FALL_FILTER_MAX_WINDOW 20
#define FALL_MOTIONLESS_DELTA_G 0.08f

/* Detection values copied from rftag_firmware rftag_settings_repo.h */
#define FALL_FREEFALL_THRESHOLD_G   0.65f /* Catch partial unloading during shorter demo throws */
#define FALL_IMPACT_THRESHOLD_G     1.35f /* Lower impact gate for thrown-device landings */
#define FALL_MOTIONLESS_THRESHOLD_G 1.10f /* Slightly tighter post-impact stillness band */
#define FALL_JERK_THRESHOLD_G       0.50f /* Require a sharper impact edge so only harder impacts qualify */
#define FALL_FREEFALL_SAMPLES       10
#define FALL_IMPACT_SAMPLES         1     /* Single-sample impact entry at 100 Hz */
#define FALL_MOTIONLESS_SAMPLES     8
#define FALL_IMPACT_MAX_MS          1400U
#define FALL_SETTLE_MS              300U
#define FALL_MOTIONLESS_MS          2000U
#define FALL_FILTER_WINDOW          1     /* Disable smoothing to preserve short impact peaks */

typedef struct {
	float sum;
	float *buffer;
	uint8_t idx;
	uint8_t count;
	uint8_t size;
} average_filter_state_t;

static float average_filter_buffer(average_filter_state_t *filter, float sample)
{
	filter->sum -= filter->buffer[filter->idx];
	filter->buffer[filter->idx] = sample;
	filter->sum += sample;

	filter->idx = (uint8_t)((filter->idx + 1) % filter->size);
	if (filter->count < filter->size) {
		filter->count++;
	}
	return filter->sum / (float)filter->count;
}

static void average_filter_state_init(average_filter_state_t *filter, float *buffer, uint8_t size)
{
	memset(filter, 0, sizeof(average_filter_state_t));
	filter->buffer = buffer;
	filter->size = size;
	memset(filter->buffer, 0, size * sizeof(float));
}

static fall_detection_state_t current_state = FALL_STATE_IDLE;
static uint32_t freefall_start_time;
static uint32_t impact_start_time;
static uint32_t motionless_start_time;
static uint16_t freefall_counter;
static uint16_t impact_counter;
static uint16_t motionless_counter;
static bool fall_detected;

static float prev_filtered_mag = 1.0f;
static bool prev_accel_initialized;
static float prev_accel_x;
static float prev_accel_y;
static float prev_accel_z;

static average_filter_state_t average_filter_mag;
static float magnitude_buffer[FALL_FILTER_MAX_WINDOW];

const char *fall_detection_state_to_string(fall_detection_state_t state)
{
	switch (state) {
	case FALL_STATE_IDLE:
		return "IDLE";
	case FALL_STATE_FREEFALL:
		return "FREEFALL";
	case FALL_STATE_IMPACT:
		return "IMPACT";
	case FALL_STATE_MOTIONLESS:
		return "MOTIONLESS";
	default:
		return "UNKNOWN";
	}
}

static float calculate_magnitude(float x, float y, float z)
{
	return sqrtf((x * x) + (y * y) + (z * z));
}

static float calculate_vector_delta(float x, float y, float z)
{
	if (!prev_accel_initialized) {
		return 0.0f;
	}

	const float dx = x - prev_accel_x;
	const float dy = y - prev_accel_y;
	const float dz = z - prev_accel_z;

	return sqrtf((dx * dx) + (dy * dy) + (dz * dz));
}

static void store_previous_accel(float x, float y, float z)
{
	prev_accel_x = x;
	prev_accel_y = y;
	prev_accel_z = z;
	prev_accel_initialized = true;
}

/* Unlike rftag, a detected fall stays latched across this reset; only
 * fall_detection_reset() clears it. */
static void reset_state(const char *reason, float mag)
{
	if (reason != NULL) {
		LOG_DBG("Fall detection reset to IDLE: %s (mag=%.2f)", reason, (double)mag);
	}
	current_state = FALL_STATE_IDLE;
	freefall_counter = 0;
	impact_counter = 0;
	motionless_counter = 0;
	freefall_start_time = 0;
	impact_start_time = 0;
	motionless_start_time = 0;
}

void fall_detection_init(void)
{
	average_filter_state_init(&average_filter_mag, magnitude_buffer, FALL_FILTER_WINDOW);
	/* 1g: the resting magnitude, so the first jerk sample is ~0 */
	prev_filtered_mag = 1.0f;
	prev_accel_initialized = false;
	fall_detected = false;
	reset_state(NULL, 0.0f);
}

void fall_detection_update(double accel_x, double accel_y, double accel_z)
{
	const uint32_t now = k_uptime_get_32();

	const float raw_mag = calculate_magnitude(accel_x, accel_y, accel_z);
	const float filtered_mag = average_filter_buffer(&average_filter_mag, raw_mag);
	const float jerk_g = fabsf(filtered_mag - prev_filtered_mag);
	const float accel_delta_g = calculate_vector_delta(accel_x, accel_y, accel_z);

	prev_filtered_mag = filtered_mag;
	store_previous_accel(accel_x, accel_y, accel_z);

	switch (current_state) {
	case FALL_STATE_IDLE:
		/* Going weightless: total magnitude collapses toward 0g. */
		if (filtered_mag < FALL_FREEFALL_THRESHOLD_G) {
			freefall_counter++;
			if (freefall_counter >= FALL_FREEFALL_SAMPLES) {
				current_state = FALL_STATE_FREEFALL;
				freefall_start_time = now;
				impact_counter = 0;
				LOG_DBG("IDLE->FREEFALL: mag=%.2fg < thresh=%.2fg",
					(double)filtered_mag,
					(double)FALL_FREEFALL_THRESHOLD_G);
			}
		} else {
			freefall_counter = 0;
		}
		break;

	case FALL_STATE_FREEFALL:
		if ((now - freefall_start_time) > FALL_IMPACT_MAX_MS) {
			reset_state("freefall timeout", filtered_mag);
			break;
		}

		if ((filtered_mag > FALL_IMPACT_THRESHOLD_G) && (jerk_g >= FALL_JERK_THRESHOLD_G)) {
			impact_counter++;
			if (impact_counter >= FALL_IMPACT_SAMPLES) {
				current_state = FALL_STATE_IMPACT;
				impact_start_time = now;
				motionless_counter = 0;
				LOG_DBG("FREEFALL->IMPACT: mag=%.2fg > thresh=%.2fg, jerk=%.2fg",
					(double)filtered_mag,
					(double)FALL_IMPACT_THRESHOLD_G, (double)jerk_g);
			}
		} else {
			impact_counter = 0;
		}
		break;

	case FALL_STATE_IMPACT:
		if ((now - impact_start_time) < FALL_SETTLE_MS) {
			break;
		}

		if ((now - impact_start_time) > FALL_IMPACT_MAX_MS) {
			reset_state("movement after impact", filtered_mag);
			break;
		}

		if ((filtered_mag < FALL_MOTIONLESS_THRESHOLD_G) &&
		    (accel_delta_g <= FALL_MOTIONLESS_DELTA_G)) {
			motionless_counter++;
			if (motionless_counter >= FALL_MOTIONLESS_SAMPLES) {
				current_state = FALL_STATE_MOTIONLESS;
				motionless_start_time = now;
				LOG_DBG("IMPACT->MOTIONLESS: mag=%.2fg < thresh=%.2fg, delta=%.2fg",
					(double)filtered_mag,
					(double)FALL_MOTIONLESS_THRESHOLD_G,
					(double)accel_delta_g);
			}
		} else {
			motionless_counter = 0;
		}
		break;

	case FALL_STATE_MOTIONLESS:
		if ((filtered_mag > FALL_MOTIONLESS_THRESHOLD_G) ||
		    (accel_delta_g > FALL_MOTIONLESS_DELTA_G)) {
			reset_state("movement during motionless", filtered_mag);
			break;
		}

		if ((now - motionless_start_time) >= FALL_MOTIONLESS_MS) {
			fall_detected = true;
			LOG_INF("FALL DETECTED: motionless for %ums, mag=%.2fg",
				FALL_MOTIONLESS_MS, (double)filtered_mag);
			reset_state(NULL, 0.0f);
		}
		break;
	}
}

bool fall_detection_get_status(void)
{
	return fall_detected;
}

fall_detection_state_t fall_detection_get_state(void)
{
	return current_state;
}

void fall_detection_reset(void)
{
	fall_detected = false;
	reset_state(NULL, 0.0f);
}
