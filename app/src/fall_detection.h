#ifndef FALL_DETECTION_H
#define FALL_DETECTION_H

#include <stdbool.h>

typedef enum
{
	FALL_STATE_IDLE = 0,
	FALL_STATE_FREEFALL,
	FALL_STATE_IMPACT,
	FALL_STATE_MOTIONLESS,
} fall_detection_state_t;

/**
 * @brief Initialize the fall detection module
 */
void fall_detection_init(void);

/**
 * @brief Update fall detection algorithm with new accelerometer readings
 *
 * @param accel_x X-axis acceleration in g
 * @param accel_y Y-axis acceleration in g
 * @param accel_z Z-axis acceleration in g
 */
void fall_detection_update(double accel_x, double accel_y, double accel_z);

/**
 * @brief Get current fall detection status
 *
 * @return true if a fall was detected (latched until fall_detection_reset())
 */
bool fall_detection_get_status(void);

/**
 * @brief Reset fall detection state and clear a latched fall event
 */
void fall_detection_reset(void);

/**
 * @brief Current internal detector state (for debugging/UI)
 */
fall_detection_state_t fall_detection_get_state(void);

/**
 * @brief Convert a detector state enum to a printable string.
 */
const char *fall_detection_state_to_string(fall_detection_state_t state);

#endif /* FALL_DETECTION_H */
