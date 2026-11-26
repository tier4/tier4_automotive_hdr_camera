/*
 * tier4_imsx490.c - imx490 sensor driver
 *
 * Copyright (c) 2022-2023, TIER IV Inc. All rights reserved.
 * Copyright (c) 2018-2021, NVIDIA CORPORATION.  All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms and conditions of the GNU General Public License,
 * version 2, as published by the Free Software Foundation.
 *
 * This program is distributed in the hope it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <linux/bitops.h>
#include <linux/device.h>
#include <linux/gpio.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/of_gpio.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <media/tegracam_core.h>

#include "tier4-eeprom.h"
#include "tier4-fpga.h"
#include "tier4-gmsl-link.h"
#include "tier4-gw5300.h"
#include "tier4-hw-model.h"
#include "tier4-isx021-extern.h"
#include "tier4-max9295.h"
#include "tier4-max9296.h"

MODULE_SOFTDEP("pre: tier4_max9296");
MODULE_SOFTDEP("pre: tier4_max9295");
MODULE_SOFTDEP("pre: tier4_gw5300");
MODULE_SOFTDEP("pre: tier4_fpga");
MODULE_SOFTDEP("pre: tier4_isx021");

#define USE_DISTORTION_CORRECTION 1

// Register Address

#define IMX490_DEFAULT_FRAME_LENGTH (2000)

#define BIT_SHIFT_8 8
#define BIT_SHIFT_16 16
#define MASK_1_BIT 0x1
#define MASK_4_BIT 0xF
#define MASK_8_BIT 0xFF

#define NO_ERROR 0
#define NO_C2_CAMERA (-490)

#define TIME_120_MILISEC 120000
#define TIME_121_MILISEC 121000

#define ISP_PRIM_SLAVE_ADDR 0x6D

#define TIER4_C2_CAMERA 1

#define SENSOR_ID_IMX490 490

#define MAX_NUM_CAMERA 8

#define FSYNC_FREQ_HZ 10

enum {
	IMX490_MODE_2880x1860_CROP_30FPS,
	IMX490_MODE_START_STREAM,
	IMX490_MODE_STOP_STREAM,
};

static const int tier4_imx490_30fps[] = {
	30,
};
static const struct camera_common_frmfmt tier4_imx490_frmfmt[] = {
	{ { 2880, 1860 },
	  tier4_imx490_30fps,
	  1,
	  0,
	  IMX490_MODE_2880x1860_CROP_30FPS },
};

const struct of_device_id tier4_imx490_of_match[] = {
	{
		.compatible = "nvidia,tier4_imx490",
	},
	{
		.compatible = "nvidia,tier4mp_imx490",
	},
	{},
};

MODULE_DEVICE_TABLE(of, tier4_imx490_of_match);

#define IMX490_MIN_EXPOSURE_TIME 11000 // 11 milisecond
#define IMX490_MAX_EXPOSURE_TIME 33000 // 33 milisecond

// Default values for the TIERIV private V4L2 controls (formerly module parameters)
#define IMX490_DEFAULT_TRIGGER_MODE 0
#define IMX490_DEFAULT_FSYNC_MFP (-1)
#define IMX490_DEFAULT_LDC 1
#define IMX490_DEFAULT_READOUT_DELAY 0

#define TIERIV_C2_CAMERA_CID_BASE (V4L2_CTRL_CLASS_CAMERA | 0x6000)
#define TIERIV_C2_CAMERA_CID_LDC (TIERIV_C2_CAMERA_CID_BASE + 2)
#define TIERIV_C2_CAMERA_CID_TRIGGER_MODE (TIERIV_C2_CAMERA_CID_BASE + 3)
#define TIERIV_C2_CAMERA_CID_SHUTTER_TIME_MIN (TIERIV_C2_CAMERA_CID_BASE + 4)
#define TIERIV_C2_CAMERA_CID_SHUTTER_TIME_MAX (TIERIV_C2_CAMERA_CID_BASE + 5)
#define TIERIV_C2_CAMERA_CID_READOUT_DELAY (TIERIV_C2_CAMERA_CID_BASE + 6)
#define TIERIV_C2_CAMERA_CID_FSYNC_MFP (TIERIV_C2_CAMERA_CID_BASE + 7)
#define TIERIV_C2_CAMERA_CID_ISP_PARAM (TIERIV_C2_CAMERA_CID_BASE + 8)
// ISP_PARAM reserves CIDs ISP_PARAM+1 .. ISP_PARAM+ARRAY_SIZE(list) for
// its sub-controls, so later CIDs need to stay clear of that range.
#define TIERIV_C2_CAMERA_CID_CAMERA_TYPE (TIERIV_C2_CAMERA_CID_BASE + 100)
#define TIERIV_C2_CAMERA_CID_H_REVERSE (TIERIV_C2_CAMERA_CID_BASE + 101)
#define TIERIV_C2_CAMERA_CID_V_REVERSE (TIERIV_C2_CAMERA_CID_BASE + 102)
// On-board EEPROM device-info fields (MP cameras only), read once at
// serializer setup by tier4_eeprom_read_device_info().
#define TIERIV_C2_CAMERA_CID_EEPROM_SERIAL_NUMBER (TIERIV_C2_CAMERA_CID_BASE + 105)
#define TIERIV_C2_CAMERA_CID_EEPROM_SHORT_MODEL (TIERIV_C2_CAMERA_CID_BASE + 106)
#define TIERIV_C2_CAMERA_CID_EEPROM_MODEL_NAME (TIERIV_C2_CAMERA_CID_BASE + 107)
#define TIERIV_C2_CAMERA_CID_EEPROM_PART_NUMBER (TIERIV_C2_CAMERA_CID_BASE + 108)
#define TIERIV_C2_CAMERA_CID_EEPROM_REGION_CODE (TIERIV_C2_CAMERA_CID_BASE + 109)

#define TIER4_IMX490_CAMERA_TYPE_STR_MAX_LEN 15

// Indices into tier4_imx490_private_ctrl_list[] / priv->ctrls[] (must match
// the order of the entries in tier4_imx490_private_ctrl_list below).
enum {
	IMX490_CTRL_LDC,
	IMX490_CTRL_TRIGGER_MODE,
	IMX490_CTRL_SHUTTER_TIME_MIN,
	IMX490_CTRL_SHUTTER_TIME_MAX,
	IMX490_CTRL_READOUT_DELAY,
	IMX490_CTRL_FSYNC_MFP,
	IMX490_CTRL_ISP_PARAM,
};

static int tier4_imx490_set_private_ctrls(struct v4l2_ctrl *ctrl);
static int tier4_imx490_get_private_ctrls(struct v4l2_ctrl *ctrl);
static const struct v4l2_ctrl_ops tier4_imx490_private_ctrl_ops = {
	.s_ctrl = tier4_imx490_set_private_ctrls,
	.g_volatile_ctrl = tier4_imx490_get_private_ctrls,
};

struct isp_param_ctrl_priv {
	u16 param_id;
	u8 param_type;
};

struct v4l2_ctrl_config_entry {
	const struct v4l2_ctrl_config config;
	struct isp_param_ctrl_priv isp_param_priv;
};

#define V4L2_CTRL_CFG_ISP_PARAM(_id_idx, _name, _type, _param_id, _p_type, \
		_min, _max, _step, _def) \
	{ \
		.config = { \
			.ops = &tier4_imx490_private_ctrl_ops, \
			.id = TIERIV_C2_CAMERA_CID_ISP_PARAM + 1 + (_id_idx), \
			.name = _name, \
			.type = _type, \
			.min = _min, \
			.max = _max, \
			.step = _step, \
			.def = _def, \
			.flags = V4L2_CTRL_FLAG_VOLATILE | \
				V4L2_CTRL_FLAG_EXECUTE_ON_WRITE, \
		}, \
		.isp_param_priv = { \
			.param_id = _param_id, \
			.param_type = _p_type, \
		}, \
	}

static struct v4l2_ctrl_config_entry tier4_imx490_private_ctrl_list[] = {
	{
		.config = {
			.ops = &tier4_imx490_private_ctrl_ops,
			.id = TIERIV_C2_CAMERA_CID_LDC,
			.name = "T4 LDC",
			.type = V4L2_CTRL_TYPE_BOOLEAN,
			.min = 0,
			.max = 1,
			.step = 1,
			.def = IMX490_DEFAULT_LDC,
			.flags = 0,
		}
	},
	{
		.config = {
			.ops = &tier4_imx490_private_ctrl_ops,
			.id = TIERIV_C2_CAMERA_CID_TRIGGER_MODE,
			.name = "T4 Trigger Mode",
			.type = V4L2_CTRL_TYPE_MENU,
			.min = GW5300_MASTER_MODE_10FPS,
			.max = GW5300_MODE_MAX - 1,
			.def = IMX490_DEFAULT_TRIGGER_MODE,
			.qmenu = gw5300_mode_name,
			.flags = 0,
		}
	},
	{
		.config = {
			.ops = &tier4_imx490_private_ctrl_ops,
			.id = TIERIV_C2_CAMERA_CID_SHUTTER_TIME_MIN,
			.name = "T4 Shutter Time Min [us]",
			.type = V4L2_CTRL_TYPE_INTEGER,
			.min = 0,
			.max = 0xffffff,
			.step = 1,
			.def = IMX490_MIN_EXPOSURE_TIME,
			.flags = 0,
		}
	},
	{
		.config = {
			.ops = &tier4_imx490_private_ctrl_ops,
			.id = TIERIV_C2_CAMERA_CID_SHUTTER_TIME_MAX,
			.name = "T4 Shutter Time Max [us]",
			.type = V4L2_CTRL_TYPE_INTEGER,
			.min = 0,
			.max = 0xffffff,
			.step = 1,
			.def = IMX490_MAX_EXPOSURE_TIME,
			.flags = 0,
		}
	},
	{
		.config = {
			.ops = &tier4_imx490_private_ctrl_ops,
			.id = TIERIV_C2_CAMERA_CID_READOUT_DELAY,
			.name = "T4 Readout Delay [us]",
			.type = V4L2_CTRL_TYPE_INTEGER,
			.min = 0,
			.max = 0xffffff,
			.step = 1,
			.def = IMX490_DEFAULT_READOUT_DELAY,
			.flags = 0,
		}
	},
	{
		.config = {
			.ops = &tier4_imx490_private_ctrl_ops,
			.id = TIERIV_C2_CAMERA_CID_FSYNC_MFP,
			.name = "T4 Fsync MFP",
			.type = V4L2_CTRL_TYPE_INTEGER,
			.min = -1, // -1: use DT fsync_gpi, else MFP0
			.max = 10, // valid MFP pins are 0..10
			.step = 1,
			.def = IMX490_DEFAULT_FSYNC_MFP,
			.flags = 0,
		}
	},
	{
		.config = {
			.ops = &tier4_imx490_private_ctrl_ops,
			.type_ops = &tier4_gw5300_isp_param_type_ops,
			.id = TIERIV_C2_CAMERA_CID_ISP_PARAM,
			.name = "T4 ISP Parameter",
			.type = TIER4_GW5300_CTRL_TYPE_ISP_PARAM,
			.elem_size = sizeof(struct tier4_gw5300_isp_param),
			.flags = V4L2_CTRL_FLAG_HAS_PAYLOAD |
				V4L2_CTRL_FLAG_EXECUTE_ON_WRITE,
		}
	},
	V4L2_CTRL_CFG_ISP_PARAM(
		0,
		"T4 Enable LocalToneMapping",
		V4L2_CTRL_TYPE_BOOLEAN,
		101,
		TIER4_GW5300_PARAM_UINT8,
		0,
		1,
		1,
		0
	),
	V4L2_CTRL_CFG_ISP_PARAM(
		1,
		"T4 LocalToneMapping Filter Mux",
		V4L2_CTRL_TYPE_BOOLEAN,
		117,
		TIER4_GW5300_PARAM_UINT8,
		0,
		1,
		1,
		0
	),
	V4L2_CTRL_CFG_ISP_PARAM(
		2,
		"T4 Enable LocalToneMapping Adaptive",
		V4L2_CTRL_TYPE_BOOLEAN,
		145,
		TIER4_GW5300_PARAM_UINT8,
		0,
		1,
		1,
		0
	),
	V4L2_CTRL_CFG_ISP_PARAM(
		3,
		"T4 LocalToneMapping Dark Enh",
		V4L2_CTRL_TYPE_INTEGER,
		118,
		TIER4_GW5300_PARAM_UINT16,
		0,
		65535,
		1,
		0
	),
	V4L2_CTRL_CFG_ISP_PARAM(
		4,
		"T4 LocalToneMapping Str InROI",
		V4L2_CTRL_TYPE_INTEGER,
		108,
		TIER4_GW5300_PARAM_UINT16,
		0,
		1023,
		1,
		512
	),
	V4L2_CTRL_CFG_ISP_PARAM(
		5,
		"T4 LocalToneMapping Bright Pr",
		V4L2_CTRL_TYPE_INTEGER,
		115,
		TIER4_GW5300_PARAM_UINT8,
		0,
		255,
		1,
		200
	),
	// The ISP holds the AE target as a float; the control carries whole
	// units and is converted in tier4_imx490_{get,set}_private_ctrls().
	V4L2_CTRL_CFG_ISP_PARAM(
		6,
		"T4 AE Target",
		V4L2_CTRL_TYPE_INTEGER,
		13,
		TIER4_GW5300_PARAM_FLOAT,
		1,
		255,
		1,
		128
	),
	// 1.7 fixed-point: 128 is unity, larger values saturate more.
	V4L2_CTRL_CFG_ISP_PARAM(
		7,
		"T4 Color Saturation Strength",
		V4L2_CTRL_TYPE_INTEGER,
		811,
		TIER4_GW5300_PARAM_UINT8,
		0,
		255,
		1,
		100
	),
	V4L2_CTRL_CFG_ISP_PARAM(
		8,
		"T4 Enable Color Adaptive Sat",
		V4L2_CTRL_TYPE_BOOLEAN,
		810,
		TIER4_GW5300_PARAM_UINT8,
		0,
		1,
		1,
		1
	),
	V4L2_CTRL_CFG_ISP_PARAM(
		9,
		"T4 AE Max Sensor Gain",
		V4L2_CTRL_TYPE_INTEGER,
		22,
		TIER4_GW5300_PARAM_FLOAT,
		0,
		255,
		1,
		64
	),
	V4L2_CTRL_CFG_ISP_PARAM(
		10,
		"T4 AE Max ISP Gain",
		V4L2_CTRL_TYPE_INTEGER,
		38,
		TIER4_GW5300_PARAM_FLOAT,
		1,
		30,
		1,
		3
	),
	V4L2_CTRL_CFG_ISP_PARAM(
		11,
		"T4 LocalToneMapping Svariance",
		V4L2_CTRL_TYPE_INTEGER,
		116,
		TIER4_GW5300_PARAM_UINT8,
		0,
		15,
		1,
		8
	),
	{
		.config = {
			.ops = &tier4_imx490_private_ctrl_ops,
			.id = TIERIV_C2_CAMERA_CID_CAMERA_TYPE,
			.name = "T4 Camera Type",
			.type = V4L2_CTRL_TYPE_STRING,
			.min = 0,
			.max = TIER4_IMX490_CAMERA_TYPE_STR_MAX_LEN,
			.step = 1,
			.flags = V4L2_CTRL_FLAG_READ_ONLY | V4L2_CTRL_FLAG_VOLATILE,
		}
	},
	{
		.config = {
			.ops = &tier4_imx490_private_ctrl_ops,
			.id = TIERIV_C2_CAMERA_CID_H_REVERSE,
			.name = "T4 Horizontal Reverse",
			.type = V4L2_CTRL_TYPE_BOOLEAN,
			.min = 0,
			.max = 1,
			.step = 1,
			.def = 0,
			.flags = 0,
		}
	},
	{
		.config = {
			.ops = &tier4_imx490_private_ctrl_ops,
			.id = TIERIV_C2_CAMERA_CID_V_REVERSE,
			.name = "T4 Vertical Reverse",
			.type = V4L2_CTRL_TYPE_BOOLEAN,
			.min = 0,
			.max = 1,
			.step = 1,
			.def = 0,
			.flags = 0,
		}
	},
	{
		.config = {
			.ops = &tier4_imx490_private_ctrl_ops,
			.id = TIERIV_C2_CAMERA_CID_EEPROM_SERIAL_NUMBER,
			.name = "T4 EEPROM Serial Number",
			.type = V4L2_CTRL_TYPE_STRING,
			.min = 0,
			.max = TIER4_EEPROM_FIELD_MAX_LEN - 1,
			.step = 1,
			.flags = V4L2_CTRL_FLAG_READ_ONLY | V4L2_CTRL_FLAG_VOLATILE,
		}
	},
	{
		.config = {
			.ops = &tier4_imx490_private_ctrl_ops,
			.id = TIERIV_C2_CAMERA_CID_EEPROM_SHORT_MODEL,
			.name = "T4 EEPROM Short Model",
			.type = V4L2_CTRL_TYPE_STRING,
			.min = 0,
			.max = TIER4_EEPROM_FIELD_MAX_LEN - 1,
			.step = 1,
			.flags = V4L2_CTRL_FLAG_READ_ONLY | V4L2_CTRL_FLAG_VOLATILE,
		}
	},
	{
		.config = {
			.ops = &tier4_imx490_private_ctrl_ops,
			.id = TIERIV_C2_CAMERA_CID_EEPROM_MODEL_NAME,
			.name = "T4 EEPROM Model Name",
			.type = V4L2_CTRL_TYPE_STRING,
			.min = 0,
			.max = TIER4_EEPROM_FIELD_MAX_LEN - 1,
			.step = 1,
			.flags = V4L2_CTRL_FLAG_READ_ONLY | V4L2_CTRL_FLAG_VOLATILE,
		}
	},
	{
		.config = {
			.ops = &tier4_imx490_private_ctrl_ops,
			.id = TIERIV_C2_CAMERA_CID_EEPROM_PART_NUMBER,
			.name = "T4 EEPROM Part Number",
			.type = V4L2_CTRL_TYPE_STRING,
			.min = 0,
			.max = TIER4_EEPROM_FIELD_MAX_LEN - 1,
			.step = 1,
			.flags = V4L2_CTRL_FLAG_READ_ONLY | V4L2_CTRL_FLAG_VOLATILE,
		}
	},
	{
		.config = {
			.ops = &tier4_imx490_private_ctrl_ops,
			.id = TIERIV_C2_CAMERA_CID_EEPROM_REGION_CODE,
			.name = "T4 EEPROM Region Code",
			.type = V4L2_CTRL_TYPE_STRING,
			.min = 0,
			.max = TIER4_EEPROM_FIELD_MAX_LEN - 1,
			.step = 1,
			.flags = V4L2_CTRL_FLAG_READ_ONLY | V4L2_CTRL_FLAG_VOLATILE,
		}
	}
};

// If you add new ioctl VIDIOC_S_EXT_CTRLS function, please add new CID to the following table.
// and define the CID number in  nvidia/include/media/tegra-v4l2-camera.h

static const u32 ctrl_cid_list[] = {
	TEGRA_CAMERA_CID_GAIN,		 TEGRA_CAMERA_CID_EXPOSURE,
	TEGRA_CAMERA_CID_EXPOSURE_SHORT, TEGRA_CAMERA_CID_FRAME_RATE,
	TEGRA_CAMERA_CID_HDR_EN,
	//  TEGRA_CAMERA_CID_DISTORTION_CORRECTION,
};

struct tier4_imx490 {
	struct i2c_client *i2c_client;
	const struct i2c_device_id *id;
	struct v4l2_subdev *subdev;
	struct device *ser_dev;
	struct device *dser_dev;
	struct device *isp_dev;
	struct tier4_gmsl_link_ctx g_ctx;
	u32 frame_length;
	struct camera_common_data *s_data;
	struct tegracam_device *tc_dev;
	int trigger_mode;
	bool distortion_correction;
	bool last_distortion_correction;
	bool auto_exposure;
	bool inhibit_fpga_access;
	u32 h_reverse;
	u32 v_reverse;
	struct device *fpga_dev;
	atomic_t test_hw_fault;

	const char *compatible;
	enum tier4_camera_type cam_type;
	char fov[8];
	struct tier4_eeprom_info eeprom_info;

	struct v4l2_ctrl_handler ctrl_handler;
	struct v4l2_ctrl *ctrls[ARRAY_SIZE(tier4_imx490_private_ctrl_list)];
};

static const struct regmap_config tier4_sensor_regmap_config = {
	.reg_bits = 16,
	.val_bits = 8,
	.cache_type = REGCACHE_NONE,
};

struct st_priv {
	struct i2c_client *p_client;
	struct tier4_imx490 *p_priv;
	struct tegracam_device *p_tc_dev;
	bool isp_ser_shutdown;
	bool des_shutdown;
	bool running;
};

static struct st_priv wst_priv[MAX_NUM_CAMERA];

static struct mutex tier4_imx490_lock;

static int camera_channel_count;

// The former module parameters (trigger_mode, fsync_mfp,
// enable_distortion_correction, readout_delay (formerly internal_delay),
// shutter_time_min, shutter_time_max) are now per-camera TIERIV V4L2
// controls. See tier4_imx490_private_ctrl_list[] and priv->ctrls[].

static char upper(char c)
{
	if ('a' <= c && c <= 'z') {
		c = c - ('a' - 'A');
	}
	return c;
}

static void to_upper_string(char *out, const char *in)
{
	int i;

	i = 0;
	while (in[i] != '\0') {
		out[i] = upper(in[i]);
		i++;
	}
}

static inline int tier4_imx490_read_reg(struct camera_common_data *s_data,
					u16 addr, u8 *val)
{
	int err = 0;
	u32 reg_val = 0;

	err = regmap_read(s_data->regmap, addr, &reg_val);

	if (err) {
		dev_err(s_data->dev, "[%s] : I2C read failed, address=0x%x\n",
			__func__, addr);
	} else {
		*val = reg_val & 0xFF;
	}
	return err;
}

static int tier4_imx490_write_reg(struct camera_common_data *s_data, u16 addr,
				  u8 val)
{
	int err = 0;

	err = regmap_write(s_data->regmap, addr, val);

	if (err) {
		dev_err(s_data->dev, "[%s] : I2C write failed at x%x=[0x%x]\n",
			__func__, addr, val);
	}

	return err;
}

// ------------------------------------------------

static ssize_t
test_hw_fault_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct camera_common_data *s_data = to_camera_common_data(dev);
	struct tier4_imx490 *priv = s_data->priv;

	return sprintf(buf, "%d\n", atomic_read(&priv->test_hw_fault));
}

static ssize_t
test_hw_fault_store(struct device *dev, struct device_attribute *attr,
			const char *buf, size_t count)
{
	struct camera_common_data *s_data = to_camera_common_data(dev);
	struct tier4_imx490 *priv = s_data->priv;
	long long enable_test;
	int err;

	dev_info(dev, "%s: setting sensor pseudo error state: %s\n",
			__func__, buf);

	err = kstrtoull(buf, 10, &enable_test);
	if (err)
		return err;
	atomic_set(&priv->test_hw_fault, enable_test);

	mutex_lock(&tier4_imx490_lock);
	err = tier4_gw5300_c2_test_hw_fault(priv->isp_dev, enable_test);
	mutex_unlock(&tier4_imx490_lock);

	if (err)
		dev_err(dev, "%s: failed to enable pseudo error: %d\n",
				__func__, err);

	return err ? err : count;
}
static DEVICE_ATTR_RW(test_hw_fault);

static int tier4_imx490_set_fsync_trigger_mode(struct tier4_imx490 *priv,
					       int mode)
{
	int err = 0;
	struct device *dev = priv->s_data->dev;
	int des_num = 0;

	if ((priv->g_ctx.hardware_model == HW_MODEL_ADLINK_ROSCUBE_XAVIER) ||
	    (priv->g_ctx.hardware_model == HW_MODEL_ADLINK_ROSCUBE_ORIN)) {
		priv->inhibit_fpga_access = false;

		dev_info(dev, "[%s] : Set fsync trigger mode.\n", __func__);

		err = tier4_fpga_check_access(priv->fpga_dev);
		if (err) {
			priv->inhibit_fpga_access = true;
		}

		if (tier4_fpga_get_fsync_mode() == FPGA_FSYNC_MODE_DISABLE) {
			dev_info(dev, "[%s] : Disabling FPGA fsync.\n",
				 __func__);

			err = tier4_fpga_disable_fsync_mode(priv->fpga_dev);
			if (err) {
				dev_err(dev,
					"[%s] : Disabling FPGA fsync failed.\n",
					__func__);
				if (!priv->inhibit_fpga_access) {
					return err;
				}
			}
		} else {
			err = tier4_fpga_enable_fsync_mode(priv->fpga_dev);
			if (err) {
				dev_err(dev,
					"[%s] : Enabling FPGA generate fsync failed.\n",
					__func__);
				if (!priv->inhibit_fpga_access) {
					return err;
				}
			}

			if (tier4_fpga_get_fsync_mode() ==
			    FPGA_FSYNC_MODE_AUTO) {
				// Auto Trigger Mode
				err = tier4_fpga_set_fsync_auto_trigger(
					priv->fpga_dev);
				if (err) {
					dev_err(dev,
						"[%s] : Enabling FPGA Fsync Auto Trigger mode failed.\n",
						__func__);
					if (!priv->inhibit_fpga_access) {
						return err;
					}
				}
				des_num = priv->g_ctx.reg_mux;
				err = tier4_fpga_set_fsync_signal_frequency(
					priv->fpga_dev, des_num,
					priv->trigger_mode);
				if (err) {
					dev_err(dev,
						"[%s] : Setting the frequency of fsync genrated by FPGA failed.\n",
						__func__);
					if (!priv->inhibit_fpga_access) {
						return err;
					}
				}
			} else if (tier4_fpga_get_fsync_mode() ==
				   FPGA_FSYNC_MODE_MANUAL) {
				// Manual Trigger Mode
				dev_info(
					dev,
					"[%s] : Enabling FPGA Fsync Manual Trigger mode.\n",
					__func__);

				err = tier4_fpga_set_fsync_manual_trigger(
					priv->fpga_dev);
				if (err) {
					dev_err(dev,
						"[%s] : Enabling FPGA Fsync Maunal Trigger mode failed.\n",
						__func__);
					if (!priv->inhibit_fpga_access) {
						return err;
					}
				}
			}
		}
	}

	err = tier4_max9296_setup_gpi(priv->dser_dev,
				      priv->ctrls[IMX490_CTRL_FSYNC_MFP]->val,
				      priv->cam_type);

	if (err) {
		dev_err(dev, "[%s] :tier4_max9296_setup_gpi() failed\n",
			__func__);
		return err;
	}

	err = tier4_max9295_setup_gpo(priv->ser_dev);

	if (err) {
		dev_err(dev, "[%s] : tier4_max9295_setup_gpo() failed\n",
			__func__);
		return err;
	}

	err = tier4_gw5300_setup_sensor_mode(priv->isp_dev, mode);
	if (err) {
		dev_err(dev, "[%s] : tier4_gw5300_setup_sensor_mode() failed\n",
			__func__);
		return err;
	}

	return err;
}

static struct mutex serdes_lock__;

#define TIER4_IMX490_ISP_CHECK_RETRIES 40
#define TIER4_IMX490_ISP_CHECK_INTERVAL_MS 50

/* The ISP needs some settle time after the serializer's routing is
 * programmed before it answers, so poll instead of checking once.
 */
static int tier4_imx490_retry_isp_check(
	struct device *isp_dev,
	int (*check_fn)(struct device *, char *, size_t),
	char *fov, size_t fov_size)
{
	int err = -ENODEV;
	int retry;

	for (retry = 0; retry < TIER4_IMX490_ISP_CHECK_RETRIES; retry++) {
		msleep(TIER4_IMX490_ISP_CHECK_INTERVAL_MS);

		err = check_fn(isp_dev, fov, fov_size);
		if (!err)
			return 0;
	}

	return err;
}

/* Runs the serializer's link/hw-dependent/routing sequence for whichever
 * cam_type is set on priv->ser_dev; order matches the original
 * tier4_max9295_setup_control().
 */
static int tier4_imx490_run_serializer_setup(struct tier4_imx490 *priv)
{
	int err;

	err = tier4_max9295_setup_control_link(priv->ser_dev);
	if (!err)
		err = tier4_max9295_setup_control_hw_dependent(
			priv->ser_dev, TIER4_MAX9295_HW_STAGE_PLL);
	if (!err)
		err = tier4_max9295_setup_control_routing(priv->ser_dev);
	if (!err)
		err = tier4_max9295_setup_control_hw_dependent(
			priv->ser_dev, TIER4_MAX9295_HW_STAGE_SENSOR);
	if (!err)
		priv->g_ctx.serdev_found = true;

	return err;
}

/*
 * One serializer-config + ISP-identity attempt for a given camera type.
 * Returns 0 iff the ISP identifies as that type.
 * *configured tells whether the serializer setup itself succeeded, so a
 * missing or broken serializer can be told apart from a type mismatch.
 */
static int tier4_imx490_try_serializer_as(struct tier4_imx490 *priv,
					  enum tier4_camera_type type,
					  bool *configured)
{
	int err;

	tier4_max9295_set_cam_type(priv->ser_dev, type);
	err = tier4_imx490_run_serializer_setup(priv);
	*configured = !err;
	if (err)
		return err;

	return tier4_imx490_retry_isp_check(
		priv->isp_dev,
		type == TIER4_CAMERA_TYPE_MP ? tier4_gw5300_check_mp_camera
					    : tier4_gw5300_check_standard_camera,
		priv->fov, sizeof(priv->fov));
}

/*
 * Detects MP vs standard by reading the on-board EEPROM first (see
 * tier4_eeprom_type_hint()) and trying that type; the ISP identity
 * check confirms it, and the other type is retried once on mismatch.
 * priv->cam_type and the ISP's cam_type end up UNKNOWN if neither
 * matches. The deserializer isn't told the camera type, since it may be
 * shared by two cameras of different types; callers pass cam_type
 * explicitly to deserializer functions that need it instead.
 *
 * If the serializer setup itself fails on the first attempt (e.g. no
 * camera on the port), that error is returned without the
 * reset-and-retry: tier4_max9295_reset_control() would drop a
 * pass-through reference that the failed setup never took.
 */
static int tier4_imx490_detect_and_setup_serializer(struct tier4_imx490 *priv,
						     struct device *dev)
{
	u8 devinfo[TIER4_EEPROM_DEVICE_INFO_SIZE];
	enum tier4_camera_type hint, first, second;
	bool configured;
	int err;

	/*
	 * Read the on-board EEPROM (reachable once the deserializer link is
	 * up) and try the type it reports first, so an
	 * MP camera -- or a standard camera with no EEPROM -- needs no
	 * reset-and-retry. ISP-identity confirmation below still decides.
	 */
	priv->g_ctx.eeprom_info = &priv->eeprom_info;

	hint = tier4_eeprom_type_hint(priv->i2c_client->adapter,
				      TIER4_EEPROM_HW_ADDR, devinfo,
				      &priv->i2c_client->dev);

	/*
	 * Once the deserializer has both links up, the other link's camera
	 * also answers at the untranslated EEPROM address. If the block read
	 * is that camera's, this camera has no EEPROM of its own.
	 */
	if (hint != TIER4_CAMERA_TYPE_UNKNOWN &&
	    tier4_max9296_eeprom_seen_on_other_link(priv->dser_dev,
						   &priv->i2c_client->dev,
						   devinfo, sizeof(devinfo))) {
		dev_info(dev,
			 "[%s] : EEPROM read belongs to the camera on the other link; ignoring it\n",
			 __func__);
		hint = TIER4_CAMERA_TYPE_UNKNOWN;
	}

	first = (hint == TIER4_CAMERA_TYPE_MP) ? TIER4_CAMERA_TYPE_MP
					       : TIER4_CAMERA_TYPE_STANDARD;
	second = (first == TIER4_CAMERA_TYPE_MP) ? TIER4_CAMERA_TYPE_STANDARD
						: TIER4_CAMERA_TYPE_MP;

	err = tier4_imx490_try_serializer_as(priv, first, &configured);
	if (!err) {
		priv->cam_type = first;
		tier4_gw5300_set_cam_type(priv->isp_dev, first);
		dev_info(dev, "[%s] : Detected TIER IV %s camera\n", __func__,
			 first == TIER4_CAMERA_TYPE_MP ? "MP" : "standard (C2)");
		if (first == TIER4_CAMERA_TYPE_MP)
			tier4_eeprom_read_device_info(priv->i2c_client->adapter,
						     priv->g_ctx.eeprom_reg,
						     &priv->eeprom_info,
						     &priv->i2c_client->dev);
		return 0;
	}

	if (!configured) {
		priv->cam_type = TIER4_CAMERA_TYPE_UNKNOWN;
		tier4_gw5300_set_cam_type(priv->isp_dev, TIER4_CAMERA_TYPE_UNKNOWN);
		return err;
	}

	dev_info(dev, "[%s] : not a %s camera, retrying as %s\n", __func__,
		 first == TIER4_CAMERA_TYPE_MP ? "MP" : "standard",
		 second == TIER4_CAMERA_TYPE_MP ? "MP" : "standard");

	tier4_max9295_reset_control(priv->ser_dev);

	err = tier4_max9296_setup_link(priv->dser_dev, dev);
	if (err) {
		dev_err(dev, "[%s] : GMSL deserializer link config failed\n",
			__func__);
		priv->cam_type = TIER4_CAMERA_TYPE_UNKNOWN;
		tier4_gw5300_set_cam_type(priv->isp_dev, TIER4_CAMERA_TYPE_UNKNOWN);
		return err;
	}

	/* setup_link() skips its link-lock wait once splitter mode is
	 * already enabled, so wait here for the link after the reset above.
	 */
	msleep(100);

	err = tier4_imx490_try_serializer_as(priv, second, &configured);
	if (err) {
		dev_err(dev,
			"[%s] : Failed to identify camera as MP or standard; marking UNKNOWN\n",
			__func__);
		priv->cam_type = TIER4_CAMERA_TYPE_UNKNOWN;
		tier4_gw5300_set_cam_type(priv->isp_dev, TIER4_CAMERA_TYPE_UNKNOWN);
		return err;
	}

	priv->cam_type = second;
	tier4_gw5300_set_cam_type(priv->isp_dev, second);
	dev_info(dev, "[%s] : Detected TIER IV %s camera\n", __func__,
		 second == TIER4_CAMERA_TYPE_MP ? "MP" : "standard (C2)");
	if (second == TIER4_CAMERA_TYPE_MP)
		tier4_eeprom_read_device_info(priv->i2c_client->adapter,
					     priv->g_ctx.eeprom_reg,
					     &priv->eeprom_info,
					     &priv->i2c_client->dev);

	return 0;
}

static int tier4_imx490_gmsl_serdes_setup(struct tier4_imx490 *priv)
{
	int err = 0;
	int des_err = 0;
	struct device *dev;

	if (!priv || !priv->ser_dev || !priv->dser_dev || !priv->i2c_client) {
		return -EINVAL;
	}

	dev = &priv->i2c_client->dev;

	mutex_lock(&serdes_lock__);

	/* For now no separate power on required for serializer device */

	if ((priv->g_ctx.hardware_model != HW_MODEL_ADLINK_ROSCUBE_XAVIER) &&
	    (priv->g_ctx.hardware_model != HW_MODEL_ADLINK_ROSCUBE_ORIN)) {
		tier4_max9296_power_on(priv->dser_dev);
	}

	/* setup serdes addressing and control pipeline */

	err = tier4_max9296_setup_link(priv->dser_dev, &priv->i2c_client->dev);

	if (err) {
		dev_err(dev, "[%s] : GMSL deserializer link config failed\n",
			__func__);
		goto error;
	}

	err = tier4_imx490_detect_and_setup_serializer(priv, dev);

	/* proceed even if ser setup failed, to setup deser correctly */
	if (err) {
		dev_err(dev, "[%s] : GMSL serializer setup failed\n", __func__);
		goto error;
	}

	des_err = tier4_max9296_setup_control(priv->dser_dev,
					      &priv->i2c_client->dev);

	if (des_err) {
		dev_err(dev, "[%s] : GMSL deserializer : setup failed\n",
			__func__);
		err = des_err;
	}

error:
	mutex_unlock(&serdes_lock__);
	return err;
}

static void tier4_imx490_gmsl_serdes_reset(struct tier4_imx490 *priv)
{
	mutex_lock(&serdes_lock__);

	/* reset serdes addressing and control pipeline */
	tier4_max9295_reset_control(priv->ser_dev);

	tier4_max9296_reset_control(priv->dser_dev, &priv->i2c_client->dev,
				    true);

	if ((priv->g_ctx.hardware_model != HW_MODEL_ADLINK_ROSCUBE_XAVIER) &&
	    (priv->g_ctx.hardware_model != HW_MODEL_ADLINK_ROSCUBE_ORIN)) {
		tier4_max9296_power_off(priv->dser_dev);
	}

	mutex_unlock(&serdes_lock__);
}

static int tier4_imx490_power_on(struct camera_common_data *s_data)
{
	int err = 0;
	struct camera_common_power_rail *pw = s_data->power;
	struct camera_common_pdata *pdata = s_data->pdata;
	struct device *dev = s_data->dev;

	if (pdata && pdata->power_on) {
		err = pdata->power_on(pw);

		if (err) {
			dev_err(dev, "[%s] :  failed.\n", __func__);
		} else {
			pw->state = SWITCH_ON;
		}
		return err;
	}

	pw->state = SWITCH_ON;

	return err;
}

static int tier4_imx490_power_off(struct camera_common_data *s_data)
{
	int err = 0;
	struct camera_common_power_rail *pw = s_data->power;
	struct camera_common_pdata *pdata = s_data->pdata;
	struct device *dev = s_data->dev;

	if (pdata && pdata->power_off) {
		err = pdata->power_off(pw);

		if (!err) {
			goto power_off_done;
		} else {
			dev_err(dev, "[%s] : power off failed.\n", __func__);
		}
		return err;
	}

power_off_done:
	pw->state = SWITCH_OFF;

	return err;
}

static int tier4_imx490_power_get(struct tegracam_device *tc_dev)
{
	struct camera_common_power_rail *pw = tc_dev->s_data->power;
	int err = 0;

	pw->state = SWITCH_OFF;

	return err;
}

static int tier4_imx490_power_put(struct tegracam_device *tc_dev)
{
	if (unlikely(!tc_dev->s_data->power)) {
		return -EFAULT;
	}

	return NO_ERROR;
}

static int tier4_imx490_set_group_hold(struct tegracam_device *tc_dev, bool val)
{
	volatile int err = 0;

	return err;
}

static int tier4_imx490_set_gain(struct tegracam_device *tc_dev, s64 val)
{
	int err = 0;

	//  struct camera_common_data   *s_data     = tc_dev->s_data;

	// struct device *dev = tc_dev->dev;

	return err;
}

/* ------------------------------------------------------------------------- */

static int tier4_imx490_set_frame_rate(struct tegracam_device *tc_dev, s64 val)
{
	int err = 0;

	struct tier4_imx490 *priv =
		(struct tier4_imx490 *)tegracam_get_privdata(tc_dev);
	//  struct device dev       = tc_dev->dev;

	/* fixed 30fps */
	priv->frame_length = IMX490_DEFAULT_FRAME_LENGTH;

	return err;
}

/* ------------------------------------------------------------------------- */

static int tier4_imx490_set_auto_exposure(struct tegracam_device *tc_dev)
{
	int err = 0;
	//struct tier4_imx490 *priv = (struct tier4_imx490 *)tegracam_get_privdata(tc_dev);

	return err;
}

/* ------------------------------------------------------------------------- */

static int tier4_imx490_set_exposure(struct tegracam_device *tc_dev, s64 val)
{
	int err = 0;

	struct tier4_imx490 *priv =
		(struct tier4_imx490 *)tegracam_get_privdata(tc_dev);

	if (priv->cam_type == TIER4_CAMERA_TYPE_STANDARD) {
		err = tier4_gw5300_c2_set_integration_time_on_aemode(
			priv->isp_dev, priv->trigger_mode, val, val);
	}

	return err;
}
// --------------------------------------------------------------------------------------
//  Enable Distortion Coreection
// --------------------------------------------------------------------------------------
#if USE_DISTORTION_CORRECTION

static int
tier4_imx490_set_distortion_correction(struct tegracam_device *tc_dev, bool val)
{
	int err = 0;
	struct tier4_imx490 *priv =
		(struct tier4_imx490 *)tegracam_get_privdata(tc_dev);

	if (priv->last_distortion_correction != val) {
		dev_info(&priv->i2c_client->dev,
			 "[%s] : Setting distortion correction mode :%s.\n",
			 __func__, val ? "True" : "False");

		err = tier4_gw5300_set_distortion_correction(priv->isp_dev,
							     val);
		if (err) {
			dev_info(
				&priv->i2c_client->dev,
				"[%s] : Setting distortion correction mode failed.\n",
				__func__);
		} else {
			priv->last_distortion_correction = val;
		}
	}

	return err;
}
#endif

// --------------------------------------------------------------------------------------
//  If you add new ioctl VIDIOC_S_EXT_CTRLS function,
//  please add the new memeber and the function at the following table.

static struct tegracam_ctrl_ops tier4_imx490_ctrl_ops = {
	.numctrls = ARRAY_SIZE(ctrl_cid_list),
	.ctrl_cid_list = ctrl_cid_list,
	.set_gain = tier4_imx490_set_gain,
	.set_exposure = tier4_imx490_set_exposure,
	.set_exposure_short = tier4_imx490_set_exposure,
	.set_frame_rate = tier4_imx490_set_frame_rate,
	.set_group_hold = tier4_imx490_set_group_hold,
	//  .set_distortion_correction  = tier4_imx490_set_distortion_correction,
};

// --------------------------------------------------------------------------------------

static int tier4_imx490_set_readout_delay(struct tegracam_device *tc_dev, struct device *dev, int trigger_mode,
					  u32 readout_delay_us)
{
	struct tier4_imx490 *priv =
		(struct tier4_imx490 *)tegracam_get_privdata(tc_dev);
	u32 h_line_ns;

	if (priv->cam_type == TIER4_CAMERA_TYPE_STANDARD)
		h_line_ns = 12500;
	else
		h_line_ns = 16666;

	if (trigger_mode == GW5300_MASTER_MODE_10FPS_SLOW ||
	    trigger_mode == GW5300_SLAVE_MODE_10FPS_SLOW)
		h_line_ns = 50000;

	dev_info(dev, "%s: readout_delay_us=%d\n", __func__, readout_delay_us);

	return tier4_gw5300_set_readout_delay(dev, readout_delay_us, h_line_ns);
}

/*
 * ISP parameters of type TIER4_GW5300_PARAM_FLOAT are carried on the wire as
 * IEEE-754 binary32. V4L2 has no float control type, so the matching controls
 * carry whole units and are converted here. Kernel code must not use the FPU,
 * so both directions are plain integer bit manipulation.
 */
static u32 tier4_imx490_int_to_float_bits(s32 val)
{
	u32 mant;
	int exp;

	if (val <= 0)
		return 0;

	exp = fls(val) - 1; /* 2^exp <= val < 2^(exp+1) */
	if (exp <= 23)
		mant = ((u32)val << (23 - exp)) & 0x7fffff;
	else
		mant = ((u32)val >> (exp - 23)) & 0x7fffff;

	return ((u32)(exp + 127) << 23) | mant;
}

static s32 tier4_imx490_float_bits_to_int(u32 bits)
{
	u32 mant = (bits & 0x7fffff) | 0x800000; /* restore the implicit 1 */
	int exp = (int)((bits >> 23) & 0xff) - 127;

	if (bits & BIT(31)) /* negative; none of the exposed params are */
		return 0;
	if (exp < -1) /* < 0.5, including zero and denormals */
		return 0;
	if (exp < 0) /* [0.5, 1.0) rounds to 1 */
		return 1;
	if (exp >= 31) /* too large for s32, including inf/NaN */
		return S32_MAX;
	if (exp >= 23)
		return mant << (exp - 23);

	/* Round to nearest rather than truncating towards zero. */
	return (s32)((mant + BIT(22 - exp)) >> (23 - exp));
}

/* Reported by the "T4 Camera Type" control. */
static const char *tier4_imx490_cam_type_name(enum tier4_camera_type cam_type)
{
	switch (cam_type) {
	case TIER4_CAMERA_TYPE_MP:
		return "C2MP";
	case TIER4_CAMERA_TYPE_STANDARD:
		return "C2";
	default:
		return "UNKNOWN";
	}
}

/*
 * Formats the "T4 Camera Type" string as "<type> <FOV>" (e.g. "C2MP 120",
 * "C2 85"), with the FOV in plain decimal. The FOV is left out when the
 * type is UNKNOWN or the FOV couldn't be read (empty, non-numeric, or the
 * "000" placeholder).
 */
static void tier4_imx490_format_cam_type(const struct tier4_imx490 *priv,
					 char *buf, size_t size)
{
	const char *name = tier4_imx490_cam_type_name(priv->cam_type);
	unsigned int fov;

	if (priv->cam_type != TIER4_CAMERA_TYPE_UNKNOWN &&
	    !kstrtouint(priv->fov, 10, &fov) && fov != 0)
		snprintf(buf, size, "%s %u", name, fov);
	else
		snprintf(buf, size, "%s", name);
}

static int tier4_imx490_get_private_ctrls(struct v4l2_ctrl *ctrl)
{
	struct tegracam_ctrl_handler *handler = container_of(
		ctrl->handler, struct tegracam_ctrl_handler, ctrl_handler);
	struct tegracam_device *tc_dev = handler->tc_dev;
	struct tier4_imx490 *priv =
		(struct tier4_imx490 *)tegracam_get_privdata(tc_dev);
	struct isp_param_ctrl_priv *ctrl_priv = ctrl->priv;
	u32 val = 0;
	int err = -ENOENT;

	switch (ctrl->id) {
	case TIERIV_C2_CAMERA_CID_CAMERA_TYPE:
		tier4_imx490_format_cam_type(priv, ctrl->p_new.p_char,
					     ctrl->maximum + 1);
		return 0;
	case TIERIV_C2_CAMERA_CID_EEPROM_SERIAL_NUMBER:
		snprintf(ctrl->p_new.p_char, ctrl->maximum + 1, "%s",
			priv->eeprom_info.serial_number);
		return 0;
	case TIERIV_C2_CAMERA_CID_EEPROM_SHORT_MODEL:
		snprintf(ctrl->p_new.p_char, ctrl->maximum + 1, "%s",
			priv->eeprom_info.short_model);
		return 0;
	case TIERIV_C2_CAMERA_CID_EEPROM_MODEL_NAME:
		snprintf(ctrl->p_new.p_char, ctrl->maximum + 1, "%s",
			priv->eeprom_info.model_name);
		return 0;
	case TIERIV_C2_CAMERA_CID_EEPROM_PART_NUMBER:
		snprintf(ctrl->p_new.p_char, ctrl->maximum + 1, "%s",
			priv->eeprom_info.part_number);
		return 0;
	case TIERIV_C2_CAMERA_CID_EEPROM_REGION_CODE:
		snprintf(ctrl->p_new.p_char, ctrl->maximum + 1, "%s",
			priv->eeprom_info.region_code);
		return 0;
	}

	if (TIERIV_C2_CAMERA_CID_ISP_PARAM + 1 <= ctrl->id &&
		ctrl->id < TIERIV_C2_CAMERA_CID_ISP_PARAM +
			ARRAY_SIZE(tier4_imx490_private_ctrl_list)) {
		dev_info(tc_dev->dev, "%s: ISP param ctrl id 0x%x\n",
				__func__, ctrl->id);

		err = tier4_gw5300_isp_get_param(priv->isp_dev,
				TIER4_GW5300_ISP_SPEC_ID,
				TIER4_GW5300_ISP_CONTEXT,
				le16_to_cpu(ctrl_priv->param_id),
				ctrl_priv->param_type,
				&val);
		if (!err) {
			if (ctrl_priv->param_type == TIER4_GW5300_PARAM_FLOAT)
				ctrl->val = tier4_imx490_float_bits_to_int(val);
			else
				ctrl->val = val;
		}
	}

	return err;
}

static int tier4_imx490_set_private_ctrls(struct v4l2_ctrl *ctrl)
{
	struct tegracam_ctrl_handler *handler = container_of(
		ctrl->handler, struct tegracam_ctrl_handler, ctrl_handler);
	struct tegracam_device *tc_dev = handler->tc_dev;
	struct tier4_imx490 *priv =
		(struct tier4_imx490 *)tegracam_get_privdata(tc_dev);
	struct isp_param_ctrl_priv *ctrl_priv = ctrl->priv;
	int err = 0;

	switch (ctrl->id) {
	case TIERIV_C2_CAMERA_CID_LDC:
		dev_info(tc_dev->dev, "%s: LDC: %d\n", __func__, ctrl->val);
		tier4_imx490_set_distortion_correction(tc_dev, ctrl->val);
		break;
	case TIERIV_C2_CAMERA_CID_H_REVERSE:
		priv->h_reverse = ctrl->val;
		break;
	case TIERIV_C2_CAMERA_CID_V_REVERSE:
		priv->v_reverse = ctrl->val;
		break;
	case TIERIV_C2_CAMERA_CID_ISP_PARAM: {
		const struct tier4_gw5300_isp_param *p = ctrl->p_new.p;

		if (!priv->isp_dev) {
			dev_err(tc_dev->dev, "%s: no ISP device\n", __func__);
			err = -ENODEV;
			break;
		}

		err = tier4_gw5300_isp_set_param(priv->isp_dev,
						 TIER4_GW5300_ISP_SPEC_ID,
						 TIER4_GW5300_ISP_CONTEXT,
						 le16_to_cpu(p->param_id),
						 p->param_type,
						 le32_to_cpu(p->value));
		break;
	}
	case TIERIV_C2_CAMERA_CID_TRIGGER_MODE:
	case TIERIV_C2_CAMERA_CID_SHUTTER_TIME_MIN:
	case TIERIV_C2_CAMERA_CID_SHUTTER_TIME_MAX:
	case TIERIV_C2_CAMERA_CID_READOUT_DELAY:
	case TIERIV_C2_CAMERA_CID_FSYNC_MFP:
		// These configure the GMSL/ISP pipeline and are applied at the
		// next streaming start; just store the value (done by the V4L2
		// control framework) here.
		dev_info(tc_dev->dev, "%s: ctrl id 0x%x = %d\n", __func__,
			 ctrl->id, ctrl->val);
		break;
	case TIERIV_C2_CAMERA_CID_CAMERA_TYPE:
	case TIERIV_C2_CAMERA_CID_EEPROM_SERIAL_NUMBER:
	case TIERIV_C2_CAMERA_CID_EEPROM_SHORT_MODEL:
	case TIERIV_C2_CAMERA_CID_EEPROM_MODEL_NAME:
	case TIERIV_C2_CAMERA_CID_EEPROM_PART_NUMBER:
	case TIERIV_C2_CAMERA_CID_EEPROM_REGION_CODE:
		// Read-only; nothing to store.
		break;
	default:
		if (TIERIV_C2_CAMERA_CID_ISP_PARAM + 1 <= ctrl->id &&
			ctrl->id < TIERIV_C2_CAMERA_CID_ISP_PARAM +
				ARRAY_SIZE(tier4_imx490_private_ctrl_list)) {
			u32 raw = ctrl->val;

			if (ctrl_priv->param_type == TIER4_GW5300_PARAM_FLOAT)
				raw = tier4_imx490_int_to_float_bits(ctrl->val);

			dev_info(tc_dev->dev, "%s: ISP param ctrl id 0x%x\n",
				 __func__, ctrl->id);

			err = tier4_gw5300_isp_set_param(priv->isp_dev,
					TIER4_GW5300_ISP_SPEC_ID,
					TIER4_GW5300_ISP_CONTEXT,
					le16_to_cpu(ctrl_priv->param_id),
					ctrl_priv->param_type,
					raw);
		} else {
			dev_err(tc_dev->dev, "%s: unknown V4L2 control id\n", __func__);
			err = -EINVAL;
		}
	}

	return err;
}

static struct camera_common_pdata *
tier4_imx490_parse_dt(struct tegracam_device *tc_dev)
{
	struct device *dev = tc_dev->dev;
	struct device_node *node = dev->of_node;
	struct camera_common_pdata *board_priv_pdata;
	const struct of_device_id *match;
	int err;

	if (!node) {
		return NULL;
	}

	match = of_match_device(tier4_imx490_of_match, dev);

	if (!match) {
		dev_err(dev, "[%s] : Failed to find matching dt id\n",
			__func__);
		return NULL;
	}

	if (strstr(match->compatible, "tier4_")) {
		dev_info(dev, "[%s] : Matched TIER IV compatible: %s\n", __func__, match->compatible);
	} else if (strstr(match->compatible, "tier4mp_")) {
		dev_info(dev, "[%s] : Matched TIER IV MP compatible: %s\n", __func__, match->compatible);
	}

	board_priv_pdata =
		devm_kzalloc(dev, sizeof(*board_priv_pdata), GFP_KERNEL);

	err = of_property_read_string(node, "mclk",
				      &board_priv_pdata->mclk_name);

	if (err) {
		dev_err(dev, "[%s] : mclk not in DT\n", __func__);
	}

	return board_priv_pdata;
}

/*   tier4_imx490_set_mode() can not be needed. But it remains for compatiblity */

static int tier4_imx490_set_mode(struct tegracam_device *tc_dev)
{
	volatile int err = 0;

	return err;
}

static int tier4_imx490_setup_trigger_mode(struct tier4_imx490 *priv,
					   struct device *dev)
{
	int err = 0;

	switch (priv->trigger_mode) {
	case TIER4_SYNC_MODE_INTERNAL_10FPS:
		dev_info(dev, "[%s] : Setting camera sensor to Master mode 10fps\n", __func__);
		err = tier4_gw5300_setup_sensor_mode(priv->isp_dev, GW5300_MASTER_MODE_10FPS);
		break;
	case TIER4_SYNC_MODE_EXTERNAL_READ_10FPS:
		dev_info(dev, "[%s] : Setting camera sensor to Slave mode 10fps\n", __func__);
		err = tier4_imx490_set_fsync_trigger_mode(priv, GW5300_SLAVE_MODE_10FPS);
		break;
	case TIER4_SYNC_MODE_INTERNAL_20FPS:
		dev_info(dev, "[%s] : Setting camera sensor to Master mode 20fps\n", __func__);
		err = tier4_gw5300_setup_sensor_mode(priv->isp_dev, GW5300_MASTER_MODE_20FPS);
		break;
	case TIER4_SYNC_MODE_EXTERNAL_READ_20FPS:
		dev_info(dev, "[%s] : Setting camera sensor to Slave mode 20fps\n", __func__);
		err = tier4_imx490_set_fsync_trigger_mode(priv, GW5300_SLAVE_MODE_20FPS);
		break;
	case TIER4_SYNC_MODE_INTERNAL_30FPS:
		dev_info(dev, "[%s] : Setting camera sensor to Master mode 30fps\n", __func__);
		err = tier4_gw5300_setup_sensor_mode(priv->isp_dev, GW5300_MASTER_MODE_30FPS);
		break;
	case TIER4_SYNC_MODE_EXTERNAL_READ_30FPS:
		dev_info(dev, "[%s] : Setting camera sensor to Slave mode 30fps\n", __func__);
		err = tier4_imx490_set_fsync_trigger_mode(priv, GW5300_SLAVE_MODE_30FPS);
		break;
	default:
		dev_err(dev, "[%s] : The camera sensor mode(fsync mode) is invalid.\n", __func__);
		break;
	}
	if (err)
		dev_err(dev, "[%s] : setting camera sensor mode %d failed\n",
			__func__, priv->trigger_mode);
	return err;
}

static int tier4_imx490_start_one_streaming(struct tegracam_device *tc_dev)
{
	struct tier4_imx490 *priv =
		(struct tier4_imx490 *)tegracam_get_privdata(tc_dev);
	struct device *dev = tc_dev->dev;
	int err;

	/* enable serdes streaming */

	err = tier4_max9295_setup_streaming(priv->ser_dev);

	if (err) {
		goto exit;
	}

	err = tier4_max9296_setup_streaming(priv->dser_dev, dev, SENSOR_ID_IMX490);

	if (err) {
		dev_err(dev, "[%s] : Setup Streaming failed\n", __func__);
		goto exit;
	}

	if (priv->auto_exposure == true) {
		err = tier4_imx490_set_auto_exposure(tc_dev);
	}

	if (err) {
		dev_err(dev,
			"[%s] : Setting Digital Gain to default value failed\n",
			__func__);
		goto exit;
	}

	priv->trigger_mode = priv->ctrls[IMX490_CTRL_TRIGGER_MODE]->val;
	dev_info(dev, "[%s] : trigger_mode = %d\n", __func__,
		 priv->trigger_mode);


	err = tier4_imx490_setup_trigger_mode(priv, dev);

	switch (priv->trigger_mode) {
		case TIER4_SYNC_MODE_INTERNAL_10FPS:
		case TIER4_SYNC_MODE_EXTERNAL_READ_10FPS:
		case TIER4_SYNC_MODE_INTERNAL_20FPS:
		case TIER4_SYNC_MODE_EXTERNAL_READ_20FPS:
		case TIER4_SYNC_MODE_INTERNAL_30FPS:
		case TIER4_SYNC_MODE_EXTERNAL_READ_30FPS:
			if (err) return err;
			break;
		case TIER4_SYNC_MODE_EXTERNAL_SHUTTER:
			if (err)
				return err;
			priv->last_distortion_correction = 1;
			break;
		default:
			dev_err(dev,
				"[%s] : The camera sensor C2/C2MP mode(fsync mode) is invalid.\n",
				__func__);
			return err;
	}

	// set readout delay (frame period: 12500 for tier4_, 16666 for tier4mp_)
	usleep_range(900000, 910000);
	err = tier4_imx490_set_readout_delay(tc_dev, priv->isp_dev, priv->trigger_mode,
					     priv->ctrls[IMX490_CTRL_READOUT_DELAY]->val);
	if (err) {
		dev_err(dev,
			"[%s] : setting camera sensor C2/C2MP readout delay failed\n",
			__func__);
		return err;
	}

	if (priv->cam_type == TIER4_CAMERA_TYPE_MP) {
		err = tier4_max9295_start_streaming(priv->ser_dev);
		if (err) {
			dev_err(dev, "[%s] : tier4_max9295_start_stream() failed\n",
				__func__);
			return err;
		}
	}

	if (priv->isp_dev) {
		err = tier4_gw5300_set_reverse(priv->isp_dev, priv->v_reverse, priv->h_reverse);
		if (err) {
			dev_err(dev, "[%s] : tier4_gw5300_set_reverse() failed\n",
				__func__);
			return err;
		}
	}

#if USE_DISTORTION_CORRECTION
	if (priv->cam_type == TIER4_CAMERA_TYPE_STANDARD) {
		bool distortion_correction = priv->ctrls[IMX490_CTRL_LDC]->val;

		if (priv->last_distortion_correction != distortion_correction) {
			usleep_range(900000, 910000);
			//msleep(900);
		}

		err = tier4_imx490_set_distortion_correction(
			tc_dev, distortion_correction);
		if (err) {
			dev_err(dev,
				"[%s] : Setup Distortion Correction  failed\n",
				__func__);
			goto exit;
		}
		msleep(20);
	}
#endif

	err = tier4_max9296_start_streaming(priv->dser_dev, dev);
	if (err) {
		dev_err(dev, "[%s] : tier4_max9296_start_stream() failed\n",
			__func__);
		return err;
	}

	msleep(200);

	//#if 0
	msleep(1000);
	err = tier4_gw5300_c2_set_integration_time_on_aemode(
		priv->isp_dev, priv->trigger_mode,
		priv->ctrls[IMX490_CTRL_SHUTTER_TIME_MAX]->val,
		priv->ctrls[IMX490_CTRL_SHUTTER_TIME_MIN]->val);
	if (err)
		dev_err(dev, "[%s] : setting integration time failed: %d\n",
			__func__, err);
	//#endif

	dev_info(dev, "[%s] :  Camera has started streaming\n", __func__);

	return NO_ERROR;

exit:

	dev_err(dev, "[%s] :  Camera failed to start streaming.\n", __func__);

	return err;
}

static bool tier4_imx490_is_camera_connected_to_port(int nport)
{
	if (wst_priv[nport].p_client) {
		return true;
	}
	return false;
}

static bool tier4_imx490_check_null_tc_dev_for_port(int nport)
{
	if (wst_priv[nport].p_tc_dev == NULL) {
		return true;
	}
	return false;
}

static bool tier4_imx490_is_camera_running_on_port(int nport)
{
	if (wst_priv[nport].running) {
		return true;
	}
	return false;
}

static bool tier4_imx490_is_current_port(struct tier4_imx490 *priv, int nport)
{
	if (priv->i2c_client == wst_priv[nport].p_client) {
		return true;
	}
	return false;
}

static bool tier4_imx490_is_same_dser(struct tier4_imx490 *priv, int nport)
{
	struct tier4_imx490 *sibling = wst_priv[nport].p_priv;

	return sibling && priv->dser_dev == sibling->dser_dev;
}

static void tier4_imx490_set_running_flag(int nport, bool flag)
{
	wst_priv[nport].running = flag;
}

static int tier4_imx490_stop_streaming(struct tegracam_device *tc_dev)
{
	struct device *dev = tc_dev->dev;
	struct tier4_imx490 *priv =
		(struct tier4_imx490 *)tegracam_get_privdata(tc_dev);
	int i, err = 0;

	mutex_lock(&tier4_imx490_lock);

	for (i = 0; i < camera_channel_count; i++) {
		if (tier4_imx490_is_camera_connected_to_port(i)) {
			if (tier4_imx490_is_current_port(priv, i) &&
			    tier4_imx490_is_camera_running_on_port(i)) {
				/* disable serdes streaming */
				err = tier4_max9296_stop_streaming(
					priv->dser_dev, dev);
				if (err) {
					return err;
				}
				tier4_imx490_set_running_flag(i, false);
				break;
			}
		}
	}

	mutex_unlock(&tier4_imx490_lock);

	return NO_ERROR;
}

/* *************************************************************************** */
/*  1. In the case where a  camera is connected to GMSL A port on a Des.       */
/*                                                                             */
/*        a > Check if another camera is connected to GMSL B port              */
/*          a-1) Connected:                                                    */
/*                b > Check if another camera on GMSL B port is running        */
/*                  b-1) Running:                                              */
/*                         c > Check if the camera on GMSL A port is running   */
/*                           c-1) Running :                                    */
/*                                  Do nothing and return                      */
/*                           c-2) Not running :                                */
/*                               Start the camera on GMSL A port.              */
/*                  b-2) Not Running:                                          */
/*                         Start the camera on GMSL B port.                    */
/*         a-2) Not connected :                                                */
/*                b > Check if the camera on GMSL A port is running            */
/*                  b-1) Running :                                             */
/*                         Do nothing and return                               */
/*                  b-2) Not running :                                         */
/*                         Start the camera on GMSL A port.                    */
/*                                                                             */
/*  2. In the case where a camera is connected to GMSL B port on a Des.        */
/*                                                                             */
/*        a > Check if the camera on GMSL B port is running                    */
/*                  a-1) Running :                                             */
/*                         Do nothing and return                               */
/*                  a-2) Not running :                                         */
/*                         Start the camera on GMSL B port.                    */
/* *************************************************************************** */

static int tier4_imx490_start_streaming(struct tegracam_device *tc_dev)
{
	int i, err = 0;
	//  struct  tier4_imx490    *next_client_priv;
	struct tier4_imx490 *priv =
		(struct tier4_imx490 *)tegracam_get_privdata(tc_dev);
	struct device *dev = tc_dev->dev;

	mutex_lock(&tier4_imx490_lock);

	for (i = 0; i < camera_channel_count; i++) {
		if (i & 0x1) { // if  i = 1,3,5,7 ( GMSL B port of a Des )

			if (tier4_imx490_is_camera_connected_to_port(
				    i)) { //  a  camera is connected to GMSL B portL

				if ((tier4_imx490_is_current_port(priv, i) ==
				     true) &&
				    (tier4_imx490_is_camera_running_on_port(
					     i) == false)) {
					err = tier4_imx490_start_one_streaming(
						wst_priv[i].p_tc_dev);

					if (err) {
						dev_err(dev,
							"[%s] : Failed to start one streaming.\n",
							__func__);
						goto error_exit;
					}
					//                  wst_priv[i].running  = true;
					tier4_imx490_set_running_flag(i, true);
					break;
				}
			}
		} else { // if  i = 0,2,4,6 ( GMSL A side port of a Des0,Des1,Des2 or Des3 )

			if ((tier4_imx490_is_camera_connected_to_port(i) ==
			     true) &&
			    (tier4_imx490_is_current_port(priv, i) == true)) {
				if (tier4_imx490_is_camera_connected_to_port(
					    i + 1) ==
				    false ||
				    !tier4_imx490_is_same_dser(priv, i + 1)) {
					// if another one camera( GMSL B port) is not
					// connected to Des.
					if (tier4_imx490_is_camera_running_on_port(
						    i) ==
					    false) { // and if the camera is not running.

						err = tier4_imx490_start_one_streaming(
							wst_priv[i].p_tc_dev);
						if (err) {
							dev_err(dev,
								"[%s] : Failed to start one streaming for next imx490 client.\n",
								__func__);
							goto error_exit;
						}
						tier4_imx490_set_running_flag(
							i, true);
					}
					break;
				}

				//  two cameras are connected to one Des.

				if (tier4_imx490_check_null_tc_dev_for_port(
					    i + 1)) { // check if tc_dev is null
					dev_err(dev,
						"[%s] : wst_priv[%d].p_tc_dev is NULL.\n",
						__func__, i + 1);
					err = -EINVAL;
					goto error_exit;
				}

				if (tier4_imx490_is_camera_running_on_port(
					    i + 1) == false) {
					err = tier4_imx490_start_one_streaming(
						wst_priv[i + 1].p_tc_dev);
					if (err) {
						dev_err(dev,
							"[%s] : Failed to start one streaming for the next imx490 client.\n",
							__func__);
						goto error_exit;
					}
					tier4_imx490_set_running_flag(i + 1,
								      true);
					usleep_range(200000, 220000);
					//msleep(200);
					mutex_unlock(&tier4_imx490_lock);
					tier4_imx490_stop_streaming(
						wst_priv[i + 1].p_tc_dev);
					mutex_lock(&tier4_imx490_lock);
					tier4_imx490_set_running_flag(i + 1,
								      false);
				}

				if (tier4_imx490_is_camera_running_on_port(i) ==
				    false) {
					err = tier4_imx490_start_one_streaming(
						wst_priv[i].p_tc_dev);
					if (err) {
						dev_err(dev,
							"[%s] : Failed to start one streaming for current imx490 client.\n",
							__func__);
						goto error_exit;
					}
					tier4_imx490_set_running_flag(i, true);
				}
			}
		}
	} // for loop

	err = NO_ERROR;

error_exit:

	mutex_unlock(&tier4_imx490_lock);

	//  tier4_imx490_sensor_mutex_unlock();

	return err;
}

static int tier4_imx490_registered(struct v4l2_subdev *sd)
{
	struct i2c_client *client = v4l2_get_subdevdata(sd);
	struct camera_common_data *s_data = to_camera_common_data(&client->dev);
	struct tier4_imx490 *priv = (struct tier4_imx490 *)s_data->priv;
	struct device *dev = &client->dev;
	struct v4l2_ctrl_config_entry *ctrl_cfg;
	struct v4l2_ctrl *ctrl;
	struct tegracam_ctrl_handler *handler = s_data->tegracam_ctrl_hdl;
	int numctrls;
	int err, i;

	numctrls = ARRAY_SIZE(tier4_imx490_private_ctrl_list);
	v4l2_ctrl_handler_init(&priv->ctrl_handler, numctrls);

	for (i = 0; i < numctrls; i++) {
		ctrl_cfg = &tier4_imx490_private_ctrl_list[i];

		/* LDC is inoperative on MP; don't register it there. */
		if (i == IMX490_CTRL_LDC &&
		    priv->cam_type != TIER4_CAMERA_TYPE_STANDARD) {
			priv->ctrls[i] = NULL;
			continue;
		}

		ctrl = v4l2_ctrl_new_custom(&handler->ctrl_handler,
				&ctrl_cfg->config,
				&ctrl_cfg->isp_param_priv);
		if (ctrl == NULL) {
			err = handler->ctrl_handler.error;
			dev_err(dev, "%s: failed to create control %s (%d)\n",
				__func__, ctrl_cfg->config.name, err);
			goto free_ctrl;
		}

		priv->ctrls[i] = ctrl;
	}

	err = v4l2_ctrl_add_handler(sd->ctrl_handler, &priv->ctrl_handler, NULL,
				    false);
	if (err)
		goto free_ctrl;

	return 0;

free_ctrl:
	v4l2_ctrl_handler_free(&priv->ctrl_handler);
	return err;
}

static void tier4_imx490_unregistered(struct v4l2_subdev *sd)
{
	struct i2c_client *client = v4l2_get_subdevdata(sd);
	struct camera_common_data *s_data = to_camera_common_data(&client->dev);
	struct tier4_imx490 *priv = (struct tier4_imx490 *)s_data->priv;

	v4l2_ctrl_handler_free(&priv->ctrl_handler);
}

static struct camera_common_sensor_ops tier4_imx490_common_ops = {
	.numfrmfmts = ARRAY_SIZE(tier4_imx490_frmfmt),
	.frmfmt_table = tier4_imx490_frmfmt,
	.power_on = tier4_imx490_power_on,
	.power_off = tier4_imx490_power_off,
	.write_reg = tier4_imx490_write_reg,
	.read_reg = tier4_imx490_read_reg,
	.parse_dt = tier4_imx490_parse_dt,
	.power_get = tier4_imx490_power_get,
	.power_put = tier4_imx490_power_put,
	.set_mode = tier4_imx490_set_mode,
	.start_streaming = tier4_imx490_start_streaming,
	.stop_streaming = tier4_imx490_stop_streaming,
};

static int tier4_imx490_open(struct v4l2_subdev *sd, struct v4l2_subdev_fh *fh)
{
	//struct i2c_client *client = v4l2_get_subdevdata(sd);

	return NO_ERROR;
}

static const struct v4l2_subdev_internal_ops tier4_imx490_subdev_internal_ops = {
	.registered = tier4_imx490_registered,
	.unregistered = tier4_imx490_unregistered,
	.open = tier4_imx490_open,
};

static const char *of_stdout_options;

/*
 * Resolve an I2C client from a device-tree node. Return -EPROBE_DEFER when the
 * adapter node exists but the client or its driver is not ready yet (probe order
 * across multiple cameras / GMSL devices).
 */
static int tier4_imx490_get_i2c_client(struct device *dev,
				       struct device_node *np,
				       const char *label,
				       struct i2c_client **client)
{
	struct i2c_client *i2c;

	if (!np) {
		dev_err(dev, "[%s] : Missing %s handle\n", __func__, label);
		return -EINVAL;
	}

	i2c = of_find_i2c_device_by_node(np);
	of_node_put(np);

	if (!i2c) {
		dev_dbg(dev, "[%s] : %s I2C device not ready, defer probe\n",
			__func__, label);
		return -EPROBE_DEFER;
	}

	if (!i2c->dev.driver) {
		dev_dbg(dev,
			"[%s] : %s driver not bound yet, defer probe\n",
			__func__, label);
		return -EPROBE_DEFER;
	}

	*client = i2c;
	return 0;
}

static int tier4_imx490_board_setup(struct tier4_imx490 *priv)
{
	struct tegracam_device *tc_dev = priv->tc_dev;
	struct device *dev = tc_dev->dev;
	struct device_node *node = dev->of_node;
	struct device_node *ser_node;
	struct i2c_client *ser_i2c = NULL;
	struct device_node *dser_node;
	struct i2c_client *dser_i2c = NULL;
	struct device_node *isp_node;
	struct i2c_client *isp_i2c = NULL;
	struct device_node *eeprom_node;
	struct device_node *fpga_node = NULL;
	struct i2c_client *fpga_i2c = NULL;
	struct device_node *gmsl;
	struct device_node *root_node;
	int value = 0xFFFF;
	const char *str_value;
	const struct of_device_id *match;
	const char *str_value1[2];
	int i;
	int err;
	const char *str_model;
	char upper_str_model[64];
	char *str_err;
	char *sub_str_err;

	root_node = of_find_node_opts_by_path("/", &of_stdout_options);

	match = of_match_device(tier4_imx490_of_match, dev);
	if (!match) {
		dev_err(dev, "[%s] : Failed to find matching dt id\n", __func__);
		return -ENODEV;
	}
	priv->compatible = match->compatible;
	if (strstr(priv->compatible, "tier4mp_")) {
		priv->cam_type = TIER4_CAMERA_TYPE_MP;
	} else {
		priv->cam_type = TIER4_CAMERA_TYPE_STANDARD;
	}

	err = of_property_read_string(root_node, "model", &str_model);

	if (err < 0) {
		dev_err(dev, "[%s] : model not found\n", __func__);
		goto error;
	}

	memset(upper_str_model, 0, 64);

	to_upper_string(upper_str_model, str_model);

	priv->g_ctx.hardware_model = HW_MODEL_UNKNOWN;

	str_err = strstr(upper_str_model, STR_DTB_MODEL_NAME_XAVIER);
	if (str_err) {
		priv->g_ctx.hardware_model = HW_MODEL_NVIDIA_XAVIER_DEVKIT;
	}

	str_err = strstr(upper_str_model, STR_DTB_MODEL_NAME_ROSCUBE_XAVIER);
	if (str_err) {
		priv->g_ctx.hardware_model = HW_MODEL_ADLINK_ROSCUBE_XAVIER;
	}

	str_err = strstr(upper_str_model, STR_DTB_MODEL_NAME_ORIN);

	if (str_err) {
		sub_str_err = strstr(upper_str_model,
				     STR_DTB_MODEL_NAME_ROSCUBE_ORIN);

		if (sub_str_err) {
			priv->g_ctx.hardware_model =
				HW_MODEL_ADLINK_ROSCUBE_ORIN;
		} else {
			priv->g_ctx.hardware_model =
				HW_MODEL_NVIDIA_ORIN_DEVKIT;
		}
	}

	dev_info(dev, "[%s] : model=%s\n", __func__, str_model);
	dev_info(dev, "[%s] : hardware_model=%d\n", __func__,
		 priv->g_ctx.hardware_model);

	if (priv->g_ctx.hardware_model == HW_MODEL_UNKNOWN) {
		dev_err(dev, "[%s] : Unknown Hardware Sysytem !\n", __func__);
		err = -EINVAL;
		goto error;
	}

	err = of_property_read_u32(node, "reg", &priv->g_ctx.sdev_isp_reg);

	if (err < 0) {
		dev_err(dev, "[%s] : def-addr not found\n", __func__);
		goto error;
	}

	if (err < 0) {
		dev_err(dev, "[%s] : reg not found\n", __func__);
		goto error;
	}

	err = of_property_read_u32(node, "def-addr", &priv->g_ctx.sdev_isp_def);

	if (err < 0) {
		dev_err(dev, "[%s] : def-addr not found\n", __func__);
		goto error;
	}

	err = of_property_read_u32(node, "reg_mux", &priv->g_ctx.reg_mux);

	if (err < 0) {
		dev_err(dev, "[%s] : reg_mux not found\n", __func__);
		goto error;
	}

	//  err = of_property_read_string(node, "fsync-mode", &str_value);
	//
	//  if (err < 0)
	//  {
	//    dev_err(dev, "[%s] : No fsync-mode found\n", __func__);
	//    goto error;
	//  }
	//
	//  if (!strcmp(str_value, "true"))
	//  {
	//    priv->fsync_mode = true;
	//  }
	//  else
	//  {
	//    priv->fsync_mode = false;
	//  }

	err = of_property_read_string(node, "distortion-correction",
				      &str_value);

	if (err < 0) {
		dev_err(dev, "[%s] : No distortion-correction found\n",
			__func__);
		goto error;
	}

	if (!strcmp(str_value, "true")) {
		priv->distortion_correction = true;
	} else {
		priv->distortion_correction = false;
	}

	err = of_property_read_string(node, "auto-exposure", &str_value);

	if (err < 0) {
		dev_err(dev, "[%s] : Inavlid Exposure mode.\n", __func__);
		goto error;
	}

	if (!strcmp(str_value, "true")) {
		priv->auto_exposure = true;
	} else {
		priv->auto_exposure = false;
	}

#if 0
    priv->g_ctx.fpga_generate_fsync = false;

    if ((priv->g_ctx.hardware_model == HW_MODEL_ADLINK_ROSCUBE_XAVIER) ||
	(priv->g_ctx.hardware_model == HW_MODEL_ADLINK_ROSCUBE_ORIN)) {

	err = of_property_read_string(node, "fpga-generate-fsync", &str_value);

	if (err < 0) {
	    if (err == -EINVAL) {
		dev_info(dev, "[%s] : Parameter of fpga-generate-fsync does not exist.\n", __func__);
	    } else {
		dev_err(dev, "[%s]  : Parameter of fpga-generate-fsync  is invalid .\n", __func__);
		goto error;
	    }
	} else {
	    if (!strcmp(str_value, "true")) {
		priv->g_ctx.fpga_generate_fsync = true;
	    }
	}
    }
#endif

	// For Ser node
	ser_node = of_parse_phandle(node, "nvidia,gmsl-ser-device", 0);

	if (!ser_node) {
		dev_err(dev, "[%s] : Missing %s handle\n", __func__,
			"nvidia,gmsl-ser-device");
		err = -EINVAL;
		goto error;
	}

	err = of_property_read_u32(ser_node, "reg", &priv->g_ctx.ser_reg);

	if (err < 0) {
		dev_err(dev, "[%s] : Serializer reg not found\n", __func__);
		of_node_put(ser_node);
		goto error;
	}

	err = tier4_imx490_get_i2c_client(dev, ser_node, "serializer", &ser_i2c);
	if (err)
		goto error;

	priv->ser_dev = &ser_i2c->dev;

	// For ISP node

	isp_node = of_parse_phandle(node, "nvidia,isp-device", 0);

	if (!isp_node) {
		dev_err(dev, "[%s] : Missing %s handle\n", __func__,
			"nvidia,isp-device");
		err = -EINVAL;
		goto error;
	}

	err = of_property_read_u32(isp_node, "reg", &priv->g_ctx.sdev_isp_reg);

	if (err < 0) {
		dev_err(dev, "[%s] : ISP reg not found\n", __func__);
		of_node_put(isp_node);
		goto error;
	}

	err = tier4_imx490_get_i2c_client(dev, isp_node, "ISP", &isp_i2c);
	if (err)
		goto error;

	priv->isp_dev = &isp_i2c->dev;

	err = tier4_gw5300_prim_slave_addr(&priv->g_ctx);
	if (err) {
		dev_err(dev,
			"[%s] : ISP Prim slave address is unavailable, the default address(0x6D) is applied.\n",
			__func__);
		priv->g_ctx.sdev_isp_def = ISP_PRIM_SLAVE_ADDR;
	}

	priv->g_ctx.sdev_reg = priv->g_ctx.sdev_isp_reg;
	priv->g_ctx.sdev_def = priv->g_ctx.sdev_isp_def;

	// On-board EEPROM (MP cameras only). Not present on standard-camera
	// devicetrees, and even where present the physical camera may turn
	// out to be standard (imx490 auto-detects MP vs standard at runtime,
	// see tier4_imx490_detect_and_setup_serializer()) -- so a missing
	// node or a failed read here is not an error, it just leaves
	// eeprom_reg/eeprom_def at 0 and tier4_eeprom_read_device_info()
	// skips the read.
	eeprom_node = of_get_child_by_name(node, "eeprom");
	if (eeprom_node) {
		of_property_read_u32(eeprom_node, "reg", &priv->g_ctx.eeprom_reg);
		of_property_read_u32(eeprom_node, "def-addr", &priv->g_ctx.eeprom_def);
		of_node_put(eeprom_node);
	}

	// For Dser node

	dser_node = of_parse_phandle(node, "nvidia,gmsl-dser-device", 0);

	err = tier4_imx490_get_i2c_client(dev, dser_node, "deserializer",
					 &dser_i2c);
	if (err)
		goto error;

	priv->dser_dev = &dser_i2c->dev;

	if ((priv->g_ctx.hardware_model == HW_MODEL_ADLINK_ROSCUBE_XAVIER) ||
	    (priv->g_ctx.hardware_model == HW_MODEL_ADLINK_ROSCUBE_ORIN)) {
		// for FPGA node

		fpga_node = of_parse_phandle(node, "nvidia,fpga-device", 0);

		if (!fpga_node) {
			dev_err(dev, "[%s] : Missing %s handle\n", __func__,
				"nvidia,fpga-device");
			err = -EINVAL;
			goto error;
		}

		err = of_property_read_u32(fpga_node, "reg",
					   &priv->g_ctx.sdev_fpga_reg);

		if (err < 0) {
			dev_err(dev, "[%s] : FPGA reg not found\n", __func__);
			of_node_put(fpga_node);
			goto error;
		}

		err = tier4_imx490_get_i2c_client(dev, fpga_node, "FPGA",
						  &fpga_i2c);
		if (err)
			goto error;

		priv->fpga_dev = &fpga_i2c->dev;
	}

	/* populate g_ctx from DT */

	gmsl = of_get_child_by_name(node, "gmsl-link");

	if (gmsl == NULL) {
		dev_err(dev, "[%s] : Missing GMSL-Link device node\n",
			__func__);
		err = -EINVAL;
		goto error;
	}

	err = of_property_read_string(gmsl, "dst-csi-port", &str_value);

	if (err < 0) {
		dev_err(dev, "[%s] : No dst-csi-port found\n", __func__);
		goto error;
	}

	priv->g_ctx.dst_csi_port = (!strcmp(str_value, "a")) ? GMSL_CSI_PORT_A :
							       GMSL_CSI_PORT_B;

	err = of_property_read_string(gmsl, "src-csi-port", &str_value);

	if (err < 0) {
		dev_err(dev, "[%s] : No src-csi-port found\n", __func__);
		goto error;
	}

	priv->g_ctx.src_csi_port = (!strcmp(str_value, "a")) ? GMSL_CSI_PORT_A :
							       GMSL_CSI_PORT_B;

	err = of_property_read_string(gmsl, "csi-mode", &str_value);

	if (err < 0) {
		dev_err(dev, "[%s] : No csi-mode found\n", __func__);
		goto error;
	}

	if (!strcmp(str_value, "1x4")) {
		priv->g_ctx.csi_mode = GMSL_CSI_1X4_MODE;
	} else if (!strcmp(str_value, "2x4")) {
		priv->g_ctx.csi_mode = GMSL_CSI_2X4_MODE;
	} else if (!strcmp(str_value, "4x2")) {
		priv->g_ctx.csi_mode = GMSL_CSI_4X2_MODE;
	} else if (!strcmp(str_value, "2x2")) {
		priv->g_ctx.csi_mode = GMSL_CSI_2X2_MODE;
	} else {
		dev_err(dev, "[%s] :Invalid csi-mode\n", __func__);
		err = -EINVAL;
		goto error;
	}

	err = of_property_read_string(gmsl, "serdes-csi-link", &str_value);

	if (err < 0) {
		dev_err(dev, "[%s] : No serdes-csi-link found\n", __func__);
		goto error;
	}

	priv->g_ctx.serdes_csi_link = (!strcmp(str_value, "a")) ?
					      GMSL_SERDES_CSI_LINK_A :
					      GMSL_SERDES_CSI_LINK_B;

	err = of_property_read_u32(gmsl, "st-vc", &value);

	if (err < 0) {
		dev_err(dev, "[%s] : No st-vc info\n", __func__);
		goto error;
	}

	priv->g_ctx.st_vc = value;

	err = of_property_read_u32(gmsl, "vc-id", &value);

	if (err < 0) {
		dev_err(dev, "[%s] : No vc-id info\n", __func__);
		goto error;
	}

	priv->g_ctx.dst_vc = value;

	err = of_property_read_u32(gmsl, "num-lanes", &value);

	if (err < 0) {
		dev_err(dev, "[%s] : No num-lanes info\n", __func__);
		goto error;
	}

	priv->g_ctx.num_csi_lanes = value;

	priv->g_ctx.num_streams = of_property_count_strings(gmsl, "streams");

	if (priv->g_ctx.num_streams <= 0) {
		dev_err(dev, "[%s] : No streams found\n", __func__);
		err = -EINVAL;
		goto error;
	}

	for (i = 0; i < priv->g_ctx.num_streams; i++) {
		of_property_read_string_index(gmsl, "streams", i,
					      &str_value1[i]);

		if (!str_value1[i]) {
			dev_err(dev, "[%s] : Invalid Stream Info\n", __func__);
			err = -EINVAL;
			goto error;
		}

		if (!strcmp(str_value1[i], "raw12")) {
			priv->g_ctx.streams[i].st_data_type =
				GMSL_CSI_DT_RAW_12;
		} else if (!strcmp(str_value1[i], "yuv8")) {
			priv->g_ctx.streams[i].st_data_type = GMSL_CSI_DT_YUV_8;
		} else if (!strcmp(str_value1[i], "embed")) {
			priv->g_ctx.streams[i].st_data_type = GMSL_CSI_DT_EMBED;
		} else if (!strcmp(str_value1[i], "ued-u1")) {
			priv->g_ctx.streams[i].st_data_type =
				GMSL_CSI_DT_UED_U1;
		} else {
			dev_err(dev, "[%s] : Invalid stream data type\n",
				__func__);
			err = -EINVAL;
			goto error;
		}
	}

	priv->g_ctx.s_dev = dev;

	return NO_ERROR;

error:
	if (err == -EPROBE_DEFER)
		dev_dbg(dev, "[%s] : Board setup deferred\n", __func__);
	else
		dev_err(dev, "[%s] : Board Setup failed (%d)\n", __func__, err);
	if (err >= 0)
		err = -EINVAL;
	return err;
}

static int tier4_imx490_probe(struct i2c_client *client,
			      const struct i2c_device_id *id)
{
	struct device *dev = &client->dev;
	struct device_node *node = dev->of_node;
	struct tegracam_device *tc_dev;
	struct tier4_imx490 *priv;
	int err = 0;

	dev_info(dev, "[%s] : Probing V4L2 Sensor.\n", __func__);

	if (!IS_ENABLED(CONFIG_OF) || !node) {
		return -EINVAL;
	}

	wst_priv[camera_channel_count].p_client = NULL;
	wst_priv[camera_channel_count].p_priv = NULL;
	wst_priv[camera_channel_count].p_tc_dev = NULL;

	wst_priv[camera_channel_count].isp_ser_shutdown = false;
	wst_priv[camera_channel_count].des_shutdown = false;
	wst_priv[camera_channel_count].running = false;

	priv = devm_kzalloc(dev, sizeof(struct tier4_imx490), GFP_KERNEL);

	if (!priv) {
		dev_err(dev, "[%s] : Unable to allocate Memory!\n", __func__);
		return -ENOMEM;
	}

	tc_dev = devm_kzalloc(dev, sizeof(struct tegracam_device), GFP_KERNEL);

	if (!tc_dev) {
		return -ENOMEM;
	}

	priv->i2c_client = tc_dev->client = client;

	tc_dev->dev = dev;

	strncpy(tc_dev->name, "imx490", sizeof(tc_dev->name));

	tc_dev->dev_regmap_config = &tier4_sensor_regmap_config;
	tc_dev->sensor_ops = &tier4_imx490_common_ops;
	tc_dev->v4l2sd_internal_ops = &tier4_imx490_subdev_internal_ops;
	tc_dev->tcctrl_ops = &tier4_imx490_ctrl_ops;

	err = tegracam_device_register(tc_dev);

	if (err) {
		dev_err(dev, "[%s] : Tegra Camera Driver Registration failed\n",
			__func__);
		return err;
	}

	priv->tc_dev = tc_dev;
	priv->s_data = tc_dev->s_data;
	priv->subdev = &tc_dev->s_data->subdev;

	tegracam_set_privdata(tc_dev, (void *)priv);

	priv->g_ctx.sensor_id = SENSOR_ID_IMX490;

	tier4_isx021_sensor_mutex_lock();

	err = tier4_imx490_board_setup(priv);

	if (err) {
		if (err != -EPROBE_DEFER)
			dev_err(dev, "[%s] : Board Setup failed\n", __func__);
		goto err_tegracam_unreg;
	}

	/* Pair sensor to serializer dev */

	err = tier4_max9295_sdev_pair(priv->ser_dev, &priv->g_ctx);

	if (err) {
		dev_err(&client->dev, "[%s] : GMSL Ser Pairing failed\n",
			__func__);
		goto err_tegracam_unreg;
	}
	/* Register sensor to deserializer dev */

	err = tier4_max9296_sdev_register(priv->dser_dev, &priv->g_ctx);

	if (err) {
		dev_err(&client->dev,
			"[%s] : GMSL Deserializer Register failed\n", __func__);
		goto err_max9295_unpair;
	}

	/*
   * gmsl serdes setup
   *
   * Sensor power on/off should be the right place for serdes
   * setup/reset. But the problem is, the total required delay
   * in serdes setup/reset exceeds the frame wait timeout, looks to
   * be related to multiple channel open and close sequence
   * issue (#BUG 200477330).
   * Once this bug is fixed, these may be moved to power on/off.
   * The delays in serdes is as per guidelines and can't be reduced,
   * so it is placed in probe/remove, though for that, deserializer
   * would be powered on always post boot, until 1.2v is supplied
   * to deserializer from CVB.
   */

	err = tier4_imx490_gmsl_serdes_setup(priv);

	if (err) {
		dev_err(&client->dev, "[%s] : GMSL Serdes setup failed\n",
			__func__);
		goto err_max9296_unreg;
	}

	err = tegracam_v4l2subdev_register(tc_dev, true);

	if (err) {
		dev_err(dev, "[%s] : Tegra Camera Subdev Registration failed\n",
			__func__);
		goto err_max9296_unreg;
	}

	device_create_file(&client->dev, &dev_attr_test_hw_fault);
	tier4_max9295_set_v4l2_subdev(priv->ser_dev, priv->subdev);

	wst_priv[camera_channel_count].p_client = client;
	wst_priv[camera_channel_count].p_priv = priv;
	wst_priv[camera_channel_count].p_tc_dev = tc_dev;

	camera_channel_count++;

	tier4_isx021_sensor_mutex_unlock();

	return NO_ERROR;

	//  tier4_isx021_sensor_mutex_unlock();

	//  dev_info(&client->dev, "Detected Tier4 IMX490 sensor\n");

err_max9296_unreg:
	tier4_max9296_sdev_unregister(priv->dser_dev, &client->dev);
err_max9295_unpair:
	tier4_max9295_sdev_unpair(priv->ser_dev, &client->dev);
err_tegracam_unreg:
	tegracam_device_unregister(priv->tc_dev);

	tier4_isx021_sensor_mutex_unlock();

	//  dev_info(dev, "[%s] :camera_channel_count = %d  p_client = %p\n", __func__, camera_channel_count,
	//           wst_priv[camera_channel_count].p_client);

	return err;
	//return NO_ERROR;  // err;
}

static void tier4_imx490_shutdown(struct i2c_client *client);

static int tier4_imx490_remove(struct i2c_client *client)
{
	struct camera_common_data *s_data = to_camera_common_data(&client->dev);
	struct tier4_imx490 *priv = (struct tier4_imx490 *)s_data->priv;

	tier4_max9295_unset_v4l2_subdev(priv->ser_dev);
	device_remove_file(&client->dev, &dev_attr_test_hw_fault);

	tier4_imx490_shutdown(client);

	tier4_imx490_gmsl_serdes_reset(priv);

	tier4_max9296_sdev_unregister(priv->dser_dev, &client->dev);
	tier4_max9295_sdev_unpair(priv->ser_dev, &client->dev);

	tegracam_v4l2subdev_unregister(priv->tc_dev);

	tegracam_device_unregister(priv->tc_dev);

	return NO_ERROR;
}

static struct mutex tier4_imx490_lock;

static bool tier4_imx490_is_isp_ser_shutdown(int nport)
{
	if (wst_priv[nport].isp_ser_shutdown) {
		return true;
	}
	return false;
}

static bool tier4_imx490_is_des_shutdown(int nport)
{
	if (wst_priv[nport].des_shutdown) {
		return true;
	}
	return false;
}

static void tier4_imx490_set_isp_ser_shutdown(int nport, bool val)
{
	wst_priv[nport].isp_ser_shutdown = val;
}

static void tier4_imx490_set_des_shutdown(int nport, bool val)
{
	wst_priv[nport].des_shutdown = val;
}

static bool tier4_imx490_is_current_i2c_client(struct i2c_client *client,
					       int nport)
{
	if (client == wst_priv[nport].p_client) {
		return true;
	}
	return false;
}

// ----------------------------------------------------------------------------

static void tier4_imx490_shutdown(struct i2c_client *client)
{
	struct tier4_imx490 *priv = NULL;
	int i;

	tier4_isx021_sensor_mutex_lock();

	mutex_lock(&tier4_imx490_lock);

	if (!client) {
		goto error_exit;
	}

	for (i = 0; i < camera_channel_count; i++) {
		if (tier4_imx490_is_current_i2c_client(client, i)) {
			priv = wst_priv[i].p_priv;

			if (i &
			    0x1) { // Even port number( GMSL B port on a Des : i = port_number -1 )

				if (tier4_imx490_is_camera_connected_to_port(
					    i -
					    1)) { // if a camera connected to another(GMSL A)port on a Des.
					// a camera is connected to each port of the Des.
					if (tier4_imx490_is_isp_ser_shutdown(
						    i -
						    1)) { //  ISP and Ser on another(GMSL A) port have been already shut down ?

						if (tier4_imx490_is_des_shutdown(
							    i - 1) ==
						    false) { // if Des on another(GMSL A)port is not shutdown yet
							tier4_imx490_set_isp_ser_shutdown(
								i,
								true); // ISP and Ser will be shut down
							tier4_imx490_set_des_shutdown(
								i,
								true); // Des will be shut down
						} else { //  if Des on the another port is already shut down. This is Error case.
							tier4_imx490_set_isp_ser_shutdown(
								i,
								false); // ISP and Ser will not be shut down
							tier4_imx490_set_des_shutdown(
								i,
								false); //  Des will not be shutdown
						}
					} else { // The camera ISP and Ser on another(GMSL A) port are not shut down yet.

						if (tier4_imx490_is_des_shutdown(
							    i - 1) ==
						    false) { // if Des is not shut down yet.
							tier4_imx490_set_isp_ser_shutdown(
								i,
								true); // ISP and Ser will be shut down
							tier4_imx490_set_des_shutdown(
								i,
								false); //  The Des won't be shut down.
						} else { // Only Des on another port is already shut down. This is Error case.
							tier4_imx490_set_isp_ser_shutdown(
								i,
								false); // ISP and Ser will not be shut down
							tier4_imx490_set_des_shutdown(
								i,
								false); //  Des will not be shut down.
						}
					} // a camera is connected to only (GMSL B) port on Des.
					tier4_imx490_set_isp_ser_shutdown(
						i,
						true); // ISP and Ser will be shut down
					tier4_imx490_set_des_shutdown(
						i,
						true); // The Des won't be shut down.
				}
			} else { // if (  i & 0x1 ) == 0

				if (tier4_imx490_is_camera_connected_to_port(
					    i +
					    1)) { // Another camera is connected to another(GMSL B) port on the Des

					if (tier4_imx490_is_isp_ser_shutdown(
						    i +
						    1)) { // if the ISP and Ser on another port are already shut down

						if (tier4_imx490_is_des_shutdown(
							    i + 1) ==
						    false) { // if Des is not shut down yet.
							tier4_imx490_set_isp_ser_shutdown(
								i,
								true); // ISP and Ser will be shut down
							tier4_imx490_set_des_shutdown(
								i,
								false); //  The Des will be shut down.
						} else { // Des is already shut down. This is Error case.
							tier4_imx490_set_isp_ser_shutdown(
								i,
								false); // ISP and Ser will not be shut down
							tier4_imx490_set_des_shutdown(
								i,
								false); //  The Des will not be shut down.
						}
					} else { // The ISP and Ser on another(GMSL B) port are not shut down yet.

						if (tier4_imx490_is_des_shutdown(
							    i + 1) ==
						    false) { // if Des on another(GMSL B) port is not shut down yet.

							tier4_imx490_set_isp_ser_shutdown(
								i,
								true); // ISP and Ser will be shut down
							tier4_imx490_set_des_shutdown(
								i,
								false); //  The Des will not be shut down.
						} else { // Only Des on another(GMSL B) port is already shut down.
							// This is Error case.
							tier4_imx490_set_isp_ser_shutdown(
								i,
								false); // ISP and Ser will not be shut down
							tier4_imx490_set_des_shutdown(
								i,
								false); //  The Des will not be shut down.
						}
					}
				} else {
					tier4_imx490_set_isp_ser_shutdown(
						i,
						true); // ISP and Ser will be shut down
					tier4_imx490_set_des_shutdown(
						i,
						true); //  The Des will be shut down.
				}
			} //  if ( i & 0x1 )
			//            break;

			if (tier4_imx490_is_isp_ser_shutdown(i)) {
				// Reset camera sensor
				tier4_max9295_control_sensor_power_seq(
					priv->ser_dev, SENSOR_ID_IMX490, false);
				// S/W Reset max9295
				tier4_max9295_reset_control(priv->ser_dev);
			}

			if (tier4_imx490_is_des_shutdown(i)) {
				// S/W Reset max9296
				tier4_max9296_reset_control(priv->dser_dev,
							    &client->dev, true);
			}

			if (priv == NULL || i >= camera_channel_count) {
				mutex_unlock(&tier4_imx490_lock);
				tier4_isx021_sensor_mutex_unlock();
				return;
			}
		}

	} // for loop

error_exit:

	mutex_unlock(&tier4_imx490_lock);

	tier4_isx021_sensor_mutex_unlock();
}
static const struct i2c_device_id tier4_imx490_id[] = { { "tier4_imx490", 0 },
							{} };

MODULE_DEVICE_TABLE(i2c, tier4_imx490_id);

static struct i2c_driver tier4_imx490_i2c_driver = {
	.driver = {
		.name = "tier4_imx490",
		.owner = THIS_MODULE,
		.of_match_table = of_match_ptr(tier4_imx490_of_match),
	},
	.probe = tier4_imx490_probe,
	.remove = tier4_imx490_remove,
	.shutdown = tier4_imx490_shutdown,
	.id_table = tier4_imx490_id,
};

static int __init tier4_imx490_init(void)
{
	mutex_init(&serdes_lock__);
	mutex_init(&tier4_imx490_lock);

	pr_info("TIERIV Automotive HDR Camera driver.\n");

	return i2c_add_driver(&tier4_imx490_i2c_driver);
}

static void __exit tier4_imx490_exit(void)
{
	mutex_destroy(&serdes_lock__);
	mutex_destroy(&tier4_imx490_lock);

	i2c_del_driver(&tier4_imx490_i2c_driver);
}

module_init(tier4_imx490_init);
module_exit(tier4_imx490_exit);

MODULE_DESCRIPTION("TIERIV Automotive HDR Camera driver");
MODULE_AUTHOR("Originaly NVIDIA Corporation");
MODULE_AUTHOR("K.Iwasaki");
MODULE_AUTHOR("Y.Fujii");
MODULE_LICENSE("GPL v2");
