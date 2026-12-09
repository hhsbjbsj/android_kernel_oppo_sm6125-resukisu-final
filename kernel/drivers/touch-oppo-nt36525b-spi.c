// SPDX-License-Identifier: GPL-2.0-only
/*
 * Novatek NT36525B SPI NoFlash TDDI touchscreen driver for OPPO A11 / A11x
 * (PCHM30 / board 19021, SM6125).
 *
 * Clean Linux 6.12 implementation derived from verified PCHM30 hardware
 * protocol: SPI_MODE_0 on spi2 (cs0), TLMM GPIO88 falling-edge IRQ,
 * TLMM GPIO87 reset, 116 KiB NoFlash firmware download with HW BLD CRC,
 * and 10-point 720x1600 multitouch input reporting.
 */

#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/workqueue.h>

#define NVT_MAX_TOUCHES			10
#define NVT_PANEL_WIDTH			720
#define NVT_PANEL_HEIGHT		1600

#define NVT_SPI_CHUNK_LEN		256
#define NVT_SPI_BUF_SIZE		(NVT_SPI_CHUNK_LEN + 8)
#define NVT_POINT_DATA_LEN		78
#define NVT_POINT_CHECKSUM_LEN		65

#define NVT_SPI_WRITE_MASK(a)		((a) | 0x80)
#define NVT_SPI_READ_MASK(a)		((a) & 0x7F)

#define NVT_ENG_RST_ADDR		0x7FFF80
#define NVT_SWRST_N8_ADDR		0x03F0FE
#define NVT_CHIP_ID_PAGE		0x1F600
#define NVT_CHIP_ID_OFF			0x4E

/* NT36525B memory map (verified against PCHM30 19021 hardware) */
#define NVT_EVENT_BUF_ADDR		0x21C00
#define NVT_BOOT_RDY_ADDR		0x3F10D
#define NVT_ILM_LENGTH_ADDR		0x3F118
#define NVT_DLM_LENGTH_ADDR		0x3F130
#define NVT_ILM_DES_ADDR		0x3F128
#define NVT_DLM_DES_ADDR		0x3F12C
#define NVT_G_ILM_CHECKSUM_ADDR		0x3F100
#define NVT_G_DLM_CHECKSUM_ADDR		0x3F104
#define NVT_BLD_CRC_EN_ADDR		0x3F30E

#define EVENT_MAP_HOST_CMD		0x50
#define EVENT_MAP_RESET_COMPLETE	0x60
#define EVENT_MAP_FWINFO		0x78
#define EVENT_MAP_PROJECTID		0x9A

#define RESET_STATE_INIT		0xA0
#define RESET_STATE_MAX			0xAF

#define NVT_DEFAULT_FW_NAME		"tp/19021/FW_NF_NT36525B_BOE.bin"

struct nvt_bin_map {
	u32 bin_addr;
	u32 sram_addr;
	u32 size;
	u32 crc;
};

struct oppo_nt36525b_ts {
	struct spi_device *spi;
	struct input_dev *input;
	struct gpio_desc *reset_gpio;
	struct mutex lock;
	struct work_struct reload_work;
	const char *fw_name;
	u8 *tx_buf;
	u8 *rx_buf;
	u8 *cached_fw;
	size_t cached_fw_len;
	bool fw_ready;
	bool irq_enabled;
	u8 fw_ver;
	u16 pid;
	u32 irq_cnt;
	u32 ok_cnt;
	u32 csum_fail;
	u32 esd_cnt;
	u32 wdt_cnt;
	u32 wdt_consec;
	u32 touch_cnt;
	u8 last_pt[16];
	u8 last_pt65;
	u8 last_calc;
};

static struct oppo_nt36525b_ts *g_nvt_ts;

static inline u32 nvt_le32(const u8 *p)
{
	return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static int nvt_spi_read(struct oppo_nt36525b_ts *ts, u8 *buf, u16 len)
{
	struct spi_transfer xfer = {};
	struct spi_message msg;
	int ret, retries;

	if (len + 1 > NVT_SPI_BUF_SIZE)
		return -EINVAL;

	memset(ts->tx_buf, 0, len + 1);
	ts->tx_buf[0] = NVT_SPI_READ_MASK(buf[0]);

	xfer.tx_buf = ts->tx_buf;
	xfer.rx_buf = ts->rx_buf;
	xfer.len = len + 1; /* +1 dummy byte */

	for (retries = 0; retries < 5; retries++) {
		spi_message_init(&msg);
		spi_message_add_tail(&xfer, &msg);
		ret = spi_sync(ts->spi, &msg);
		if (ret == 0) {
			if (len > 1)
				memcpy(buf + 1, ts->rx_buf + 2, len - 1);
			return 0;
		}
	}

	dev_err(&ts->spi->dev, "SPI read reg 0x%02x len %u failed: %d\n", buf[0], len, ret);
	return ret;
}

static int nvt_spi_write(struct oppo_nt36525b_ts *ts, const u8 *buf, u16 len)
{
	struct spi_transfer xfer = {};
	struct spi_message msg;
	int ret, retries;

	if (len > NVT_SPI_BUF_SIZE)
		return -EINVAL;

	memcpy(ts->tx_buf, buf, len);
	ts->tx_buf[0] = NVT_SPI_WRITE_MASK(buf[0]);

	xfer.tx_buf = ts->tx_buf;
	xfer.len = len;

	for (retries = 0; retries < 5; retries++) {
		spi_message_init(&msg);
		spi_message_add_tail(&xfer, &msg);
		ret = spi_sync(ts->spi, &msg);
		if (ret == 0)
			return 0;
	}

	dev_err(&ts->spi->dev, "SPI write reg 0x%02x len %u failed: %d\n", buf[0], len, ret);
	return ret;
}

static int nvt_set_page(struct oppo_nt36525b_ts *ts, u32 addr)
{
	u8 buf[3] = {
		0xFF,
		(addr >> 15) & 0xFF,
		(addr >> 7) & 0xFF,
	};

	return nvt_spi_write(ts, buf, sizeof(buf));
}

static int nvt_write_addr(struct oppo_nt36525b_ts *ts, u32 addr, u8 val)
{
	u8 buf[2] = { addr & 0x7F, val };
	int ret;

	ret = nvt_set_page(ts, addr);
	if (ret)
		return ret;
	return nvt_spi_write(ts, buf, sizeof(buf));
}

static void nvt_eng_reset(struct oppo_nt36525b_ts *ts)
{
	nvt_write_addr(ts, NVT_ENG_RST_ADDR, 0x5A);
	usleep_range(1000, 2000);
}

static void nvt_bootloader_reset(struct oppo_nt36525b_ts *ts)
{
	nvt_write_addr(ts, NVT_SWRST_N8_ADDR, 0x69);
	msleep(5);
}

static int nvt_check_chip_id(struct oppo_nt36525b_ts *ts)
{
	u8 buf[8];
	int retry;

	for (retry = 0; retry < 5; retry++) {
		nvt_bootloader_reset(ts);
		if (nvt_set_page(ts, NVT_CHIP_ID_PAGE) == 0) {
			memset(buf, 0, sizeof(buf));
			buf[0] = NVT_CHIP_ID_OFF;
			if (nvt_spi_read(ts, buf, 7) == 0) {
				dev_info(&ts->spi->dev,
					 "NT36525B trim ID: %02x %02x %02x %02x %02x %02x\n",
					 buf[1], buf[2], buf[3], buf[4], buf[5], buf[6]);
				if (buf[1] == 0x0B && buf[4] == 0x25 &&
				    buf[5] == 0x65 && buf[6] == 0x03)
					return 0;
			}
		}
		msleep(10);
	}
	return -ENODEV;
}

static int nvt_write_sram_partitions(struct oppo_nt36525b_ts *ts,
				     const struct nvt_bin_map *map, u32 parts,
				     const u8 *fwdata, size_t fwsize)
{
	u8 *chunk;
	u32 list;
	int ret = 0;

	chunk = kzalloc(NVT_SPI_CHUNK_LEN + 2, GFP_KERNEL);
	if (!chunk)
		return -ENOMEM;

	for (list = 0; list < parts; list++) {
		u32 sram = map[list].sram_addr;
		u32 bin = map[list].bin_addr;
		u32 size = map[list].size;

		if (!size)
			continue;
		size += 1; /* Novatek header stores length - 1 */
		if (bin + size > fwsize) {
			dev_err(&ts->spi->dev, "Partition %u out of bounds (%u+%u > %zu)\n",
				list, bin, size, fwsize);
			ret = -EINVAL;
			break;
		}

		while (size > 0) {
			u16 len = min_t(u32, size, NVT_SPI_CHUNK_LEN);

			ret = nvt_set_page(ts, sram);
			if (ret)
				goto out;

			chunk[0] = sram & 0x7F;
			memcpy(chunk + 1, fwdata + bin, len);
			ret = nvt_spi_write(ts, chunk, len + 1);
			if (ret)
				goto out;

			sram += len;
			bin += len;
			size -= len;
		}
	}

out:
	kfree(chunk);
	return ret;
}

static void nvt_set_bld_crc_bank(struct oppo_nt36525b_ts *ts,
				 u32 des_addr, u32 sram_addr,
				 u32 len_addr, u32 size,
				 u32 g_crc_addr, u32 crc)
{
	u8 buf[5];

	nvt_set_page(ts, des_addr);
	buf[0] = des_addr & 0x7F;
	buf[1] = sram_addr & 0xFF;
	buf[2] = (sram_addr >> 8) & 0xFF;
	buf[3] = (sram_addr >> 16) & 0xFF;
	nvt_spi_write(ts, buf, 4);

	buf[0] = len_addr & 0x7F;
	buf[1] = size & 0xFF;
	buf[2] = (size >> 8) & 0xFF;
	nvt_spi_write(ts, buf, 3);

	buf[0] = g_crc_addr & 0x7F;
	buf[1] = crc & 0xFF;
	buf[2] = (crc >> 8) & 0xFF;
	buf[3] = (crc >> 16) & 0xFF;
	buf[4] = (crc >> 24) & 0xFF;
	nvt_spi_write(ts, buf, 5);
}

static int nvt_download_firmware(struct oppo_nt36525b_ts *ts, const struct firmware *fw)
{
	struct nvt_bin_map *map = NULL;
	const u8 *fwdata;
	size_t fwsize;
	u32 tmp_end, pos, parts, list;
	u8 info_sec = 0, ovly_info, ovly_sec;
	u8 buf[18];
	int ret, retry, wait;

	if (!fw || fw->size < 0x40)
		return -EINVAL;

	fwdata = fw->data;
	fwsize = fw->size;

	/* Strip OPPO 80-byte "FwUp" firmware container header if present */
	if (fwsize > 0x50 && memcmp(fwdata, "FwUp", 4) == 0) {
		u32 payload_len = nvt_le32(&fwdata[0x0c]);

		fwdata += 0x50;
		fwsize -= 0x50;
		if (payload_len && payload_len <= fwsize)
			fwsize = payload_len;
	}

	tmp_end = nvt_le32(fwdata);
	pos = 0x30;
	while (pos < tmp_end && pos + 0x10 <= fwsize) {
		info_sec++;
		pos += 0x10;
	}
	ovly_info = (fwdata[0x28] & 0x10) >> 4;
	ovly_sec = ovly_info ? (fwdata[0x28] & 0x0F) : 0;
	parts = 2 + info_sec + ovly_sec;

	map = kcalloc(parts + 1, sizeof(*map), GFP_KERNEL);
	if (!map)
		return -ENOMEM;

	for (list = 0; list < parts; list++) {
		if (list < 2) {
			map[list].bin_addr = nvt_le32(&fwdata[list * 12]);
			map[list].sram_addr = nvt_le32(&fwdata[4 + list * 12]);
			map[list].size = nvt_le32(&fwdata[8 + list * 12]);
			map[list].crc = nvt_le32(&fwdata[0x18 + list * 4]);
		} else if (list < 2 + info_sec) {
			pos = 0x30 + 0x10 * (list - 2);
			map[list].sram_addr = nvt_le32(&fwdata[pos]);
			map[list].size = nvt_le32(&fwdata[pos + 4]);
			map[list].bin_addr = nvt_le32(&fwdata[pos + 8]);
			map[list].crc = nvt_le32(&fwdata[pos + 12]);
		} else {
			pos = map[1].bin_addr + 0x10 * (list - 2 - info_sec);
			if (pos + 16 > fwsize) {
				ret = -EINVAL;
				goto out;
			}
			map[list].sram_addr = nvt_le32(&fwdata[pos]);
			map[list].size = nvt_le32(&fwdata[pos + 4]);
			map[list].bin_addr = nvt_le32(&fwdata[pos + 8]);
			map[list].crc = nvt_le32(&fwdata[pos + 12]);
		}
	}

	for (retry = 0; retry < 3; retry++) {
		nvt_bootloader_reset(ts);

		ret = nvt_write_sram_partitions(ts, map, parts, fwdata, fwsize);
		if (ret)
			continue;

		/* Program ILM & DLM HW CRC registers */
		nvt_set_bld_crc_bank(ts, NVT_ILM_DES_ADDR, map[0].sram_addr,
				     NVT_ILM_LENGTH_ADDR, map[0].size,
				     NVT_G_ILM_CHECKSUM_ADDR, map[0].crc);
		nvt_set_bld_crc_bank(ts, NVT_DLM_DES_ADDR, map[1].sram_addr,
				     NVT_DLM_LENGTH_ADDR, map[1].size,
				     NVT_G_DLM_CHECKSUM_ADDR, map[1].crc);

		/* Enable BLD HW CRC */
		nvt_set_page(ts, NVT_BLD_CRC_EN_ADDR);
		buf[0] = NVT_BLD_CRC_EN_ADDR & 0x7F;
		buf[1] = 0xFF;
		nvt_spi_read(ts, buf, 2);
		buf[0] = NVT_BLD_CRC_EN_ADDR & 0x7F;
		buf[1] |= BIT(7);
		nvt_spi_write(ts, buf, 2);

		/* Clear reset status and enable FW CRC */
		nvt_set_page(ts, NVT_EVENT_BUF_ADDR);
		buf[0] = EVENT_MAP_RESET_COMPLETE & 0x7F;
		buf[1] = 0x00;
		nvt_spi_write(ts, buf, 2);
		buf[0] = EVENT_MAP_HOST_CMD & 0x7F;
		buf[1] = 0xAE;
		nvt_spi_write(ts, buf, 2);

		/* Set Boot Ready */
		nvt_write_addr(ts, NVT_BOOT_RDY_ADDR, 1);
		msleep(5);
		nvt_set_page(ts, NVT_EVENT_BUF_ADDR);

		ret = -ETIMEDOUT;
		for (wait = 0; wait < 25; wait++) {
			msleep(10);
			memset(buf, 0, 8);
			buf[0] = EVENT_MAP_RESET_COMPLETE;
			if (nvt_spi_read(ts, buf, 6) == 0 &&
			    buf[1] >= RESET_STATE_INIT && buf[1] <= RESET_STATE_MAX) {
				ret = 0;
				break;
			}
		}
		if (ret == 0)
			break;
	}

	if (ret == 0) {
		nvt_set_page(ts, NVT_EVENT_BUF_ADDR | EVENT_MAP_FWINFO);
		memset(buf, 0, sizeof(buf));
		buf[0] = EVENT_MAP_FWINFO;
		if (nvt_spi_read(ts, buf, 17) == 0)
			ts->fw_ver = buf[1];

		nvt_set_page(ts, NVT_EVENT_BUF_ADDR | EVENT_MAP_PROJECTID);
		memset(buf, 0, 4);
		buf[0] = EVENT_MAP_PROJECTID;
		if (nvt_spi_read(ts, buf, 3) == 0)
			ts->pid = ((u16)buf[2] << 8) | buf[1];

		nvt_set_page(ts, NVT_EVENT_BUF_ADDR);
		dev_info(&ts->spi->dev,
			 "NT36525B firmware booted OK! fw_ver=0x%02x pid=0x%04x (%u partitions)\n",
			 ts->fw_ver, ts->pid, parts);
	}

out:
	kfree(map);
	return ret;
}

static int nvt_load_fw_sync(struct oppo_nt36525b_ts *ts, const struct firmware *fw)
{
	int ret;

	mutex_lock(&ts->lock);
	if (ts->irq_enabled) {
		disable_irq(ts->spi->irq);
		ts->irq_enabled = false;
	}

	if (ts->reset_gpio)
		gpiod_set_value_cansleep(ts->reset_gpio, 0); /* physical HIGH */

	nvt_eng_reset(ts);
	ret = nvt_download_firmware(ts, fw);
	if (ret == 0) {
		if (!ts->cached_fw && fw->data && fw->size > 0) {
			ts->cached_fw = kmemdup(fw->data, fw->size, GFP_KERNEL);
			if (ts->cached_fw)
				ts->cached_fw_len = fw->size;
		}
		ts->wdt_consec = 0;
		ts->fw_ready = true;
		enable_irq(ts->spi->irq);
		ts->irq_enabled = true;
	}
	mutex_unlock(&ts->lock);
	return ret;
}

static void nvt_reload_work_fn(struct work_struct *work)
{
	struct oppo_nt36525b_ts *ts = container_of(work, struct oppo_nt36525b_ts, reload_work);
	struct firmware fw_local;
	const struct firmware *fw = NULL;
	int ret;

	if (ts->cached_fw && ts->cached_fw_len > 0) {
		fw_local.data = ts->cached_fw;
		fw_local.size = ts->cached_fw_len;
		nvt_load_fw_sync(ts, &fw_local);
		return;
	}

	ret = request_firmware(&fw, ts->fw_name, &ts->spi->dev);
	if (ret == 0 && fw) {
		nvt_load_fw_sync(ts, fw);
		release_firmware(fw);
	}
}

void oppo_nt36525b_ts_notify_panel_on(void)
{
	struct oppo_nt36525b_ts *ts = READ_ONCE(g_nvt_ts);

	if (ts)
		schedule_work(&ts->reload_work);
}
EXPORT_SYMBOL_GPL(oppo_nt36525b_ts_notify_panel_on);

static void nvt_fw_cb(const struct firmware *fw, void *context)
{
	struct oppo_nt36525b_ts *ts = context;

	if (!fw) {
		dev_info(&ts->spi->dev,
			 "NT36525B fw '%s' not available yet (write 1 to load_fw once mounted)\n",
			 ts->fw_name);
		return;
	}
	nvt_load_fw_sync(ts, fw);
	release_firmware(fw);
}

static ssize_t load_fw_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct oppo_nt36525b_ts *ts = dev_get_drvdata(dev);
	const struct firmware *fw = NULL;
	int ret;

	ret = request_firmware(&fw, ts->fw_name, dev);
	if (ret) {
		dev_err(dev, "request_firmware(%s) failed: %d\n", ts->fw_name, ret);
		return ret;
	}
	ret = nvt_load_fw_sync(ts, fw);
	release_firmware(fw);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(load_fw);

static ssize_t fw_info_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct oppo_nt36525b_ts *ts = dev_get_drvdata(dev);

	return sysfs_emit(buf,
		"ready=%d fw_ver=0x%02x pid=0x%04x fw=%s cached=%zu\n"
		"irq=%u ok=%u touch=%u csum_fail=%u esd=%u wdt=%u\n"
		"last_pt=%*ph pt65=0x%02x calc=0x%02x\n",
		ts->fw_ready ? 1 : 0, ts->fw_ver, ts->pid, ts->fw_name, ts->cached_fw_len,
		ts->irq_cnt, ts->ok_cnt, ts->touch_cnt, ts->csum_fail, ts->esd_cnt, ts->wdt_cnt,
		16, ts->last_pt, ts->last_pt65, ts->last_calc);
}
static DEVICE_ATTR_RO(fw_info);

static struct attribute *nvt_attrs[] = {
	&dev_attr_load_fw.attr,
	&dev_attr_fw_info.attr,
	NULL,
};
ATTRIBUTE_GROUPS(nvt);

static u8 nvt_point_checksum_calc(const u8 *buf, u8 len)
{
	u8 sum = 0;
	u8 i;

	for (i = 0; i < len - 1; i++)
		sum += buf[i + 1];
	return (u8)((~sum) + 1);
}

static irqreturn_t nvt_irq_handler(int irq, void *dev_id)
{
	struct oppo_nt36525b_ts *ts = dev_id;
	u8 pt[NVT_POINT_DATA_LEN + 2];
	bool active[NVT_MAX_TOUCHES] = {};
	bool any_touch = false;
	u8 calc;
	int i, ret;

	mutex_lock(&ts->lock);
	if (!ts->fw_ready) {
		mutex_unlock(&ts->lock);
		return IRQ_HANDLED;
	}

	ts->irq_cnt++;
	nvt_set_page(ts, NVT_EVENT_BUF_ADDR);
	memset(pt, 0, sizeof(pt));
	pt[0] = 0x00;
	ret = nvt_spi_read(ts, pt, NVT_POINT_DATA_LEN + 1);
	mutex_unlock(&ts->lock);

	if (ret)
		return IRQ_HANDLED;

	memcpy(ts->last_pt, pt + 1, sizeof(ts->last_pt));
	ts->last_pt65 = pt[NVT_POINT_CHECKSUM_LEN];
	calc = nvt_point_checksum_calc(pt, NVT_POINT_CHECKSUM_LEN);
	ts->last_calc = calc;

	/* Ignore ESD heartbeat (0x77) or recover WDT pattern (0xFD/0xFE) */
	if (pt[1] == 0x77 && pt[2] == 0x77 && pt[3] == 0x77) {
		ts->esd_cnt++;
		ts->wdt_consec = 0;
		return IRQ_HANDLED;
	}
	if ((pt[1] == 0xFD && pt[2] == 0xFD && pt[3] == 0xFD) ||
	    (pt[1] == 0xFE && pt[2] == 0xFE && pt[3] == 0xFE)) {
		ts->wdt_cnt++;
		ts->wdt_consec++;
		if (ts->wdt_consec >= 12) {
			ts->wdt_consec = 0;
			schedule_work(&ts->reload_work);
		}
		return IRQ_HANDLED;
	}
	ts->wdt_consec = 0;

	if (calc != pt[NVT_POINT_CHECKSUM_LEN]) {
		ts->csum_fail++;
		if (ts->csum_fail <= 5) {
			dev_warn(&ts->spi->dev,
				 "NT36525B csum mismatch: pt65=0x%02x calc=0x%02x pt[1..12]=%12ph\n",
				 pt[NVT_POINT_CHECKSUM_LEN], calc, pt + 1);
		}
		return IRQ_HANDLED;
	}

	ts->ok_cnt++;
	for (i = 0; i < NVT_MAX_TOUCHES; i++) {
		int pos = 1 + 6 * i;
		u8 id = (pt[pos] >> 3);
		u8 status = pt[pos] & 0x07;

		if (id == 0 || id > NVT_MAX_TOUCHES)
			continue;
		id -= 1;

		if (status == 0x01 || status == 0x02) {
			u32 x = ((u32)pt[pos + 1] << 4) | (pt[pos + 3] >> 4);
			u32 y = ((u32)pt[pos + 2] << 4) | (pt[pos + 3] & 0x0F);
			u32 w = pt[pos + 4] ? pt[pos + 4] : 1;
			u32 p = (i < 2) ? ((u32)pt[pos + 5] | ((u32)pt[i + 63] << 8)) : pt[pos + 5];

			if (x >= NVT_PANEL_WIDTH)
				x = NVT_PANEL_WIDTH - 1;
			if (y >= NVT_PANEL_HEIGHT)
				y = NVT_PANEL_HEIGHT - 1;
			if (p == 0)
				p = 1;
			if (p > 1000)
				p = 1000;

			active[id] = true;
			any_touch = true;
			input_mt_slot(ts->input, id);
			input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, true);
			input_report_abs(ts->input, ABS_MT_POSITION_X, x);
			input_report_abs(ts->input, ABS_MT_POSITION_Y, y);
			input_report_abs(ts->input, ABS_MT_TOUCH_MAJOR, w);
			input_report_abs(ts->input, ABS_MT_PRESSURE, p);
		}
	}
	if (any_touch)
		ts->touch_cnt++;

	for (i = 0; i < NVT_MAX_TOUCHES; i++) {
		if (!active[i]) {
			input_mt_slot(ts->input, i);
			input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, false);
		}
	}

	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
	return IRQ_HANDLED;
}

static int oppo_nt36525b_spi_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct oppo_nt36525b_ts *ts;
	int ret;

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;

	ts->tx_buf = devm_kzalloc(dev, NVT_SPI_BUF_SIZE, GFP_KERNEL);
	ts->rx_buf = devm_kzalloc(dev, NVT_SPI_BUF_SIZE, GFP_KERNEL);
	if (!ts->tx_buf || !ts->rx_buf)
		return -ENOMEM;

	ts->spi = spi;
	mutex_init(&ts->lock);
	INIT_WORK(&ts->reload_work, nvt_reload_work_fn);
	spi_set_drvdata(spi, ts);
	WRITE_ONCE(g_nvt_ts, ts);

	spi->mode = SPI_MODE_0;
	spi->bits_per_word = 8;
	ret = spi_setup(spi);
	if (ret)
		return dev_err_probe(dev, ret, "spi_setup failed\n");

	if (device_property_read_string(dev, "firmware-name", &ts->fw_name))
		ts->fw_name = NVT_DEFAULT_FW_NAME;

	ts->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(ts->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ts->reset_gpio), "Failed to get reset-gpios\n");

	nvt_eng_reset(ts);
	ret = nvt_check_chip_id(ts);
	if (ret) {
		dev_warn(dev, "NT36525B chip ID check returned %d (continuing for deferred fw load)\n", ret);
	}

	ts->input = devm_input_allocate_device(dev);
	if (!ts->input)
		return -ENOMEM;

	ts->input->name = "oppo_nt36525b_ts";
	ts->input->phys = "spi/input0";
	ts->input->id.bustype = BUS_SPI;
	ts->input->dev.parent = dev;

	input_set_abs_params(ts->input, ABS_MT_POSITION_X, 0, NVT_PANEL_WIDTH - 1, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_POSITION_Y, 0, NVT_PANEL_HEIGHT - 1, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_PRESSURE, 0, 1000, 0, 0);

	ret = input_mt_init_slots(ts->input, NVT_MAX_TOUCHES,
				  INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED);
	if (ret)
		return dev_err_probe(dev, ret, "input_mt_init_slots failed\n");

	ret = input_register_device(ts->input);
	if (ret)
		return dev_err_probe(dev, ret, "input_register_device failed\n");

	ret = devm_request_threaded_irq(dev, spi->irq, NULL, nvt_irq_handler,
					IRQF_TRIGGER_FALLING | IRQF_ONESHOT | IRQF_NO_AUTOEN,
					"oppo_nt36525b_ts", ts);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to request touch IRQ %d\n", spi->irq);

	/* Non-blocking async firmware load; can also be triggered via sysfs load_fw */
	request_firmware_nowait(THIS_MODULE, true, ts->fw_name, dev, GFP_KERNEL, ts, nvt_fw_cb);

	dev_info(dev, "OPPO PCHM30 Novatek NT36525B SPI NoFlash touch probed (irq=%d, fw=%s)\n",
		 spi->irq, ts->fw_name);
	return 0;
}

static const struct spi_device_id oppo_nt36525b_spi_id[] = {
	{ "pchm30-nt36525b-spi", 0 },
	{ }
};
MODULE_DEVICE_TABLE(spi, oppo_nt36525b_spi_id);

static const struct of_device_id oppo_nt36525b_spi_of_match[] = {
	{ .compatible = "oppo,pchm30-nt36525b-spi" },
	{ }
};
MODULE_DEVICE_TABLE(of, oppo_nt36525b_spi_of_match);

static struct spi_driver oppo_nt36525b_spi_driver = {
	.probe = oppo_nt36525b_spi_probe,
	.id_table = oppo_nt36525b_spi_id,
	.driver = {
		.name = "touch-oppo-nt36525b-spi",
		.of_match_table = oppo_nt36525b_spi_of_match,
		.dev_groups = nvt_groups,
	},
};
module_spi_driver(oppo_nt36525b_spi_driver);

MODULE_AUTHOR("PCHM30 Mainline Bring-up");
MODULE_DESCRIPTION("Novatek NT36525B SPI NoFlash touchscreen driver for OPPO PCHM30");
MODULE_LICENSE("GPL");
