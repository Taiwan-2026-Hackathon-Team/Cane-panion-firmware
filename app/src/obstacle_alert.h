#ifndef OBSTACLE_ALERT_H
#define OBSTACLE_ALERT_H

/**
 * @brief Initialize the buzzer GPIO. Returns 0 on success.
 */
int obstacle_alert_init(void);

/**
 * @brief Report the latest sonar distance. Pass a negative value when
 *        there is no echo (nothing in range) — the buzzer goes silent.
 *
 * @param dist_cm Distance to obstacle in centimeters, or < 0 for none.
 */
void obstacle_alert_set_distance(double dist_cm);

/**
 * @brief Drive the beep pattern; call frequently (every few ms) from the
 *        main loop. Cheap: one GPIO write at most.
 */
void obstacle_alert_tick(void);

/**
 * @brief Force the buzzer off (e.g. while the SOS screen is active).
 */
void obstacle_alert_mute(void);

#endif /* OBSTACLE_ALERT_H */
