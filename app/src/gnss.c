#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/timeutil.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "gnss.h"
#include "wall_clock.h"

LOG_MODULE_REGISTER(gnss, LOG_LEVEL_INF);

#define GNSS_UART DEVICE_DT_GET(DT_NODELABEL(uart1))

#define AT_LINE_MAX 160
#define LINE_QUEUE_DEPTH 8
#define POLL_INTERVAL K_SECONDS(10)
#define REPLY_TIMEOUT K_SECONDS(3)

/* A nominal user-equivalent range error. HDOP is a dimensionless geometry
 * figure, so this only converts it into the metres the API asks for. */
#define UERE_METRES 5.0

static const struct device *const uart = GNSS_UART;

static char rx_line[AT_LINE_MAX];
static size_t rx_len;
K_MSGQ_DEFINE(line_queue, AT_LINE_MAX, LINE_QUEUE_DEPTH, 4);

static struct gnss_fix last_fix;
static bool have_fix;
static struct k_spinlock fix_lock;

static K_THREAD_STACK_DEFINE(gnss_stack, 3072);
static struct k_thread gnss_thread;

/* ---------------------------------------------------------------- UART I/O */

static void uart_isr(const struct device *dev, void *user_data)
{
	ARG_UNUSED(user_data);

	if (!uart_irq_update(dev) || !uart_irq_rx_ready(dev)) {
		return;
	}

	uint8_t byte;

	while (uart_fifo_read(dev, &byte, 1) == 1) {
		if (byte == '\r') {
			continue;
		}
		if (byte == '\n') {
			if (rx_len > 0) {
				rx_line[rx_len] = '\0';
				/* Drop the line rather than block in an ISR if
				 * nothing is draining the queue. */
				(void)k_msgq_put(&line_queue, rx_line, K_NO_WAIT);
				rx_len = 0;
			}
			continue;
		}
		if (rx_len < sizeof(rx_line) - 1) {
			rx_line[rx_len++] = (char)byte;
		}
	}
}

static void at_send(const char *command)
{
	LOG_DBG("> %s", command);

	for (const char *p = command; *p != '\0'; p++) {
		uart_poll_out(uart, *p);
	}
	uart_poll_out(uart, '\r');
	uart_poll_out(uart, '\n');
}

/* Wait for a line containing @p needle, discarding others. Returns 0 and fills
 * @p out when found. */
static int at_wait_for(const char *needle, char *out, size_t out_len,
		       k_timeout_t timeout)
{
	int64_t deadline = k_uptime_get() + k_ticks_to_ms_floor64(timeout.ticks);

	while (k_uptime_get() < deadline) {
		char line[AT_LINE_MAX];

		if (k_msgq_get(&line_queue, line, K_MSEC(250)) != 0) {
			continue;
		}

		LOG_DBG("< %s", line);

		if (strstr(line, needle) != NULL) {
			if (out != NULL) {
				strncpy(out, line, out_len - 1);
				out[out_len - 1] = '\0';
			}
			return 0;
		}
		if (strstr(line, "ERROR") != NULL) {
			return -EIO;
		}
	}
	return -ETIMEDOUT;
}

/* ---------------------------------------------------------------- parsing */

/* Return a pointer to comma-separated field @p index, or NULL. Empty fields
 * are reported as NULL, which is how a no-fix reply presents itself. */
static const char *field_at(const char *csv, int index)
{
	const char *p = csv;

	for (int i = 0; i < index; i++) {
		p = strchr(p, ',');
		if (p == NULL) {
			return NULL;
		}
		p++;
	}
	if (*p == ',' || *p == '\0') {
		return NULL;
	}
	return p;
}

static int field_int(const char *csv, int index)
{
	const char *field = field_at(csv, index);

	return (field != NULL) ? atoi(field) : 0;
}

static double field_double(const char *csv, int index, bool *ok)
{
	const char *field = field_at(csv, index);

	if (field == NULL) {
		*ok = false;
		return 0.0;
	}
	*ok = true;
	return strtod(field, NULL);
}

/*
 * Parse a +CGNSSINFO reply. Field order (SIM7670/A7670):
 *
 *   0 mode          1 GPS SVs     2 GLONASS SVs  3 BEIDOU SVs  4 GALILEO SVs
 *   5 latitude      6 N/S         7 longitude    8 E/W
 *   9 date ddmmyy  10 UTC hhmmss.s
 *  11 altitude     12 speed      13 course
 *  14 PDOP         15 HDOP       16 VDOP
 *
 * With no fix every field is empty: "+CGNSSINFO: ,,,,,,,,".
 *
 * Latitude and longitude are DECIMAL DEGREES on this part, not the
 * ddmm.mmmmmm that some SIMCom modules emit. The distinction matters -- it is
 * the difference between the right street and the open sea -- so it was pinned
 * down against a real reading taken from this board: 24.986935 N, 121.542230 E.
 * Read as decimal degrees that is northern Taiwan, which is where the board
 * was. Read as ddmm.mmmmmm it would be 24.016 N, i.e. several hundred km out
 * in the Philippine Sea. Still worth re-checking against raw AT output the
 * first time a fix is used in anger; the raw line is logged at debug level.
 */
static bool parse_cgnssinfo(const char *line, struct gnss_fix *out)
{
	const char *csv = strchr(line, ':');
	bool ok;
	double latitude, longitude, hdop;
	const char *hemisphere;

	if (csv == NULL) {
		return false;
	}
	csv++;
	while (*csv == ' ') {
		csv++;
	}

	latitude = field_double(csv, 5, &ok);
	if (!ok) {
		return false; /* no fix yet */
	}
	longitude = field_double(csv, 7, &ok);
	if (!ok) {
		return false;
	}

	hemisphere = field_at(csv, 6);
	if (hemisphere != NULL && (*hemisphere == 'S' || *hemisphere == 's')) {
		latitude = -latitude;
	}
	hemisphere = field_at(csv, 8);
	if (hemisphere != NULL && (*hemisphere == 'W' || *hemisphere == 'w')) {
		longitude = -longitude;
	}

	if (latitude < -90.0 || latitude > 90.0 ||
	    longitude < -180.0 || longitude > 180.0) {
		LOG_WRN("Discarding out-of-range fix %.6f, %.6f",
			latitude, longitude);
		return false;
	}

	hdop = field_double(csv, 15, &ok);

	out->latitude = latitude;
	out->longitude = longitude;
	out->hdop = ok ? hdop : 0.0;
	out->satellites = field_int(csv, 1) + field_int(csv, 2) +
			  field_int(csv, 3) + field_int(csv, 4);
	out->uptime_ms = k_uptime_get();
	return true;
}

/* The receiver also gives us UTC, which is the only wall clock available
 * before the server is first reached. */
static void adopt_gnss_time(const char *line)
{
	const char *csv = strchr(line, ':');
	const char *date_field;
	const char *time_field;
	struct tm tm_utc = { 0 };
	int day, month, year, hour, minute, second;

	if (csv == NULL || wall_clock_is_valid()) {
		return;
	}
	csv++;

	date_field = field_at(csv, 9);
	time_field = field_at(csv, 10);
	if (date_field == NULL || time_field == NULL) {
		return;
	}

	if (sscanf(date_field, "%2d%2d%2d", &day, &month, &year) != 3) {
		return;
	}
	if (sscanf(time_field, "%2d%2d%2d", &hour, &minute, &second) != 3) {
		return;
	}

	tm_utc.tm_year = 2000 + year - 1900;
	tm_utc.tm_mon = month - 1;
	tm_utc.tm_mday = day;
	tm_utc.tm_hour = hour;
	tm_utc.tm_min = minute;
	tm_utc.tm_sec = second;

	wall_clock_set((int64_t)timeutil_timegm64(&tm_utc) * 1000);
}

/* ----------------------------------------------------------------- worker */

static void gnss_power_on(void)
{
	/* Nudge the modem until it answers -- it may still be booting, and it
	 * echoes nothing useful until then. */
	for (int attempt = 0; attempt < 10; attempt++) {
		at_send("AT");
		if (at_wait_for("OK", NULL, 0, K_SECONDS(1)) == 0) {
			break;
		}
	}

	at_send("ATE0");
	(void)at_wait_for("OK", NULL, 0, K_SECONDS(1));

	/* GNSS power does not survive a reset, so this is needed every boot. */
	at_send("AT+CGNSSPWR=1");
	if (at_wait_for("OK", NULL, 0, K_SECONDS(5)) != 0) {
		LOG_WRN("AT+CGNSSPWR=1 not acknowledged; will poll anyway");
	}

	/* The receiver reports READY once it has actually powered up. Missing
	 * it is not fatal, only slower to first fix. */
	(void)at_wait_for("+CGNSSPWR: READY", NULL, 0, K_SECONDS(15));
	LOG_INF("GNSS powered on");
}

static void gnss_worker(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	gnss_power_on();

	while (1) {
		char line[AT_LINE_MAX];

		at_send("AT+CGNSSINFO");

		if (at_wait_for("+CGNSSINFO:", line, sizeof(line),
				REPLY_TIMEOUT) == 0) {
			struct gnss_fix fix;

			if (parse_cgnssinfo(line, &fix)) {
				k_spinlock_key_t key = k_spin_lock(&fix_lock);
				bool first = !have_fix;

				last_fix = fix;
				have_fix = true;
				k_spin_unlock(&fix_lock, key);

				adopt_gnss_time(line);

				if (first) {
					LOG_INF("First fix: %.6f, %.6f "
						"(%d sats, HDOP %.1f)",
						fix.latitude, fix.longitude,
						fix.satellites, fix.hdop);
				}
			}
		}

		k_sleep(POLL_INTERVAL);
	}
}

void gnss_init(void)
{
	if (!device_is_ready(uart)) {
		LOG_ERR("uart1 not ready -- no GNSS. Location will be omitted "
			"from reports.");
		return;
	}

	uart_irq_callback_user_data_set(uart, uart_isr, NULL);
	uart_irq_rx_enable(uart);

	k_thread_create(&gnss_thread, gnss_stack, K_THREAD_STACK_SIZEOF(gnss_stack),
			gnss_worker, NULL, NULL, NULL,
			K_PRIO_PREEMPT(11), 0, K_NO_WAIT);
	k_thread_name_set(&gnss_thread, "gnss");
}

bool gnss_get_fix(struct gnss_fix *out, int64_t max_age_ms)
{
	k_spinlock_key_t key = k_spin_lock(&fix_lock);
	bool valid = have_fix;
	struct gnss_fix copy = last_fix;

	k_spin_unlock(&fix_lock, key);

	if (!valid) {
		return false;
	}
	if (max_age_ms > 0 && k_uptime_get() - copy.uptime_ms > max_age_ms) {
		return false;
	}

	*out = copy;
	return true;
}

double gnss_hdop_to_accuracy_m(double hdop)
{
	if (hdop <= 0.0) {
		/* Unknown geometry: report something deliberately pessimistic
		 * rather than zero, which would claim perfect accuracy. */
		return 50.0;
	}
	return hdop * UERE_METRES;
}
