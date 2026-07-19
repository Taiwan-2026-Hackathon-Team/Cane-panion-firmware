#ifndef SOS_REPORT_H
#define SOS_REPORT_H

/**
 * @brief Initialize the SOS reporting worker.
 */
void sos_report_init(void);

/**
 * @brief Queue an SOS fall report to be POSTed to the configured server.
 *        Non-blocking; the HTTP request runs on a dedicated work queue.
 */
void sos_report_trigger(void);

#endif /* SOS_REPORT_H */
