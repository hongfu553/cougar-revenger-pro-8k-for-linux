// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * HID driver for the COUGAR Revenger Pro 8K wireless mouse (2.4 GHz dongle,
 * USB 3554:f517): exposes the mouse battery as a power_supply device.
 *
 * Protocol (reverse engineered from COUGAR UIX HIDUsb.dll, see PROTOCOL.md):
 *   - Vendor interface (input1) carries Report ID 0x08, 16 bytes, in + out.
 *   - Request : 08 <cmd> 00 .. 00 <cksum>     (17 bytes incl. report ID)
 *   - Reply   : 08 <cmd> .. .. .. <len> <payload..> <cksum>
 *   - cksum   = 0x55 - sum(bytes[0..15])  (8-bit)
 *   - cmd 0x03: online   -> payload[0] != 0 when the mouse is linked
 *   - cmd 0x04: battery  -> [6] percent, [7] charging, [8..9] mV (big endian)
 *   - cmd 0x0a: unsolicited status event (sent e.g. on charger plug/unplug)
 *
 * hid-generic steps aside for every interface matching our VID:PID, so this
 * driver has to bind all three. The mouse/keyboard interfaces are started with
 * HID_CONNECT_DEFAULT and otherwise left untouched: only the vendor control
 * interface gets the battery logic.
 */

#include <linux/completion.h>
#include <linux/device.h>
#include <linux/hid.h>
#include <linux/jiffies.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/power_supply.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/timekeeping.h>
#include <linux/workqueue.h>

#define USB_VENDOR_ID_COMPX			0x3554
#define USB_DEVICE_ID_COUGAR_REVENGER_PRO_8K	0xf517

#define CRV_REPORT_ID		0x08
#define CRV_REPORT_LEN		17	/* report ID + 16 data bytes */
#define CRV_CMD_ONLINE		0x03
#define CRV_CMD_BATTERY		0x04
#define CRV_CMD_EVENT		0x0a

#define CRV_REPLY_TIMEOUT_MS	300
#define CRV_ATTEMPTS		2
#define CRV_EVENT_DELAY_MS	500
#define CRV_MIN_POLL_S		5U
#define CRV_MAX_POLL_S		3600U

static unsigned int poll_interval = 30;
module_param(poll_interval, uint, 0644);
MODULE_PARM_DESC(poll_interval, "Battery poll interval in seconds (default 30, 5-3600)");

/*
 * The mouse derives its percentage from cell voltage, so plugging in the
 * charger makes it jump up and unplugging makes it fall back at once. Smooth
 * it: the reported value follows the raw one by at most CRV_SMOOTH_PCT_PER_MIN.
 * Moves in the "wrong" direction (up on battery, down while charging) are held
 * back for CRV_SMOOTH_HOLD_S after a charger change and ignored while small.
 * After a gap in the readings (mouse off or asleep, system suspended) the raw
 * value is taken as is, since the mouse may have been charged meanwhile.
 */
static bool smooth = true;
module_param(smooth, bool, 0644);
MODULE_PARM_DESC(smooth, "Smooth the reported battery percentage (default Y)");

#define CRV_SMOOTH_PCT_PER_MIN	1
#define CRV_SMOOTH_HOLD_S	600
#define CRV_SMOOTH_JITTER_PCT	3
#define CRV_SMOOTH_GAP_S	300

struct crv_device {
	struct hid_device *hdev;
	struct power_supply *battery;
	struct power_supply_desc battery_desc;
	struct delayed_work poll_work;
	struct mutex io_lock;		/* one request in flight at a time */
	struct completion reply_done;
	u8 *txbuf;			/* kmalloc'ed, DMA safe */

	spinlock_t lock;		/* protects everything below */
	u8 pending_cmd;
	u8 reply[CRV_REPORT_LEN];
	bool removed;
	bool online;
	bool have_data;
	bool charging;
	u8 capacity;			/* reported (smoothed) percent */
	/* CLOCK_BOOTTIME seconds, so time spent in system suspend counts */
	time64_t last_read;		/* last successful battery reading */
	time64_t smooth_since;		/* capacity last moved or was held */
	time64_t charger_since;		/* charging last changed */
	u16 voltage_mv;
};

static const enum power_supply_property crv_battery_props[] = {
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_SCOPE,
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_MANUFACTURER,
};

static u8 crv_checksum(const u8 *buf)
{
	u8 sum = 0x55;
	int i;

	for (i = 0; i < CRV_REPORT_LEN - 1; i++)
		sum -= buf[i];
	return sum;
}

/* Send one command and wait for its reply. Caller holds io_lock. */
static int crv_query(struct crv_device *crv, u8 cmd, u8 *reply)
{
	unsigned long flags;
	unsigned long left;
	int attempt, ret = -ETIMEDOUT;

	for (attempt = 0; attempt < CRV_ATTEMPTS; attempt++) {
		memset(crv->txbuf, 0, CRV_REPORT_LEN);
		crv->txbuf[0] = CRV_REPORT_ID;
		crv->txbuf[1] = cmd;
		crv->txbuf[CRV_REPORT_LEN - 1] = crv_checksum(crv->txbuf);

		spin_lock_irqsave(&crv->lock, flags);
		crv->pending_cmd = cmd;
		reinit_completion(&crv->reply_done);
		spin_unlock_irqrestore(&crv->lock, flags);

		/* The Windows tool uses the interrupt OUT pipe (WriteFile). */
		ret = hid_hw_output_report(crv->hdev, crv->txbuf, CRV_REPORT_LEN);
		if (ret == -ENOSYS)
			ret = hid_hw_raw_request(crv->hdev, CRV_REPORT_ID,
						 crv->txbuf, CRV_REPORT_LEN,
						 HID_OUTPUT_REPORT,
						 HID_REQ_SET_REPORT);
		if (ret < 0) {
			hid_dbg(crv->hdev, "send cmd 0x%02x failed: %d\n", cmd, ret);
			continue;
		}

		left = wait_for_completion_timeout(&crv->reply_done,
						   msecs_to_jiffies(CRV_REPLY_TIMEOUT_MS));
		if (left) {
			spin_lock_irqsave(&crv->lock, flags);
			memcpy(reply, crv->reply, CRV_REPORT_LEN);
			spin_unlock_irqrestore(&crv->lock, flags);
			return 0;
		}
		ret = -ETIMEDOUT;
	}

	spin_lock_irqsave(&crv->lock, flags);
	crv->pending_cmd = 0;
	spin_unlock_irqrestore(&crv->lock, flags);
	return ret;
}

static unsigned int crv_poll_seconds(void)
{
	return clamp(READ_ONCE(poll_interval), CRV_MIN_POLL_S, CRV_MAX_POLL_S);
}

/*
 * Next reported percent for a new raw reading. Must run before crv->charging
 * is updated. Caller holds crv->lock.
 */
static u8 crv_smooth(struct crv_device *crv, u8 raw, bool charging, time64_t now)
{
	time64_t gap = max(CRV_SMOOTH_GAP_S, 2 * crv_poll_seconds());
	int cur = crv->capacity;
	int diff = abs(raw - cur);
	bool stale = !crv->have_data || now - crv->last_read > gap;
	int step;

	crv->last_read = now;
	if (stale || charging != crv->charging) {
		crv->charger_since = now;
		crv->smooth_since = now;
	}
	if (stale || !smooth || !diff) {
		crv->smooth_since = now;
		return raw;
	}

	if ((raw > cur) != charging &&
	    (diff <= CRV_SMOOTH_JITTER_PCT ||
	     now - crv->charger_since < CRV_SMOOTH_HOLD_S)) {
		/* Do not save up movement while holding. */
		crv->smooth_since = now;
		return cur;
	}

	/* The gap check above keeps this difference small. */
	step = (int)(now - crv->smooth_since) * CRV_SMOOTH_PCT_PER_MIN / 60;
	if (!step)
		return cur;

	crv->smooth_since = now;
	step = min(step, diff);
	return raw > cur ? cur + step : cur - step;
}

static void crv_poll_work(struct work_struct *work)
{
	struct crv_device *crv = container_of(to_delayed_work(work),
					      struct crv_device, poll_work);
	u8 reply[CRV_REPORT_LEN];
	bool online = false, got_batt = false, changed;
	bool charging = false;
	u8 capacity = 0;
	u16 mv = 0;
	unsigned long flags;

	mutex_lock(&crv->io_lock);
	if (!crv_query(crv, CRV_CMD_ONLINE, reply) && reply[6]) {
		online = true;
		if (!crv_query(crv, CRV_CMD_BATTERY, reply)) {
			got_batt = true;
			capacity = min_t(u8, reply[6], 100);
			charging = reply[7] != 0;
			mv = (reply[8] << 8) | reply[9];
		}
	}
	mutex_unlock(&crv->io_lock);

	/* A sleeping/powered-off mouse answers "offline" and ignores 0x04. */
	online = online && got_batt;

	spin_lock_irqsave(&crv->lock, flags);
	changed = crv->online != online;
	crv->online = online;
	if (got_batt) {
		capacity = crv_smooth(crv, capacity, charging,
				      ktime_get_boottime_seconds());
		changed |= !crv->have_data || crv->capacity != capacity ||
			   crv->charging != charging;
		crv->have_data = true;
		crv->capacity = capacity;
		crv->charging = charging;
		crv->voltage_mv = mv;
	}
	if (!crv->removed)
		queue_delayed_work(system_freezable_wq, &crv->poll_work,
				   msecs_to_jiffies(1000 * crv_poll_seconds()));
	spin_unlock_irqrestore(&crv->lock, flags);

	if (changed)
		power_supply_changed(crv->battery);
}

static int crv_raw_event(struct hid_device *hdev, struct hid_report *report,
			 u8 *data, int size)
{
	struct crv_device *crv = hid_get_drvdata(hdev);
	unsigned long flags;

	if (!crv || size < CRV_REPORT_LEN || data[0] != CRV_REPORT_ID)
		return 0;
	if (crv_checksum(data) != data[CRV_REPORT_LEN - 1])
		return 0;

	spin_lock_irqsave(&crv->lock, flags);
	if (data[1] == CRV_CMD_EVENT) {
		/* Status changed (charger, wake-up...): refresh soon. */
		if (!crv->removed)
			mod_delayed_work(system_freezable_wq, &crv->poll_work,
					 msecs_to_jiffies(CRV_EVENT_DELAY_MS));
	} else if (crv->pending_cmd && data[1] == crv->pending_cmd) {
		memcpy(crv->reply, data, CRV_REPORT_LEN);
		crv->pending_cmd = 0;
		complete(&crv->reply_done);
	}
	spin_unlock_irqrestore(&crv->lock, flags);

	return 0;	/* let hidraw/hid-input see the report too */
}

static int crv_battery_get_property(struct power_supply *psy,
				    enum power_supply_property psp,
				    union power_supply_propval *val)
{
	struct crv_device *crv = power_supply_get_drvdata(psy);
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&crv->lock, flags);
	switch (psp) {
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = crv->online;
		break;
	case POWER_SUPPLY_PROP_STATUS:
		if (!crv->online)
			val->intval = POWER_SUPPLY_STATUS_UNKNOWN;
		else if (crv->charging)
			val->intval = crv->capacity >= 100 ?
				POWER_SUPPLY_STATUS_FULL :
				POWER_SUPPLY_STATUS_CHARGING;
		else
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
		break;
	/*
	 * Never fail these reads: upower probes "capacity" once when it first
	 * sees the device and ignores it for good if the read fails (e.g. the
	 * mouse was asleep at boot). Report 0 with present=0 until real data
	 * arrives; upower then shows the battery as missing/unknown.
	 */
	case POWER_SUPPLY_PROP_CAPACITY:
		val->intval = crv->have_data ? crv->capacity : 0;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = crv->have_data ? crv->voltage_mv * 1000 : 0;	/* uV */
		break;
	case POWER_SUPPLY_PROP_SCOPE:
		val->intval = POWER_SUPPLY_SCOPE_DEVICE;
		break;
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = "Revenger Pro 8K";
		break;
	case POWER_SUPPLY_PROP_MANUFACTURER:
		val->strval = "COUGAR";
		break;
	default:
		ret = -EINVAL;
		break;
	}
	spin_unlock_irqrestore(&crv->lock, flags);

	return ret;
}

static bool crv_is_control_interface(struct hid_device *hdev)
{
	struct hid_report_enum *out = &hdev->report_enum[HID_OUTPUT_REPORT];
	struct hid_report *report = out->report_id_hash[CRV_REPORT_ID];

	/* Vendor collection: report 0x08, one field of 16 bytes. */
	return report && report->maxfield >= 1 &&
	       report->field[0]->report_size == 8 &&
	       report->field[0]->report_count == CRV_REPORT_LEN - 1;
}

static int crv_probe(struct hid_device *hdev, const struct hid_device_id *id)
{
	struct power_supply_config psy_cfg = {};
	struct crv_device *crv;
	int ret;

	ret = hid_parse(hdev);
	if (ret) {
		hid_err(hdev, "parse failed\n");
		return ret;
	}

	ret = hid_hw_start(hdev, HID_CONNECT_DEFAULT);
	if (ret) {
		hid_err(hdev, "hw start failed\n");
		return ret;
	}

	/* Mouse / keyboard interfaces: behave exactly like hid-generic. */
	if (!crv_is_control_interface(hdev))
		return 0;

	crv = devm_kzalloc(&hdev->dev, sizeof(*crv), GFP_KERNEL);
	if (!crv) {
		ret = -ENOMEM;
		goto err_stop;
	}
	crv->txbuf = kzalloc(CRV_REPORT_LEN, GFP_KERNEL);
	if (!crv->txbuf) {
		ret = -ENOMEM;
		goto err_stop;
	}

	crv->hdev = hdev;
	mutex_init(&crv->io_lock);
	spin_lock_init(&crv->lock);
	init_completion(&crv->reply_done);
	INIT_DELAYED_WORK(&crv->poll_work, crv_poll_work);

	crv->battery_desc.name = devm_kasprintf(&hdev->dev, GFP_KERNEL,
						"cougar_revenger_8k-%s",
						dev_name(&hdev->dev));
	if (!crv->battery_desc.name) {
		ret = -ENOMEM;
		goto err_free;
	}
	crv->battery_desc.type = POWER_SUPPLY_TYPE_BATTERY;
	crv->battery_desc.properties = crv_battery_props;
	crv->battery_desc.num_properties = ARRAY_SIZE(crv_battery_props);
	crv->battery_desc.get_property = crv_battery_get_property;

	hid_set_drvdata(hdev, crv);

	/* Keep the interrupt IN pipe running even with no userspace reader. */
	ret = hid_hw_open(hdev);
	if (ret) {
		hid_err(hdev, "hw open failed\n");
		goto err_drvdata;
	}

	psy_cfg.drv_data = crv;
	crv->battery = devm_power_supply_register(&hdev->dev,
						  &crv->battery_desc, &psy_cfg);
	if (IS_ERR(crv->battery)) {
		ret = PTR_ERR(crv->battery);
		hid_err(hdev, "power supply register failed: %d\n", ret);
		goto err_close;
	}
	power_supply_powers(crv->battery, &hdev->dev);

	queue_delayed_work(system_freezable_wq, &crv->poll_work,
			   msecs_to_jiffies(CRV_EVENT_DELAY_MS));
	hid_info(hdev, "COUGAR Revenger Pro 8K battery monitor registered\n");
	return 0;

err_close:
	hid_hw_close(hdev);
err_drvdata:
	hid_set_drvdata(hdev, NULL);
err_free:
	kfree(crv->txbuf);
err_stop:
	hid_hw_stop(hdev);
	return ret;
}

static void crv_remove(struct hid_device *hdev)
{
	struct crv_device *crv = hid_get_drvdata(hdev);
	unsigned long flags;

	if (crv) {
		spin_lock_irqsave(&crv->lock, flags);
		crv->removed = true;
		spin_unlock_irqrestore(&crv->lock, flags);
		cancel_delayed_work_sync(&crv->poll_work);
		hid_hw_close(hdev);
	}
	hid_hw_stop(hdev);
	if (crv) {
		hid_set_drvdata(hdev, NULL);
		kfree(crv->txbuf);
	}
}

#ifdef CONFIG_PM
static int crv_resume(struct hid_device *hdev)
{
	struct crv_device *crv = hid_get_drvdata(hdev);

	if (crv)
		mod_delayed_work(system_freezable_wq, &crv->poll_work,
				 msecs_to_jiffies(CRV_EVENT_DELAY_MS));
	return 0;
}
#endif

static const struct hid_device_id crv_devices[] = {
	{ HID_USB_DEVICE(USB_VENDOR_ID_COMPX, USB_DEVICE_ID_COUGAR_REVENGER_PRO_8K) },
	{ }
};
MODULE_DEVICE_TABLE(hid, crv_devices);

static struct hid_driver crv_driver = {
	.name		= "hid-cougar-revenger",
	.id_table	= crv_devices,
	.probe		= crv_probe,
	.remove		= crv_remove,
	.raw_event	= crv_raw_event,
#ifdef CONFIG_PM
	.resume		= crv_resume,
	.reset_resume	= crv_resume,
#endif
};
module_hid_driver(crv_driver);

MODULE_DESCRIPTION("COUGAR Revenger Pro 8K wireless mouse battery driver");
MODULE_LICENSE("GPL");
