#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <stdio.h>
#include <string.h>

#include "ids.h"

LOG_MODULE_REGISTER(ids, LOG_LEVEL_INF);

#define BOOT_KEY "cane/dev/boot"

static uint32_t boot_count;
static atomic_t sequence;

static int boot_count_load(const char *key, size_t len, settings_read_cb read_cb,
			   void *cb_arg)
{
	/* The handler subtree is the whole key, so settings passes an empty
	 * remainder. Anything else is a deeper key that is not ours. */
	if (key != NULL && *key != '\0') {
		return -ENOENT;
	}
	if (len != sizeof(boot_count)) {
		return -EINVAL;
	}
	if (read_cb(cb_arg, &boot_count, sizeof(boot_count)) < 0) {
		return -EIO;
	}
	return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(cane_boot, BOOT_KEY, NULL, boot_count_load, NULL, NULL);

void ids_init(void)
{
	int ret;

	boot_count++;

	ret = settings_save_one(BOOT_KEY, &boot_count, sizeof(boot_count));
	if (ret != 0) {
		/* Not fatal, but identifiers may repeat after a reset, which
		 * would make a replayed batch look like a fresh one. */
		LOG_ERR("Could not persist boot counter (%d) -- identifiers "
			"may collide across reboots", ret);
	}

	LOG_INF("Boot %u", boot_count);
}

uint32_t ids_boot_count(void)
{
	return boot_count;
}

void ids_next(const char *prefix, char *buf, size_t len)
{
	uint32_t seq = (uint32_t)atomic_inc(&sequence);

	/* The device UUID already scopes these server-side -- dedupe is keyed
	 * on (device_id, message_id) -- so a short device tag is enough here
	 * to keep the string readable in logs. */
	(void)snprintf(buf, len, "%s-%.8s-%u-%u", prefix,
		       CONFIG_CANE_DEVICE_UUID, boot_count, seq);
}
