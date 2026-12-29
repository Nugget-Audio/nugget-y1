// SPDX-License-Identifier: GPL-2.0-only
/* Innioasis Y1 (MT6572 + MT6627) firmware loader. */
#include <linux/firmware.h>
#include <linux/module.h>
#include <linux/string.h>
#include "conn.h"

int y2_conn_request_firmware(struct device *dev, const char *name, const struct firmware **fw)
{
	const char *base = strrchr(name, '/');
	char path[96];
	int ret;

	*fw = NULL;
	base = base ? base + 1 : name;

	snprintf(path, sizeof(path), "mediatek/mt6572/%s", base);
	ret = request_firmware(fw, path, dev);
	if (!ret)
		return 0;

	ret = request_firmware(fw, base, dev);
	if (!ret)
		return 0;

	dev_err(dev, "firmware %s (tried %s and %s) failed: %d\n", name, path, base, ret);
	return ret;
}
EXPORT_SYMBOL_GPL(y2_conn_request_firmware);
