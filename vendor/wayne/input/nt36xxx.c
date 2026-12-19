// SPDX-License-Identifier: GPL-2.0-only
/*
 * Novatek NT36xxx touchscreen driver for the Xiaomi Mi 6X (wayne).
 *
 * Why this file exists
 * -------------------
 * The board carries a Novatek NT36xxx at I2C 0x62 on BLSP1 QUP1, but upstream
 * only has drivers/input/touchscreen/novatek-nvt-ts.c, which is written for the
 * NT11205 in an Acer tablet.  The two protocols are unrelated:
 *
 *   NT11205 (upstream)              NT36xxx (this board)
 *   one-byte register address       one-byte index, data follows in the same read
 *   parameter block at 0x78         no parameter block; geometry from DT
 *   chip id must read 0x05          chip id at 0x01..0x06, compared to DT
 *
 * Booting the upstream driver on this board binds the client and then fails the
 * chip-id check with every byte reading 0x00, which is what a driver talking the
 * wrong protocol looks like.  The protocol below was taken from the vendor
 * driver, vendor/drivers/input/touchscreen/nt36xxx/nt36xxx.c, which is in the
 * same tree and is the authority for this panel.
 *
 * Deliberately not implemented: firmware update, gesture wakeup, pen support and
 * the SPI transport.  Those are large, and none of them is needed to report
 * touches.  If the firmware on the panel is older than the one the vendor tree
 * expects, that will have to be added later - see the note in the commit.
 *
 * Pin and bus wiring come from the vendor devicetree and were confirmed on the
 * phone running Android:
 *
 *   reset  gpio66, active low
 *   irq    gpio67, falling edge
 *   bus    BLSP1 QUP1, address 0x62
 */

#include <linux/ctype.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>

/*
 * Two addresses matter, and which one answers depends on what the chip is doing.
 *
 *   0x01  the running firmware.  Reports and firmware info are read here.
 *   0x62  the bootstrap/bootloader the chip comes up in after reset.  A reset
 *         leaves the chip *here*, not in the firmware, so the first thing the
 *         driver must do is send the bootloader-reset command below to hand
 *         control to the firmware.  Reading 0x01 while the chip is still in
 *         bootstrap returns nothing but 0xff, which is the idle-bus value.
 *
 * That is exactly the state the first version of this driver ended up in: it
 * skipped the handoff, so every read returned 0xff and the chip id came back as
 * "\xff\xff\xff\xff\xff\xff".
 */
#define NT36XXX_FW_ADDRESS		0x01
#define NT36XXX_BOOTLOADER_ADDRESS	0x62

/* Bootloader command that jumps to the firmware image; vendor calls this
 * nvt_bootloader_reset() even though it is the opposite of a reset. */
#define NT36XXX_CMD_BOOTLOADER_RESET	0x69

/* Page-select register: 0xFF selects a 64 KiB bank for the next accesses. */
#define NT36XXX_PAGE_REG		0xFF

/*
 * The event buffer is not at address 0, and - this is the part that cost a day -
 * its address is not the same on every NT36xxx variant.  The EVENT_MAP_* values
 * below are byte offsets within the event buffer, so a firmware access needs:
 *
 *   1. a page select to (event_buf_addr | offset), and
 *   2. the i2c index byte set to the low byte of that same combined address.
 *
 * The event buffer address is selected by the six id bytes in flash, exactly as
 * the vendor driver does with trim_id_table in nt36xxx_mem_map.h.  An earlier
 * version of this file hardcoded 0x22D00, which is the NT36526/NT36675 page.
 * This panel reports 00 80 03 72 66 03: its first three bytes match no entry
 * whose mask tests them, so the vendor scan falls through to the NT36772 row,
 * whose event buffer is at 0x11E00.  Reading 0x22D00 instead returned the same
 * seventeen bytes (0xA0) on every retry - which reads like a firmware state
 * problem but is an addressing problem, and no amount of retrying fixes it.
 */
/* Flash address of the six id bytes, read while the chip is in bootloader. */
#define NT36XXX_BLDR_ID_ADDR		0x1F64E

#define NT36XXX_EVENT_MAP_RESET_COMPLETE 0x60
/*
 * 0x51, not 0x78.  An earlier version used 0x78 here, which is EVENT_MAP_FWINFO -
 * so the "clear handshake" call was clearing the firmware-info field instead,
 * and the handshake byte was never touched.
 */
#define NT36XXX_EVENT_MAP_HANDSHAKE	0x51
#define NT36XXX_EVENT_MAP_FWINFO	0x78
#define NT36XXX_EVENT_MAP_PROJECTID	0x9A

/* FWINFO field offsets, from the vendor nvt_get_fw_info(). */
#define NT36XXX_FWINFO_LEN		17
#define NT36XXX_FWINFO_X_NUM		3
#define NT36XXX_FWINFO_Y_NUM		4
#define NT36XXX_FWINFO_X_MAX_HI		5
#define NT36XXX_FWINFO_X_MAX_LO		6
#define NT36XXX_FWINFO_Y_MAX_HI		7
#define NT36XXX_FWINFO_Y_MAX_LO		8

/*
 * Firmware boot state.  These are the numeric values of the vendor driver's
 * RST_COMPLETE_STATE enum.
 *
 * They are logged and nothing more.  The vendor nvt_check_fw_reset_state()
 * reads them and then discards the buffer - it returns 0 unconditionally - so
 * the probe never branches on this value.  An earlier version of this file
 * waited for NORMAL_RUN and failed the probe when it did not appear, which
 * turned a working chip into a probe failure on three separate boots.
 */
#define NT36XXX_STATE_INIT		0xA0
#define NT36XXX_STATE_REK		0xA1
#define NT36XXX_STATE_REK_FINISH	0xA2
#define NT36XXX_STATE_NORMAL_RUN	0xA3

/*
 * Vendor nvt_check_fw_reset_state() reads six bytes at EVENT_MAP_RESET_COMPLETE
 * and the state is the fourth one (buf[3]).  Reading a single byte at buf[1]
 * reads the index echo instead, which is how this driver once logged "reset
 * state 0x00" while the chip was perfectly healthy.
 */
#define NT36XXX_RESET_STATE_LEN		6
#define NT36XXX_RESET_STATE_OFFSET	3

/*
 * Memory maps, from the vendor nt36xxx_mem_map.h.  Only EVENT_BUF_ADDR is
 * needed: everything this driver reads lives in the event buffer, and the raw
 * and baseline pipes are only used by the self-test and firmware-update paths,
 * neither of which is implemented here.
 */
#define NT36XXX_ID_BYTE_MAX		6

struct nt36xxx_mem_map {
	u32 event_buf_addr;
	const char *name;
};

struct nt36xxx_trim_id {
	u8 id[NT36XXX_ID_BYTE_MAX];
	u8 mask[NT36XXX_ID_BYTE_MAX];
	const struct nt36xxx_mem_map *mmap;
};

/*
 * Copied verbatim in order from the vendor trim_id_table.  The order matters:
 * the scan takes the first row whose masked bytes all match, and several rows
 * test only the last three id bytes.  Getting this list out of order selects
 * the wrong event buffer for a given chip and every event read returns the same
 * wrong page.
 */
static const struct nt36xxx_mem_map nt36526_map = { 0x22D00, "NT36526" };
static const struct nt36xxx_mem_map nt36675_map = { 0x22D00, "NT36675" };
static const struct nt36xxx_mem_map nt36672a_map = { 0x21C00, "NT36672A" };
static const struct nt36xxx_mem_map nt36772_map = { 0x11E00, "NT36772" };
static const struct nt36xxx_mem_map nt36525_map = { 0x11A00, "NT36525" };
static const struct nt36xxx_mem_map nt36676f_map = { 0x11A00, "NT36676F" };

static const struct nt36xxx_trim_id nt36xxx_trim_table[] = {
	{ { 0x0C, 0xFF, 0xFF, 0x72, 0x66, 0x03 }, { 1, 0, 0, 1, 1, 1 },
	  &nt36675_map },
	{ { 0xFF, 0xFF, 0xFF, 0x26, 0x65, 0x03 }, { 0, 0, 0, 1, 1, 1 },
	  &nt36526_map },
	{ { 0xFF, 0xFF, 0xFF, 0x75, 0x66, 0x03 }, { 0, 0, 0, 1, 1, 1 },
	  &nt36675_map },
	{ { 0x0B, 0xFF, 0xFF, 0x72, 0x66, 0x03 }, { 1, 0, 0, 1, 1, 1 },
	  &nt36672a_map },
	{ { 0x0B, 0xFF, 0xFF, 0x82, 0x66, 0x03 }, { 1, 0, 0, 1, 1, 1 },
	  &nt36672a_map },
	{ { 0x0B, 0xFF, 0xFF, 0x25, 0x65, 0x03 }, { 1, 0, 0, 1, 1, 1 },
	  &nt36672a_map },
	{ { 0x0A, 0xFF, 0xFF, 0x72, 0x65, 0x03 }, { 1, 0, 0, 1, 1, 1 },
	  &nt36672a_map },
	{ { 0x0A, 0xFF, 0xFF, 0x72, 0x66, 0x03 }, { 1, 0, 0, 1, 1, 1 },
	  &nt36672a_map },
	{ { 0x0A, 0xFF, 0xFF, 0x82, 0x66, 0x03 }, { 1, 0, 0, 1, 1, 1 },
	  &nt36672a_map },
	{ { 0x0A, 0xFF, 0xFF, 0x70, 0x66, 0x03 }, { 1, 0, 0, 1, 1, 1 },
	  &nt36672a_map },
	{ { 0x0B, 0xFF, 0xFF, 0x70, 0x66, 0x03 }, { 1, 0, 0, 1, 1, 1 },
	  &nt36672a_map },
	{ { 0x0A, 0xFF, 0xFF, 0x72, 0x67, 0x03 }, { 1, 0, 0, 1, 1, 1 },
	  &nt36672a_map },
	{ { 0x55, 0x00, 0xFF, 0x00, 0x00, 0x00 }, { 1, 1, 0, 1, 1, 1 },
	  &nt36772_map },
	{ { 0x55, 0x72, 0xFF, 0x00, 0x00, 0x00 }, { 1, 1, 0, 1, 1, 1 },
	  &nt36772_map },
	{ { 0xAA, 0x00, 0xFF, 0x00, 0x00, 0x00 }, { 1, 1, 0, 1, 1, 1 },
	  &nt36772_map },
	{ { 0xAA, 0x72, 0xFF, 0x00, 0x00, 0x00 }, { 1, 1, 0, 1, 1, 1 },
	  &nt36772_map },
	{ { 0xFF, 0xFF, 0xFF, 0x72, 0x67, 0x03 }, { 0, 0, 0, 1, 1, 1 },
	  &nt36772_map },
	{ { 0xFF, 0xFF, 0xFF, 0x70, 0x66, 0x03 }, { 0, 0, 0, 1, 1, 1 },
	  &nt36772_map },
	{ { 0xFF, 0xFF, 0xFF, 0x70, 0x67, 0x03 }, { 0, 0, 0, 1, 1, 1 },
	  &nt36772_map },
	{ { 0xFF, 0xFF, 0xFF, 0x72, 0x66, 0x03 }, { 0, 0, 0, 1, 1, 1 },
	  &nt36772_map },
	{ { 0xFF, 0xFF, 0xFF, 0x25, 0x65, 0x03 }, { 0, 0, 0, 1, 1, 1 },
	  &nt36525_map },
	{ { 0xFF, 0xFF, 0xFF, 0x76, 0x66, 0x03 }, { 0, 0, 0, 1, 1, 1 },
	  &nt36676f_map },
};

/* A normal report is one status byte followed by 6 bytes per contact. */
#define NT36XXX_MAX_FINGERS		10
#define NT36XXX_BYTES_PER_FINGER	6
#define NT36XXX_REPORT_LEN \
	(1 + NT36XXX_BYTES_PER_FINGER * NT36XXX_MAX_FINGERS)

/* point_data[0] is the read index (0x01); the rest is payload. */
#define NT36XXX_REPORT_INDEX		0x01

#define NT36XXX_ID_LEN			6

/* Vendor: (point_data[pos] & 0x07) is 1 for new, 2 for continuing contact. */
#define NT36XXX_ACTION_MASK		0x07
#define NT36XXX_ACTION_NEW		0x01
#define NT36XXX_ACTION_UPDATE		0x02

/* The vendor driver reports a constant pressure; the protocol carries no
 * meaningful pressure value for this panel. */
#define NT36XXX_PRESSURE		100

/* fw_recovery(): the vendor driver treats a report whose payload is entirely
 * 0x77 as a firmware anomaly and drops it. */
#define NT36XXX_FW_RECOVERY_BYTE	0x77

struct nt36xxx_ts {
	struct i2c_client *client;
	struct input_dev *input;
	struct gpio_desc *reset_gpio;
	struct regulator *vcc;
	struct touchscreen_properties prop;
	u8 max_fingers;
	u8 last_reset_state;			/* for transition-only logging */
	unsigned int report_dumps;		/* raw report dumps, capped */
	u32 event_buf_addr;			/* chosen by the id-byte scan */
	const char *chip_name;			/* matched trim_id_table row */
	struct mutex lock;			/* serialises i2c transfers */
	u8 txbuf[NT36XXX_REPORT_LEN];
	u8 rxbuf[NT36XXX_REPORT_LEN];
};

/* Address of one event-map field, within the selected event buffer. */
#define NT36XXX_EVENT_ADDR(ts, map_off) \
	((ts)->event_buf_addr | (map_off))

/*
 * Pick the event buffer from the id bytes, the way the vendor driver scans
 * trim_id_table: the first row whose masked bytes all match wins, so the table
 * order is part of the data.
 *
 * This panel reports 00 80 03 72 66 03.  Rows 0..11 test byte 0 against 0x0C,
 * 0x0B or 0x0A and cannot match 0x00; the first row that does match is the one
 * with mask {0,0,0,1,1,1} and id bytes 3..5 = 72 66 03, which is the NT36772
 * entry at 0x11E00.  That is why this must be a scan and not a constant.
 *
 * If nothing matches, the caller decides; returning -ENODEV here is honest,
 * because guessing a page means every read silently returns the wrong page.
 */
static int nt36xxx_select_mem_map(struct nt36xxx_ts *ts, const u8 *id)
{
	size_t row;
	unsigned int i;

	for (row = 0; row < ARRAY_SIZE(nt36xxx_trim_table); row++) {
		const struct nt36xxx_trim_id *entry = &nt36xxx_trim_table[row];

		for (i = 0; i < NT36XXX_ID_BYTE_MAX; i++) {
			if (!entry->mask[i])
				continue;
			if (id[i] != entry->id[i])
				break;
		}

		if (i == NT36XXX_ID_BYTE_MAX) {
			ts->event_buf_addr = entry->mmap->event_buf_addr;
			ts->chip_name = entry->mmap->name;
			return 0;
		}
	}

	return -ENODEV;
}

/*
 * CTP_I2C_READ: write the one-byte index, then read the payload.
 *
 * The first byte of the transfer is both the index and, on return, the first
 * byte of the buffer, which is why the read is len-1 bytes into buf+1.
 */
static int nt36xxx_i2c_read(struct nt36xxx_ts *ts, u16 addr, u8 *buf, u16 len)
{
	struct i2c_msg msgs[2] = {
		{
			.addr = addr,
			.flags = 0,
			.len = 1,
			.buf = buf,
		}, {
			.addr = addr,
			.flags = I2C_M_RD,
			.len = len - 1,
			.buf = buf + 1,
		},
	};
	int ret;

	mutex_lock(&ts->lock);
	ret = i2c_transfer(ts->client->adapter, msgs, ARRAY_SIZE(msgs));
	mutex_unlock(&ts->lock);

	if (ret < 0)
		return ret;
	if (ret != ARRAY_SIZE(msgs))
		return -EIO;

	return 0;
}

static int nt36xxx_i2c_write(struct nt36xxx_ts *ts, u16 addr, u8 *buf, u16 len)
{
	struct i2c_msg msg = {
		.addr = addr,
		.flags = 0,
		.len = len,
		.buf = buf,
	};
	int ret;

	mutex_lock(&ts->lock);
	ret = i2c_transfer(ts->client->adapter, &msg, 1);
	mutex_unlock(&ts->lock);

	if (ret < 0)
		return ret;
	if (ret != 1)
		return -EIO;

	return 0;
}

/*
 * nvt_set_page(): select which 64 KiB bank the following accesses use.
 *
 * Every firmware access goes through a page first, because the event buffer is
 * at page 0x01 rather than at address 0.  Writing only the two low bytes matches
 * the vendor driver; the high byte is always zero for these addresses.
 */
static int nt36xxx_set_page(struct nt36xxx_ts *ts, u16 addr, u32 page)
{
	/*
	 * Three bytes: 0xFF, then bits 16..23, then bits 8..15.  The low byte is
	 * NOT sent - the following access supplies it as its index byte.
	 *
	 * Getting this wrong is not subtle in its effect but is easy to miss in
	 * the log: an earlier version sent 0xFF, bits 8..15, bits 0..7, so for
	 * EVENT_BUF_ADDR|FWINFO = 0x22D78 it wrote FF 2D 78 where the chip expects
	 * FF 02 2D.  Every read then returned the same wrong page - the retry loop
	 * printed "fw info not ready (sum 40)" twenty times with an identical
	 * value, which is what a page select that never lands looks like.
	 */
	u8 buf[3] = {
		NT36XXX_PAGE_REG,
		(page >> 16) & 0xFF,
		(page >> 8) & 0xFF,
	};

	return nt36xxx_i2c_write(ts, addr, buf, sizeof(buf));
}

/*
 * Hand control from the bootloader to the firmware.
 *
 * A reset puts the chip in bootstrap, where it answers only at
 * NT36XXX_BOOTLOADER_ADDRESS.  This two-byte command is what the vendor driver
 * calls nvt_bootloader_reset() and is the reason the firmware address answers at
 * all afterwards.  Without it every read at 0x01 returns 0xff.
 */
static int nt36xxx_bootloader_reset(struct nt36xxx_ts *ts)
{
	u8 buf[2] = { 0x00, NT36XXX_CMD_BOOTLOADER_RESET };
	int error;

	error = nt36xxx_i2c_write(ts, NT36XXX_BOOTLOADER_ADDRESS, buf,
				  sizeof(buf));
	if (error)
		return error;

	/* The vendor driver waits 35 ms for the firmware to start. */
	msleep(35);

	return 0;
}

/*
 * Soft-reset into the idle state (vendor: nvt_sw_reset_idle).
 *
 * This has to happen before the bootloader command that exposes the id: a chip
 * that is mid-firmware ignores it, and the vendor driver performs exactly this
 * sequence at the top of its chip-version check.
 */
static int nt36xxx_sw_reset_idle(struct nt36xxx_ts *ts)
{
	u8 buf[2] = { 0x00, 0xA5 };
	int error;

	error = nt36xxx_i2c_write(ts, NT36XXX_BOOTLOADER_ADDRESS, buf,
				  sizeof(buf));
	if (error)
		return error;

	msleep(15);
	return 0;
}

/*
 * Enter the bootloader so the chip id can be read out of flash.
 *
 * The id lives in the boot ROM at 0x1F64E, which is only mapped after the chip
 * has been told to enter bootloader mode; writing 0x35 with index 0x00 is that
 * command.  Reading the id without this returns whatever the running firmware
 * happens to have at that address - which on this panel was 0xa0/0xa1/0x00/0xff
 * across attempts, values that looked like garbage because they were the reset
 * state being echoed back.
 */
static int nt36xxx_enter_bootloader(struct nt36xxx_ts *ts)
{
	u8 buf[2] = { 0x00, 0x35 };
	int error;

	error = nt36xxx_i2c_write(ts, NT36XXX_BOOTLOADER_ADDRESS, buf,
				  sizeof(buf));
	if (error)
		return error;

	msleep(10);
	return 0;
}

/*
 * Read the six id bytes out of flash at 0x1F64E.
 *
 * Note the address: the page is 0x1F6 and the index byte 0x4E, and the read goes
 * to the *bootloader* address rather than the firmware one.  Getting either of
 * those wrong produces six bytes of nothing, which is what the first attempts
 * logged.
 */
static int nt36xxx_read_flash_id(struct nt36xxx_ts *ts, u8 *out_id)
{
	u32 addr = NT36XXX_BLDR_ID_ADDR;
	u8 buf[1 + NT36XXX_ID_LEN];
	int error;

	buf[0] = addr & 0xFF;

	error = nt36xxx_set_page(ts, NT36XXX_FW_ADDRESS, addr);
	if (error)
		return error;

	error = nt36xxx_i2c_read(ts, NT36XXX_FW_ADDRESS, buf, sizeof(buf));
	if (error)
		return error;

	memcpy(out_id, buf + 1, NT36XXX_ID_LEN);
	return 0;
}

/*
 * Read the firmware info block: reset state and panel geometry.
 *
 * Mirrors the vendor pair nvt_check_fw_reset_state() + nvt_get_fw_info().  The
 * reset-state read is six bytes at EVENT_MAP_RESET_COMPLETE and the state is
 * buf[3]; reading one byte at buf[1] reads the index echo instead, which shows
 * up as "state 0x00" on a perfectly healthy chip.
 *
 * The firmware info read is 17 bytes at EVENT_MAP_FWINFO: buf[1] and buf[2] are
 * version halves that must sum to 0xFF, buf[3]/buf[4] are the node counts and
 * buf[5..8] the digitiser range.
 *
 * Nothing here blocks on the state machine.  The vendor driver does not either
 * - its reset-state helper reads and discards - so waiting for NORMAL_RUN and
 * failing the probe was this driver's own invention, and it was wrong.
 */
static int nt36xxx_read_fw_info(struct nt36xxx_ts *ts)
{
	struct device *dev = &ts->client->dev;
	u32 state_addr = NT36XXX_EVENT_ADDR(ts, NT36XXX_EVENT_MAP_RESET_COMPLETE);
	u32 info_addr = NT36XXX_EVENT_ADDR(ts, NT36XXX_EVENT_MAP_FWINFO);
	u8 state[NT36XXX_RESET_STATE_LEN];
	u8 buf[NT36XXX_FWINFO_LEN];
	unsigned int x_max, y_max;
	int error, attempt;
	bool valid;

	state[0] = state_addr & 0xFF;
	error = nt36xxx_set_page(ts, NT36XXX_FW_ADDRESS, state_addr);
	if (!error)
		error = nt36xxx_i2c_read(ts, NT36XXX_FW_ADDRESS, state,
					 sizeof(state));
	if (!error) {
		dev_info(dev, "reset state 0x%02x (buf %6phN)\n",
			 state[NT36XXX_RESET_STATE_OFFSET], state);
		ts->last_reset_state = state[NT36XXX_RESET_STATE_OFFSET];
	}

	/*
	 * Retry the selected page until the block looks programmed.  The vendor
	 * treats the block as valid only when the two version bytes sum to 0xFF
	 * and retries otherwise; that rule is kept exactly.
	 */
	for (attempt = 0; attempt < 20; attempt++) {
		buf[0] = info_addr & 0xFF;
		error = nt36xxx_set_page(ts, NT36XXX_FW_ADDRESS, info_addr);
		if (error)
			return error;

		error = nt36xxx_i2c_read(ts, NT36XXX_FW_ADDRESS, buf, sizeof(buf));
		if (error)
			return error;

		if (buf[1] + buf[2] == 0xFF)
			break;

		dev_info(dev, "fw info not ready (sum %02x), retry %d\n",
			 (buf[1] + buf[2]) & 0xFF, attempt + 1);
		msleep(30);
	}
	valid = (buf[1] + buf[2] == 0xFF);

	/*
	 * If the selected page does not validate, probe every event buffer this
	 * driver knows about and adopt the one that does.
	 *
	 * This is a measurement, not a guess: the id-byte scan is the vendor's
	 * rule, but if the read out of flash is itself unreliable - which it was
	 * for a day, returning 0x00 for byte 0 where the table expects a real
	 * prefix - then the scan can select a page that is wrong for this chip.
	 * Rather than spend another flash-and-boot cycle per hypothesis, read
	 * FWINFO out of each candidate and let the panel say which one it is.
	 *
	 * A wrong page returns a constant (that is what 0xA0 x17 was), so it
	 * cannot satisfy the 0xFF sum rule.  At most one candidate should.  If
	 * the selected page wins, nothing changes; if a different page wins, the
	 * driver corrects itself and says so in the log.
	 */
	if (!valid) {
		static const struct nt36xxx_mem_map *const candidates[] = {
			&nt36526_map, &nt36675_map, &nt36672a_map,
			&nt36772_map, &nt36525_map, &nt36676f_map,
		};
		size_t c;

		dev_warn(dev, "fw info invalid on 0x%05x (sum %02x), probing candidates\n",
			 ts->event_buf_addr, (buf[1] + buf[2]) & 0xFF);

		for (c = 0; c < ARRAY_SIZE(candidates); c++) {
			u32 probe_addr = candidates[c]->event_buf_addr |
					 NT36XXX_EVENT_MAP_FWINFO;
			u8 probe[NT36XXX_FWINFO_LEN];

			probe[0] = probe_addr & 0xFF;
			error = nt36xxx_set_page(ts, NT36XXX_FW_ADDRESS,
						 probe_addr);
			if (error)
				continue;
			error = nt36xxx_i2c_read(ts, NT36XXX_FW_ADDRESS, probe,
						 sizeof(probe));
			if (error)
				continue;

			dev_info(dev, "  candidate %-8s 0x%05x: %6phN sum %02x%s\n",
				 candidates[c]->name, candidates[c]->event_buf_addr,
				 probe, (probe[1] + probe[2]) & 0xFF,
				 probe[1] + probe[2] == 0xFF ? " VALID" : "");

			if (candidates[c]->event_buf_addr == ts->event_buf_addr)
				continue;
			if (probe[1] + probe[2] != 0xFF)
				continue;

			dev_warn(dev, "switching event buffer 0x%05x (%s) -> 0x%05x (%s)\n",
				 ts->event_buf_addr, ts->chip_name,
				 candidates[c]->event_buf_addr, candidates[c]->name);
			ts->event_buf_addr = candidates[c]->event_buf_addr;
			ts->chip_name = candidates[c]->name;
			memcpy(buf, probe, sizeof(buf));
			valid = true;
			break;
		}
	}

	if (!valid)
		dev_warn(dev, "fw info block never validated (sum %02x)\n",
			 (buf[1] + buf[2]) & 0xFF);

	x_max = (buf[NT36XXX_FWINFO_X_MAX_HI] << 8) | buf[NT36XXX_FWINFO_X_MAX_LO];
	y_max = (buf[NT36XXX_FWINFO_Y_MAX_HI] << 8) | buf[NT36XXX_FWINFO_Y_MAX_LO];

	dev_info(dev, "fw info %ux%u nodes, %ux%u px, version %02x%02x\n",
		 buf[NT36XXX_FWINFO_X_NUM], buf[NT36XXX_FWINFO_Y_NUM],
		 x_max, y_max, buf[1], buf[2]);

	/*
	 * Only take the firmware geometry when the block validated.  The block is
	 * validated by the version bytes summing to 0xFF, which is the vendor's
	 * own rule; when it does not hold the values are leftovers and using them
	 * scales every touch wrongly.  Keep the DT resolution in that case - it
	 * describes the panel, which is what we want regardless of what the
	 * digitiser claims.
	 */
	/* DT defines the input axes; firmware dimensions are diagnostic only. */
	if (!valid)
		dev_warn(dev, "firmware info block never validated; keeping DT geometry\n");

	return 0;
}

/*
	* Clear the handshake byte the firmware uses to signal it has a report ready.
 *
 * The vendor driver does this after reset; without it the interrupt line can be
 * left asserted and the chip never re-arms, which looks like a dead axis rather
 * than a dead bus.
 */
static int nt36xxx_clear_fw_status(struct nt36xxx_ts *ts)
{
	u32 addr = NT36XXX_EVENT_ADDR(ts, NT36XXX_EVENT_MAP_HANDSHAKE);
	u8 buf[2];
	int error;

	buf[0] = addr & 0xFF;
	buf[1] = 0x00;

	error = nt36xxx_set_page(ts, NT36XXX_FW_ADDRESS, addr);
	if (error)
		return error;

	error = nt36xxx_i2c_write(ts, NT36XXX_FW_ADDRESS, buf, sizeof(buf));
	if (error)
		return error;

	buf[1] = 0xFF;
	return nt36xxx_i2c_read(ts, NT36XXX_FW_ADDRESS, buf, sizeof(buf));
}

static void nt36xxx_reset(struct nt36xxx_ts *ts)
{
	/*
	 * reset-gpios is declared GPIO_ACTIVE_LOW, so a logical 1 drives the pin
	 * low and holds the controller in reset.  Release with logical 0 and give
	 * the firmware time to come out of reset before the first transfer.
	 */
	gpiod_set_value_cansleep(ts->reset_gpio, 1);
	msleep(20);
	gpiod_set_value_cansleep(ts->reset_gpio, 0);
	msleep(120);
}

/* Runs after the managed IRQ/input resources are released, also on probe failure. */
static void nt36xxx_power_off(void *data)
{
	struct nt36xxx_ts *ts = data;

		if (ts->reset_gpio)
			gpiod_set_value_cansleep(ts->reset_gpio, 1);
	if (ts->vcc)
		regulator_disable(ts->vcc);
}

static irqreturn_t nt36xxx_irq(int irq, void *dev_id)
{
	struct nt36xxx_ts *ts = dev_id;
	struct device *dev = &ts->client->dev;
	bool any = false;
	u32 log_x = 0, log_y = 0, log_slot = 0;
	int i, error;

	/*
	 * The report lives in the event buffer, so every interrupt needs the page
	 * selected to the event buffer address and the index byte set to its low
	 * byte.  The address comes from the id-byte scan, not from a constant:
	 * this panel's is 0x11E00, and reading the 0x22D00 page instead returns a
	 * constant that the recovery check below throws away.
	 */
	ts->txbuf[0] = ts->event_buf_addr & 0xFF;
	error = nt36xxx_set_page(ts, NT36XXX_FW_ADDRESS, ts->event_buf_addr);
	if (error) {
		dev_err_ratelimited(dev, "page select failed: %d\n", error);
		return IRQ_HANDLED;
	}

	error = nt36xxx_i2c_read(ts, NT36XXX_FW_ADDRESS, ts->txbuf,
				 NT36XXX_REPORT_LEN);
	if (error) {
		dev_err_ratelimited(dev, "report read failed: %d\n", error);
		return IRQ_HANDLED;
	}

	/* Drop an all-0x77 report, as the vendor driver does. */
	for (i = 1; i < NT36XXX_REPORT_LEN; i++) {
		if (ts->txbuf[i] != NT36XXX_FW_RECOVERY_BYTE)
			break;
	}
	if (i == NT36XXX_REPORT_LEN) {
		dev_warn_ratelimited(dev, "firmware recovery pattern, dropped\n");
		return IRQ_HANDLED;
	}

	for (i = 0; i < ts->max_fingers; i++) {
		const u8 *p = &ts->txbuf[1 + NT36XXX_BYTES_PER_FINGER * i];
		u8 action = p[0] & NT36XXX_ACTION_MASK;
		u8 id = p[0] >> 3;
		u32 x, y;

		if (!id || id > ts->max_fingers)
			continue;

		if (action != NT36XXX_ACTION_NEW && action != NT36XXX_ACTION_UPDATE)
			continue;

		/*
		 * 12-bit coordinates packed across three bytes.  This is the one
		 * part of NT36xxx that the upstream NT11205 driver computes
		 * identically, so it is not a guess.
		 */
		x = ((u32)p[1] << 4) | (p[3] >> 4);
		y = ((u32)p[2] << 4) | (p[3] & 0x0F);

		if (x > ts->prop.max_x || y > ts->prop.max_y)
			continue;

		input_mt_slot(ts->input, id - 1);
		input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, true);
		touchscreen_report_pos(ts->input, &ts->prop, x, y, true);
		input_report_abs(ts->input, ABS_MT_PRESSURE, NT36XXX_PRESSURE);
		any = true;
		log_x = x;
		log_y = y;
		log_slot = id;
	}

	/*
	 * Dump the raw report head on the first interrupts.  This is the one
	 * measurement that separates "the chip is not reporting" from "the chip
	 * reports and we parse it wrongly": if these bytes are all zero or all
	 * 0x77 the firmware is not producing reports, and no amount of parsing
	 * will help.
	 */
	if (ts->report_dumps < 5) {
		dev_info(dev, "report[%d] %8phN\n", ts->report_dumps, ts->txbuf);
		ts->report_dumps++;
	}

	if (any) {
		/*
		 * Log the contact, rate limited.
		 *
		 * The bring-up image has no shell and no evtest, so "does the report
		 * path work" has to be answerable from printk alone.  Rate limiting
		 * keeps a held finger from drowning the rest of the boot log.
		 */
		dev_info_ratelimited(dev, "touch x=%u y=%u slot=%u\n",
				     log_x, log_y, log_slot);
	} else {
		/*
		 * A report with no contact in it still has to close any slot that
		 * was open, otherwise the last finger is never released.
		 */
		for (i = 0; i < ts->max_fingers; i++) {
			input_mt_slot(ts->input, i);
			input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, false);
		}
	}

	input_mt_sync_frame(ts->input);
	input_sync(ts->input);

	return IRQ_HANDLED;
}

/*
 * Read the six id bytes from the firmware's project-id field.
 *
 * The project id is not at address 0: it sits in the event buffer, so the page
 * register has to point at that buffer first.  Skipping the page select is the
 * other half of why the first attempt read 0xff everywhere.
 */
static int nt36xxx_read_id(struct nt36xxx_ts *ts, char *out)
{
	u32 addr = NT36XXX_EVENT_ADDR(ts, NT36XXX_EVENT_MAP_PROJECTID);
	u8 buf[1 + NT36XXX_ID_LEN];
	int error, i;

	buf[0] = addr & 0xFF;

	error = nt36xxx_set_page(ts, NT36XXX_FW_ADDRESS, addr);
	if (error)
		return error;

	error = nt36xxx_i2c_read(ts, NT36XXX_FW_ADDRESS, buf, sizeof(buf));
	if (error)
		return error;

	for (i = 0; i < NT36XXX_ID_LEN; i++)
		out[i] = isprint(buf[1 + i]) ? buf[1 + i] : '.';
	out[NT36XXX_ID_LEN] = '\0';

	return 0;
}

static int nt36xxx_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct nt36xxx_ts *ts;
	struct input_dev *input;
	char id[NT36XXX_ID_LEN + 1] = { 0 };
	u32 max_fingers, size_x, size_y;
	int error;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return dev_err_probe(dev, -EOPNOTSUPP, "adapter lacks plain i2c\n");

	if (client->irq <= 0)
		return dev_err_probe(dev, -EINVAL, "missing interrupt\n");
	if (of_property_read_u32(dev->of_node, "touchscreen-size-x", &size_x) ||
	    of_property_read_u32(dev->of_node, "touchscreen-size-y", &size_y) ||
	    size_x < 2 || size_y < 2 || size_x > 4096 || size_y > 4096)
		return dev_err_probe(dev, -EINVAL, "invalid touchscreen dimensions\n");

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;

	ts->client = client;
	mutex_init(&ts->lock);
	i2c_set_clientdata(client, ts);

	ts->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_HIGH);
	error = PTR_ERR_OR_ZERO(ts->reset_gpio);
	if (error)
		return dev_err_probe(dev, error, "failed to get reset gpio\n");

	/*
	 * Claim the IO rail before touching reset.  regulator core disables rails
	 * with no consumer at late_initcall, so an unclaimed L11 is switched off
	 * and the panel answers every transfer with an idle-bus pattern.  This is
	 * optional because some boards leave the rail always-on.
	 */
	ts->vcc = devm_regulator_get_optional(dev, "vcc");
	error = PTR_ERR_OR_ZERO(ts->vcc);
	if (error == -ENODEV) {
		ts->vcc = NULL;
	} else if (error) {
		return dev_err_probe(dev, error, "failed to get vcc regulator\n");
	}

	if (ts->vcc) {
		error = regulator_enable(ts->vcc);
		if (error) {
			return dev_err_probe(dev, error, "failed to enable vcc\n");
		}
		/* Let the rail settle before releasing reset. */
		msleep(10);
		dev_info(dev, "vcc regulator enabled\n");
	} else {
		dev_warn(dev, "no vcc regulator; assuming the rail is always on\n");
	}

	error = devm_add_action_or_reset(dev, nt36xxx_power_off, ts);
	if (error)
		return error;

	/* The board description is supplied by the vendor DTB. */
	if (of_property_read_u32(dev->of_node, "novatek,max-fingers",
				 &max_fingers))
		max_fingers = 5;
	if (!max_fingers || max_fingers > NT36XXX_MAX_FINGERS) {
		dev_warn(dev, "novatek,max-fingers=%u out of range, using 5\n",
			 max_fingers);
		max_fingers = 5;
	}
	ts->max_fingers = max_fingers;

	if (ts->reset_gpio)
		nt36xxx_reset(ts);

	/*
	 * Identify the chip before handing control to the firmware.
	 *
	 * Mirrors the vendor nvt_ts_check_chip_ver_trim(): soft-reset to idle, ask
	 * the chip to enter its bootloader, then read the id from flash at 0x1F64E.
	 * The id selects the event memory map, and the sequence also leaves the
	 * chip in a known state before the
	 * firmware handoff.  Three earlier boots skipped it and the firmware parked
	 * at reset state 0xA1 every time, which is why no touch report ever arrived.
	 */
	{
		u8 chip_id[NT36XXX_ID_LEN] = { 0 };

		error = nt36xxx_sw_reset_idle(ts);
		if (error)
			dev_warn(dev, "sw reset idle failed: %d\n", error);

		error = nt36xxx_enter_bootloader(ts);
		if (error)
			return dev_err_probe(dev, error,
					     "enter bootloader failed\n");

		error = nt36xxx_read_flash_id(ts, chip_id);
		if (error)
			return dev_err_probe(dev, error,
					     "flash id read failed\n");

		dev_info(dev, "flash id %6phN\n", chip_id);

		/*
		 * The id is not cosmetic: it selects the event buffer address,
		 * and every firmware read uses that address.  Once the id is
		 * unreadable there is no correct page to read, so failing here
		 * is better than falling back to a constant that silently reads
		 * the wrong bank - that is exactly the fault this driver spent
		 * days chasing.
		 */
		error = nt36xxx_select_mem_map(ts, chip_id);
		if (error)
			return dev_err_probe(dev, error,
					     "flash id %6phN matches no known panel\n",
					     chip_id);

		dev_info(dev, "chip %s, event buffer 0x%05x\n",
			 ts->chip_name, ts->event_buf_addr);
	}

	/*
	 * Hand control to the firmware before anything else.
	 *
	 * nt36xxx_reset() leaves the chip in bootstrap, where only the bootloader
	 * address answers.  This command is what starts the firmware; without it
	 * every subsequent read at 0x01 returns 0xff and the chip looks dead even
	 * though the bus and the interrupt line are fine.
	 */
	error = nt36xxx_bootloader_reset(ts);
	if (error) {
		return dev_err_probe(dev, error, "bootloader handoff failed\n");
	} else {
		/* Clear the handshake byte, then read the info block.  This is
		 * the vendor ordering; the handshake byte is what the firmware
		 * uses to signal a pending report. */
		error = nt36xxx_clear_fw_status(ts);
		if (error)
			dev_warn(dev, "clear fw status failed: %d\n", error);

		error = nt36xxx_read_fw_info(ts);
		if (error) {
			dev_err(dev, "firmware info read failed: %d\n", error);
			return error;
		}
		dev_info(dev, "firmware running\n");
	}

	/*
	 * Read the six id bytes.  Failure here is reported but not fatal: an id
	 * read that fails while touch reports succeed is a reason to keep the
	 * device, not to reject it.  It is logged loudly because a wrong id is
	 * the first thing to look at if touches misbehave.
	 */
	error = nt36xxx_read_id(ts, id);
	if (error)
		dev_warn(dev, "id read failed: %d (continuing)\n", error);
	else
		dev_info(dev, "chip id \"%s\"\n", id);

	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;

	input->name = "nt36xxx-touchscreen";
	input->id.bustype = BUS_I2C;
	ts->input = input;

	/*
	 * touchscreen_parse_properties() returns void, so it cannot be assigned
	 * to error - an earlier version of this file tried and clang rejected it
	 * with "assigning to 'int' from incompatible type 'void'".  It fills
	 * prop.max_x/max_y from touchscreen-size-x/y, but only for axes that
	 * already exist, hence the placeholder range first and the real range
	 * after.
	 */
	input_set_abs_params(input, ABS_MT_POSITION_X, 0, size_x - 1, 0, 0);
	input_set_abs_params(input, ABS_MT_POSITION_Y, 0, size_y - 1, 0, 0);
	input_set_abs_params(input, ABS_MT_PRESSURE, 0, 255, 0, 0);

	touchscreen_parse_properties(input, true, &ts->prop);

	if (!ts->prop.max_x || !ts->prop.max_y) {
		/*
		 * Without touchscreen-size-x/y the raw 12-bit coordinates cannot
		 * be mapped to the panel; reporting them unscaled puts every
		 * touch in the wrong place, which is worse than not probing.
		 */
		return dev_err_probe(dev, -EINVAL,
				     "touchscreen-size-x/y missing from DT\n");
	}

	/* touchscreen_parse_properties() already applies any axis swap. */

	error = input_mt_init_slots(input, ts->max_fingers,
				    INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED);
	if (error)
		return dev_err_probe(dev, error, "failed to init slots\n");

	error = devm_request_threaded_irq(dev, client->irq, NULL, nt36xxx_irq,
					  IRQF_ONESHOT | IRQF_TRIGGER_FALLING |
					  IRQF_NO_AUTOEN,
					  client->name, ts);
	if (error)
		return dev_err_probe(dev, error, "failed to request irq\n");

	error = input_register_device(input);
	if (error)
		return dev_err_probe(dev, error, "failed to register input\n");

	enable_irq(client->irq);

	dev_info(dev, "NT36xxx ready, %u fingers\n", ts->max_fingers);
	return 0;
}

static void nt36xxx_remove(struct i2c_client *client)
{
	disable_irq(client->irq);
	/* Managed cleanup releases IRQ/input before reset and regulator power. */
}

static int nt36xxx_suspend(struct device *dev)
{
	struct nt36xxx_ts *ts = i2c_get_clientdata(to_i2c_client(dev));

	disable_irq(ts->client->irq);
	if (ts->reset_gpio)
		gpiod_set_value_cansleep(ts->reset_gpio, 1);
	/*
	 * The rail is left enabled on suspend.  The vendor driver keeps it on so
	 * that gesture wakeup can see touches; gesture support is not implemented
	 * here, but dropping the rail would also lose the firmware state and make
	 * resume slower for no benefit on a bring-up image.
	 */
	return 0;
}

static int nt36xxx_resume(struct device *dev)
{
	struct nt36xxx_ts *ts = i2c_get_clientdata(to_i2c_client(dev));
	int error;

	if (ts->reset_gpio)
		nt36xxx_reset(ts);
	/* Reset leaves the controller in bootstrap; restart firmware before IRQs. */
	error = nt36xxx_bootloader_reset(ts);
	if (error)
		return error;
	error = nt36xxx_clear_fw_status(ts);
	if (error)
		return error;
	enable_irq(ts->client->irq);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(nt36xxx_pm_ops, nt36xxx_suspend, nt36xxx_resume);

static const struct of_device_id nt36xxx_of_match[] = {
	/*
	 * The board's vendor devicetree says "novatek,NVT-ts", which is also what
	 * novatek-nvt-ts.c claims.  That driver has no of_match_table of its own
	 * upstream, but a board could add one, so keep the strings distinct here
	 * and let the board choose.  These two are the ones this driver answers.
	 */
	{ .compatible = "novatek,nt36xxx" },
	{ .compatible = "xiaomi,wayne-touchscreen" },
	{ }
};
MODULE_DEVICE_TABLE(of, nt36xxx_of_match);

static const struct i2c_device_id nt36xxx_i2c_id[] = {
	{ "nt36xxx" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, nt36xxx_i2c_id);

static struct i2c_driver nt36xxx_driver = {
	.driver = {
		.name = "nt36xxx",
		.pm = pm_sleep_ptr(&nt36xxx_pm_ops),
		.of_match_table = nt36xxx_of_match,
	},
	.probe = nt36xxx_probe,
	.remove = nt36xxx_remove,
	.id_table = nt36xxx_i2c_id,
};

module_i2c_driver(nt36xxx_driver);

MODULE_DESCRIPTION("Novatek NT36xxx touchscreen (Xiaomi Mi 6X)");
MODULE_LICENSE("GPL");
