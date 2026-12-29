// SPDX-License-Identifier: GPL-2.0-only
/*
 * Innioasis Y1/Y2 Built-in Apple iPod 5.5G SCSI INQUIRY EVPD Handler
 *
 * Serves Apple iPod 5.5G SCSI INQUIRY EVPD pages (0x00, 0xC0, 0xC2..0xFF)
 * containing the SysInfoExtended XML device descriptor required by iTunes
 * (Windows) and Finder/Music.app (macOS) over Linux 6.18 ConfigFS f_mass_storage.
 *
 * Interface (/proc/y1_ipod_vpd, mode 0666):
 *   write "on <serial> <guid>" -> enable iPod VPD spoofing with serial & GUID
 *   write "off"                -> disable iPod VPD spoofing (normal MSC)
 *   read                       -> status string
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include "y1_ipod_sysinfo_5g.h"

#define IPOD_XML_PAGE       0xf8
#define IPOD_XML_FIRST_PAGE 0xc2
#define IPOD_XML_MAX_PAGES  (0x100 - IPOD_XML_FIRST_PAGE)
#define IPOD_XML_MAX_SIZE   (IPOD_XML_PAGE * IPOD_XML_MAX_PAGES)

static DEFINE_MUTEX(g_vpd_lock);
static bool g_vpd_enabled;
static char g_serial[32] = "8K7289LAV9K";
static char g_guid[32]   = "000A270019B48C1F";
static char g_ipod_xml[IPOD_XML_MAX_SIZE + 1];
static int  g_ipod_xml_size;

static void render_ipod_xml_locked(void)
{
	const char *ser = g_serial[0] ? g_serial : "8K7289LAV9K";
	const char *fw  = g_guid[0]   ? g_guid   : "000A270019B48C1F";
	const char *ram = "64";
	const char *t   = ipod_xml_template;
	int n = 0;

	while (*t && n < IPOD_XML_MAX_SIZE) {
		const char *val = NULL;
		if (*t == '@') {
			if (strncmp(t, "@SERIAL@", 8) == 0) {
				val = ser;
				t += 8;
			} else if (strncmp(t, "@GUID@", 6) == 0) {
				val = fw;
				t += 6;
			} else if (strncmp(t, "@RAM@", 5) == 0) {
				val = ram;
				t += 5;
			}
		}
		if (val) {
			while (*val && n < IPOD_XML_MAX_SIZE)
				g_ipod_xml[n++] = *val++;
		} else {
			g_ipod_xml[n++] = *t++;
		}
	}
	g_ipod_xml[n] = '\0';
	g_ipod_xml_size = n;
}

bool y1_ipod_vpd_active(void);
int y1_ipod_vpd_inquiry(const u8 *cmnd, u8 *buf, u32 max_len);

bool y1_ipod_vpd_active(void)
{
	return g_vpd_enabled;
}
EXPORT_SYMBOL_GPL(y1_ipod_vpd_active);

int y1_ipod_vpd_inquiry(const u8 *cmnd, u8 *buf, u32 max_len)
{
	u8 page;
	int pages, n = 0, total;

	if (!g_vpd_enabled)
		return -1;

	if ((cmnd[1] & 1) == 0) {
		static const u8 std_inq[36] = {
			0x00, 0x80, 0x02, 0x02, 0x1f, 0x00, 0x00, 0x00,
			'A','p','p','l','e',' ',' ',' ',
			'i','P','o','d',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',
			'1','.','6','2'
		};
		if (cmnd[2] != 0)
			return -1;
		total = min_t(u32, 36, max_len);
		memcpy(buf, std_inq, total);
		return total;
	}

	page = cmnd[2];
	pages = (g_ipod_xml_size + IPOD_XML_PAGE - 1) / IPOD_XML_PAGE;
	if (pages > IPOD_XML_MAX_PAGES)
		pages = IPOD_XML_MAX_PAGES;

	if (page == 0x00 || page == 0xc0) {
		int i;
		if (page == 0x00) {
			buf[4 + n++] = 0x00;
			buf[4 + n++] = 0x80;
			buf[4 + n++] = 0xc0;
		}
		for (i = 0; i < pages; i++)
			buf[4 + n++] = (u8)(IPOD_XML_FIRST_PAGE + i);
	} else if (page == 0x80) {
		/* SCSI Unit Serial Number VPD page (0x80) required by Windows/iTunes */
		const char *ser = g_serial[0] ? g_serial : "8K7289LAV9K";
		n = min_t(int, strlen(ser), 32);
		memcpy(buf + 4, ser, n);
	} else if (page >= IPOD_XML_FIRST_PAGE && page < IPOD_XML_FIRST_PAGE + pages) {
		int offset = (page - IPOD_XML_FIRST_PAGE) * IPOD_XML_PAGE;
		int rem = g_ipod_xml_size - offset;
		n = (rem < IPOD_XML_PAGE) ? rem : IPOD_XML_PAGE;
		memcpy(buf + 4, g_ipod_xml + offset, n);
	} else {
		return -1;
	}

	buf[0] = 0x00;
	buf[1] = page;
	buf[2] = 0x00;
	buf[3] = (u8)n;

	total = min_t(u32, (u32)(4 + n), max_len);
	return total;
}
EXPORT_SYMBOL_GPL(y1_ipod_vpd_inquiry);

static ssize_t y1_vpd_read(struct file *f, char __user *buf, size_t count, loff_t *ppos)
{
	char tmp[96];
	int len = scnprintf(tmp, sizeof(tmp), "enabled=%d serial=%s guid=%s xml=%d\n",
			    g_vpd_enabled ? 1 : 0, g_serial, g_guid, g_ipod_xml_size);
	return simple_read_from_buffer(buf, count, ppos, tmp, len);
}

static ssize_t y1_vpd_write(struct file *f, const char __user *buf, size_t count, loff_t *ppos)
{
	char kbuf[96];
	char ser[32], fw[32];
	size_t n = min(count, sizeof(kbuf) - 1);

	if (copy_from_user(kbuf, buf, n))
		return -EFAULT;
	kbuf[n] = '\0';

	mutex_lock(&g_vpd_lock);
	if (strncmp(kbuf, "off", 3) == 0 || kbuf[0] == '0') {
		g_vpd_enabled = false;
	} else {
		if (sscanf(kbuf, "on %31s %31s", ser, fw) == 2) {
			strscpy(g_serial, ser, sizeof(g_serial));
			strscpy(g_guid, fw, sizeof(g_guid));
		}
		render_ipod_xml_locked();
		g_vpd_enabled = true;
	}
	mutex_unlock(&g_vpd_lock);
	return count;
}

static const struct proc_ops y1_vpd_fops = {
	.proc_read = y1_vpd_read,
	.proc_write = y1_vpd_write,
};

static int __init y1_ipod_vpd_init(void)
{
	render_ipod_xml_locked();
	proc_create("y1_ipod_vpd", 0666, NULL, &y1_vpd_fops);
	pr_info("y1-ipod-vpd: /proc/y1_ipod_vpd ready (xml=%d bytes)\n", g_ipod_xml_size);
	return 0;
}
late_initcall(y1_ipod_vpd_init);

MODULE_DESCRIPTION("Innioasis Y1 built-in Apple iPod 5.5G SCSI VPD responder");
MODULE_LICENSE("GPL");
